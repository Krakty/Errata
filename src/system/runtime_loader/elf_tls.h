/*
 * Copyright 2014, Paweł Dziepak, pdziepak@quarnos.org.
 * Distributed under the terms of the MIT License.
 */
#ifndef ELF_TLS_H
#define ELF_TLS_H


#include "runtime_loader_private.h"
#include "utility.h"

#include <thread_defs.h>


class TLSBlock;

class TLSBlockTemplate {
public:
						TLSBlockTemplate()
							: fGeneration(0), fStaticOffset(0) {}
	inline				TLSBlockTemplate(void* address, size_t fileSize,
							size_t memorySize, size_t memoryAlignment);

			void		SetGeneration(unsigned generation)
							{ fGeneration = generation; }
			unsigned	Generation() const	{ return fGeneration; }

			void		SetBaseAddress(addr_t baseAddress);

			TLSBlock	CreateBlock();

			size_t		MemorySize() const	{ return fMemorySize; }
			size_t		MemoryAlignment() const
							{ return fMemoryAlignment; }
			void		CopyInitialData(void* block) const;

			void		SetStaticOffset(size_t offset)
							{ fStaticOffset = offset; }
			size_t		StaticOffset() const	{ return fStaticOffset; }
								// distance of the static block below
								// the thread pointer, 0 if dynamic

private:
			unsigned	fGeneration;
			size_t		fStaticOffset;

			void*		fAddress;
			size_t		fFileSize;
			size_t		fMemorySize;
			size_t		fMemoryAlignment;
};

// TLSBlockTemplates is read without the loader lock. gcc 2 has no __atomic
// built-ins; Haiku's atomic functions are acquire loads and release stores
// built on them where they exist.
static inline unsigned
tls_load_acquire(const unsigned* value)
{
	return (unsigned)atomic_get((int32*)value);
}


static inline void
tls_store_release(unsigned* value, unsigned newValue)
{
	atomic_set((int32*)value, (int32)newValue);
}


template<typename Type> static inline Type*
tls_load_acquire(Type* const* pointer)
{
#ifdef B_HAIKU_64_BIT
	return (Type*)atomic_get64((int64*)pointer);
#else
	return (Type*)atomic_get((int32*)pointer);
#endif
}


template<typename Type> static inline void
tls_store_release(Type** pointer, Type* newValue)
{
#ifdef B_HAIKU_64_BIT
	atomic_set64((int64*)pointer, (int64)newValue);
#else
	atomic_set((int32*)pointer, (int32)newValue);
#endif
}


class TLSBlockTemplates {
public:
	static	TLSBlockTemplates&	Get();

			unsigned	Register(const TLSBlockTemplate& block);
			void		Unregister(unsigned dso);

			void		SetBaseAddress(unsigned dso, addr_t baseAddress);

			unsigned	GetGeneration(unsigned dso) const;

			TLSBlock	CreateBlock(unsigned dso);

			bool		AssignStaticBlock(unsigned dso,
							size_t maxStaticSize = USER_STATIC_TLS_MAX_SIZE);
			size_t		StaticOffset(unsigned dso) const;
			status_t	InstallStaticBlocks();
			status_t	UpdateStaticBlocks();

private:
	inline				TLSBlockTemplates();

			TLSBlockTemplate& _At(unsigned dso) const
								{ return tls_load_acquire(&fTemplates)[dso]; }
			unsigned	_Count() const
								{ return tls_load_acquire(&fCount); }
			bool		_Grow();

	static	TLSBlockTemplates*	fInstance;

			unsigned	fGeneration;

			// Written with the loader lock held, but read without it by
			// get_tls_address(), that is by any thread at any time.
			TLSBlockTemplate*	fTemplates;
			unsigned	fCount;
			unsigned	fCapacity;

			utility::vector<unsigned>	fFreeDSOs;
			size_t		fStaticSize;
			size_t		fInstalledStaticSize;
			size_t		fStaticReserve;
								// 0 until InstallStaticBlocks()
};


TLSBlockTemplate::TLSBlockTemplate(void* address, size_t fileSize,
	size_t memorySize, size_t memoryAlignment)
	:
	fStaticOffset(0),
	fAddress(address),
	fFileSize(fileSize),
	fMemorySize(memorySize),
	fMemoryAlignment(memoryAlignment)
{
}


void*	get_tls_address(unsigned dso, addr_t offset);
void	destroy_thread_tls();


#endif	// ELF_TLS_H
