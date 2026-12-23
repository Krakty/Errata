/*
 * Copyright 2014, Paweł Dziepak, pdziepak@quarnos.org.
 * Distributed under the terms of the MIT License.
 */

#include "elf_tls.h"

#include <malloc.h>
#include <stdlib.h>
#include <string.h>

#include <support/TLS.h>

#include <syscalls.h>
#include <thread_defs.h>
#include <tls.h>

#include <util/kernel_cpp.h>


class TLSBlock {
public:
	inline				TLSBlock();
	inline				TLSBlock(void* pointer);

	inline	status_t	Initialize(unsigned dso);

			void		Destroy();

			bool		IsInvalid() const	{ return fPointer == NULL; }

			void*		operator+(addr_t offset) const
							{ return (void*)((addr_t)fPointer + TLS_DTV_OFFSET + offset); }

private:
			void*		fPointer;
};

class Generation {
public:
	inline				Generation();

			unsigned	Counter() const	{ return fCounter; }
			unsigned	Size() const	{ return fSize; }

			void		SetCounter(unsigned counter)	{ fCounter = counter; }
			void		SetSize(unsigned size)	{ fSize = size; }

private:
			unsigned	fCounter;
			unsigned	fSize;
};

class DynamicThreadVector {
public:
	inline				DynamicThreadVector();

			void		DestroyAll();

	inline	TLSBlock&	operator[](unsigned dso);

private:
			unsigned	_Size() const
							{ return (*fVector != NULL) ? fGeneration->Size() : 0; }

			status_t	_ResizeVector(unsigned minimumSize);

			TLSBlock**	fVector;
			Generation*	fGeneration;
			TLSBlock	fNullBlock;
};


TLSBlockTemplates*	TLSBlockTemplates::fInstance;


void
TLSBlockTemplate::SetBaseAddress(addr_t baseAddress)
{
	fAddress = (void*)((addr_t)fAddress + baseAddress);
}


TLSBlock
TLSBlockTemplate::CreateBlock()
{
	void* pointer = memalign(fMemoryAlignment, fMemorySize + TLS_DTV_OFFSET);
	if (pointer == NULL)
		return TLSBlock();
	memset(pointer, 0, TLS_DTV_OFFSET);
	memcpy((char*)pointer + TLS_DTV_OFFSET, fAddress, fFileSize);
	if (fMemorySize > fFileSize)
		memset((char*)pointer + TLS_DTV_OFFSET + fFileSize, 0, fMemorySize - fFileSize);
	return TLSBlock(pointer);
}


void
TLSBlockTemplate::CopyInitialData(void* block) const
{
	memcpy(block, fAddress, fFileSize);
	if (fMemorySize > fFileSize)
		memset((char*)block + fFileSize, 0, fMemorySize - fFileSize);
}


TLSBlockTemplates&
TLSBlockTemplates::Get()
{
	if (fInstance == NULL)
		fInstance = new TLSBlockTemplates;
	return *fInstance;
}


/*!	The template table is changed with the loader lock held only, but
	get_tls_address() reads it without the lock, from any thread, also while
	another one loads or unloads an image. So the table is never moved or
	freed while in use, and the count, the generations and the table itself
	are published with release semantics, after what they refer to.
*/
unsigned
TLSBlockTemplates::Register(const TLSBlockTemplate& block)
{
	TLSBlockTemplate newTemplate = block;
	newTemplate.SetGeneration(fGeneration);

	unsigned dso;
	if (!fFreeDSOs.empty()) {
		dso = fFreeDSOs.back();
		fFreeDSOs.pop_back();
		fTemplates[dso] = newTemplate;
	} else {
		if (fCount == fCapacity && !_Grow())
			return unsigned(-1);
		dso = fCount;
		fTemplates[dso] = newTemplate;
		tls_store_release(&fCount, fCount + 1);
	}

	return dso;
}


void
TLSBlockTemplates::Unregister(unsigned dso)
{
	if (dso == unsigned(-1))
		return;

	// Threads still have blocks of this DSO. They must not take them for
	// those of the next image that gets the slot, so the slot becomes newer
	// than every thread, and each destroys its block on its next access to
	// dynamic TLS, before it can see the new image.
	unsigned generation = fGeneration + 1;
	fTemplates[dso].SetGeneration(generation);
	tls_store_release(&fGeneration, generation);

	// Give back its static TLS. Only the end of what is in use can shrink,
	// so the block stays until the ones assigned after it are free as well.
	// The template must not keep the offset: the image it would be copied
	// from is gone.
	size_t staticOffset = fTemplates[dso].StaticOffset();
	if (staticOffset != 0) {
		fTemplates[dso].SetStaticOffset(0);

		for (size_t i = fStaticBlocks.size(); i-- > 0;) {
			if (fStaticBlocks[i].offset == staticOffset) {
				fStaticBlocks[i].free = true;
				break;
			}
		}
		while (!fStaticBlocks.empty() && fStaticBlocks.back().free) {
			fStaticSize = fStaticBlocks.back().base;
			fStaticBlocks.pop_back();
		}
		if (fStaticSize < fStaticLowWater)
			fStaticLowWater = fStaticSize;
	}

	fFreeDSOs.push_back(dso);
}


void
TLSBlockTemplates::SetBaseAddress(unsigned dso, addr_t baseAddress)
{
	if (dso != unsigned(-1))
		fTemplates[dso].SetBaseAddress(baseAddress);
}


unsigned
TLSBlockTemplates::GetGeneration(unsigned dso) const
{
	if (dso == unsigned(-1))
		return tls_load_acquire(&fGeneration);
	return _At(dso).Generation();
}


TLSBlock
TLSBlockTemplates::CreateBlock(unsigned dso)
{
	return _At(dso).CreateBlock();
}


/*!	Puts the TLS block of \a dso into the static TLS of every thread, where
	the initial-exec and local-exec models (R_X86_64_TPOFF64, and what the
	linker resolved in an executable) expect it: at a fixed offset below the
	thread pointer (variant II). For the images loaded with the program, it
	can use up to USER_STATIC_TLS_MAX_SIZE; after InstallStaticBlocks(), for
	libraries loaded later, only what is left of the reserve every thread has.
	Returns whether it fit.
*/
bool
TLSBlockTemplates::AssignStaticBlock(unsigned dso, size_t maxStaticSize)
{
#if USER_STATIC_TLS_MAX_SIZE > 0
	if (dso == unsigned(-1) || dso >= fCount)
		return false;

	TLSBlockTemplate& block = fTemplates[dso];
	if (block.StaticOffset() != 0)
		return true;

	size_t alignment = std::max(block.MemoryAlignment(), (size_t)1);
	if (alignment > B_PAGE_SIZE)
		return false;
	size_t offset = fStaticSize + block.MemorySize();
	offset = (offset + alignment - 1) / alignment * alignment;
	if (offset == 0)
		offset = alignment;
	size_t limit = fStaticReserve != 0
		? fStaticReserve : (size_t)USER_STATIC_TLS_MAX_SIZE;
	if (((offset + 15) & ~(size_t)15) > limit || offset > maxStaticSize)
		return false;

	StaticBlock staticBlock;
	staticBlock.base = fStaticSize;
	staticBlock.offset = offset;
	staticBlock.free = false;
	fStaticBlocks.push_back(staticBlock);

	block.SetStaticOffset(offset);
	fStaticSize = offset;
	return true;
#else
	return false;
#endif
}


size_t
TLSBlockTemplates::StaticOffset(unsigned dso) const
{
	if (dso == unsigned(-1) || dso >= _Count())
		return 0;
	return _At(dso).StaticOffset();
}


#if USER_STATIC_TLS_MAX_SIZE > 0
/*!	Returns the initial contents of the static TLS, \a size bytes that end
	at the thread pointer, or \c NULL if out of memory.
*/
static uint8*
create_static_image(const TLSBlockTemplate* templates, unsigned count,
	size_t size)
{
	uint8* image = (uint8*)malloc(size);
	if (image == NULL)
		return NULL;
	memset(image, 0, size);

	for (unsigned dso = 0; dso < count; dso++) {
		size_t offset = templates[dso].StaticOffset();
		if (offset != 0 && offset <= size)
			templates[dso].CopyInitialData(image + size - offset);
	}
	return image;
}
#endif


/*!	Fills the static TLS of the calling (main) thread, and hands the same
	contents to the kernel, which copies them for every thread created later.
	Every thread also gets USER_STATIC_TLS_SURPLUS more room for libraries
	loaded later. Called after relocation, before any code of the program runs.
*/
status_t
TLSBlockTemplates::InstallStaticBlocks()
{
#if USER_STATIC_TLS_MAX_SIZE > 0
	// The size is not rounded up: a block assigned later must lie entirely
	// below what is installed, as UpdateStaticBlocks() only installs what
	// was added below. The reserve, which is where the stack ends, is: the
	// kernel puts the thread pointer of later threads the reserve above a
	// page boundary, and a multiple of the page size keeps it aligned for
	// every block (AssignStaticBlock() refuses alignments above a page).
	size_t size = fStaticSize;
	size_t reserve = std::min(
		(size + USER_STATIC_TLS_SURPLUS + B_PAGE_SIZE - 1)
			/ B_PAGE_SIZE * B_PAGE_SIZE,
		(size_t)USER_STATIC_TLS_MAX_SIZE);

	uint8* image = NULL;
	if (size != 0) {
		image = create_static_image(fTemplates, fCount, size);
		if (image == NULL)
			return B_NO_MEMORY;
	}

	status_t status = _kern_set_static_tls(image, size, reserve);
	if (status != B_OK) {
		free(image);
		return status;
	}

	fInstalledStaticSize = size;
	fStaticLowWater = size;
	fStaticReserve = reserve;

	if (size != 0) {
		addr_t threadPointer = (addr_t)tls_address(TLS_BASE_ADDRESS_SLOT);
		memcpy((void*)(threadPointer - size), image, size);
	}
#endif
	return B_OK;
}


/*!	After AssignStaticBlock() gave libraries loaded later static TLS from the
	reserve, has the kernel put their initial contents into the static TLS of
	every existing thread and of those created later. Called after relocating
	them, before any of their code runs.

	The kernel gives the existing threads what was added to the size it has.
	Where unloaded libraries gave back static TLS that is now in use again,
	the threads still have what the unloaded libraries left there: the kernel
	is first told how far the static TLS had shrunk, so that all of what is
	above that counts as added.
*/
status_t
TLSBlockTemplates::UpdateStaticBlocks()
{
#if USER_STATIC_TLS_MAX_SIZE > 0
	size_t size = fStaticSize;
	if (fStaticReserve == 0)
		return B_OK;

	if (fStaticLowWater < fInstalledStaticSize) {
		uint8* image = NULL;
		if (fStaticLowWater != 0) {
			image = create_static_image(fTemplates, fCount, fStaticLowWater);
			if (image == NULL)
				return B_NO_MEMORY;
		}

		status_t status = _kern_set_static_tls(image, fStaticLowWater,
			fStaticReserve);
		if (status != B_OK) {
			free(image);
			return status;
		}
		fInstalledStaticSize = fStaticLowWater;
	}

	if (size == fInstalledStaticSize)
		return B_OK;

	uint8* image = create_static_image(fTemplates, fCount, size);
	if (image == NULL)
		return B_NO_MEMORY;

	status_t status = _kern_set_static_tls(image, size, fStaticReserve);
	if (status != B_OK) {
		free(image);
		return status;
	}

	// The previous image stays allocated: a thread being created right now
	// may still be copying it.
	fInstalledStaticSize = size;
	fStaticLowWater = size;
#endif
	return B_OK;
}


TLSBlockTemplates::TLSBlockTemplates()
	:
	fGeneration(0),
	fTemplates(NULL),
	fCount(0),
	fCapacity(0),
	fStaticSize(0),
	fStaticLowWater(0),
	fInstalledStaticSize(0),
	fStaticReserve(0)
{
}


/*!	Replaces the template table with a larger copy. The old table is not
	freed: other threads may be reading it in get_tls_address() right now.
	As each table is twice the size of the previous one, all the old ones
	together take less memory than the current one.
*/
bool
TLSBlockTemplates::_Grow()
{
	unsigned capacity = std::max(fCapacity * 2, 8u);
	TLSBlockTemplate* templates = new(mynothrow) TLSBlockTemplate[capacity];
	if (templates == NULL)
		return false;

	if (fCount > 0)
		memcpy((void*)templates, fTemplates, fCount * sizeof(TLSBlockTemplate));

	tls_store_release(&fTemplates, templates);
	fCapacity = capacity;
	return true;
}


TLSBlock::TLSBlock()
	:
	fPointer(NULL)
{
}


TLSBlock::TLSBlock(void* pointer)
	:
	fPointer(pointer)
{
}


status_t
TLSBlock::Initialize(unsigned dso)
{
	fPointer = TLSBlockTemplates::Get().CreateBlock(dso).fPointer;
	return fPointer != NULL ? B_OK : B_NO_MEMORY;
}


void
TLSBlock::Destroy()
{
	free(fPointer);
	fPointer = NULL;
}


Generation::Generation()
	:
	fCounter(TLSBlockTemplates::Get().GetGeneration(-1)),
	fSize(0)
{
	// A new vector contains only blocks from the current generation. Starting
	// at zero would discard a freshly initialized block on the next access
	// if a TLS image had already been unloaded before this thread's first use.
}


DynamicThreadVector::DynamicThreadVector()
	:
	fVector((TLSBlock**)tls_address(TLS_DYNAMIC_THREAD_VECTOR)),
	fGeneration(NULL)
{
	if (*fVector != NULL)
		fGeneration = (Generation*)*(void**)*fVector;
}


void
DynamicThreadVector::DestroyAll()
{
	for (unsigned i = 0; i < _Size(); i++) {
		TLSBlock& block = (*fVector)[i + 1];
		if (!block.IsInvalid())
			block.Destroy();
	}

	free(*fVector);
	*fVector = NULL;

	delete fGeneration;
	fGeneration = NULL;
}


TLSBlock&
DynamicThreadVector::operator[](unsigned dso)
{
	if (fGeneration == NULL) {
		fGeneration = new Generation;
		if (fGeneration == NULL)
			return fNullBlock;
	}

	unsigned generation = TLSBlockTemplates::Get().GetGeneration(-1);
	if (fGeneration->Counter() < generation) {
		// We need to destroy any blocks whose DSO generation has changed
		// to be greater than our own generation.
		for (unsigned dsoIndex = 0; dsoIndex < _Size(); dsoIndex++) {
			TLSBlock& block = (*fVector)[dsoIndex + 1];
			unsigned dsoGeneration
				= TLSBlockTemplates::Get().GetGeneration(dsoIndex);
			if (dsoGeneration > fGeneration->Counter() && dsoGeneration <= generation)
				block.Destroy();
		}

		fGeneration->SetCounter(generation);
	}

	if (_Size() <= dso) {
		status_t result = _ResizeVector(dso + 1);
		if (result != B_OK)
			return fNullBlock;
	}

	TLSBlock& block = (*fVector)[dso + 1];
	if (block.IsInvalid()) {
		status_t result = block.Initialize(dso);
		if (result != B_OK)
			return fNullBlock;
	}

	return block;
}


status_t
DynamicThreadVector::_ResizeVector(unsigned minimumSize)
{
	static const unsigned kInitialSize = 4;
	unsigned size = std::max(minimumSize, kInitialSize);
	unsigned oldSize = _Size();
	if (size <= oldSize)
		return B_OK;

	void* newVector = realloc(*fVector, (size + 1) * sizeof(TLSBlock));
	if (newVector == NULL)
		return B_NO_MEMORY;

	*fVector = (TLSBlock*)newVector;
	memset((void*)(*fVector + oldSize + 1), 0, (size - oldSize) * sizeof(TLSBlock));

	*(Generation**)*fVector = fGeneration;
	fGeneration->SetSize(size);

	return B_OK;
}


void*
get_tls_address(unsigned dso, addr_t offset)
{
	size_t staticOffset = TLSBlockTemplates::Get().StaticOffset(dso);
	if (staticOffset != 0) {
		return (void*)((addr_t)tls_address(TLS_BASE_ADDRESS_SLOT)
			- staticOffset + offset);
	}

	DynamicThreadVector dynamicThreadVector;
	TLSBlock& block = dynamicThreadVector[dso];
	if (block.IsInvalid())
		return NULL;
	return block + offset;
}


void
destroy_thread_tls()
{
	DynamicThreadVector().DestroyAll();
}

