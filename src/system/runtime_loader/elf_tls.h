/*
 * Copyright 2014, Paweł Dziepak, pdziepak@quarnos.org.
 * Distributed under the terms of the MIT License.
 */
#ifndef ELF_TLS_H
#define ELF_TLS_H


#include "runtime_loader_private.h"
#include "utility.h"

#include <thread_defs.h>


/*!	Loads with acquire and stores with release semantics, for what
	get_tls_address() reads without the loader lock. gcc 2, which builds the
	runtime loader of x86_gcc2, has no __atomic builtins; there it is x86
	only, where plain aligned loads and stores already have these semantics,
	and compiler barriers on both sides keep the compiler from moving other
	accesses across them or reusing an earlier load.
*/
#if __GNUC__ < 4
static inline void
tls_compiler_barrier()
{
	// Not in the templates below: gcc 2 rejects asm in a template function.
	__asm__ __volatile__("" : : : "memory");
}
#endif


template<typename Type>
static inline Type
tls_load_acquire(const Type* pointer)
{
#if __GNUC__ >= 4
	return __atomic_load_n(pointer, __ATOMIC_ACQUIRE);
#else
	tls_compiler_barrier();
	Type value = *pointer;
	tls_compiler_barrier();
	return value;
#endif
}


template<typename Type>
static inline void
tls_store_release(Type* pointer, Type value)
{
#if __GNUC__ >= 4
	__atomic_store_n(pointer, value, __ATOMIC_RELEASE);
#else
	tls_compiler_barrier();
	*pointer = value;
	tls_compiler_barrier();
#endif
}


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

			// The blocks in the static TLS, in the order they were
			// assigned. The space of an unloaded image can be used again
			// once all blocks assigned after it are free, too.
			struct StaticBlock {
				size_t	base;	// fStaticSize before the block was assigned
				size_t	offset;	// the block's StaticOffset()
				bool	free;
			};
			utility::vector<StaticBlock>	fStaticBlocks;

			size_t		fStaticSize;
			size_t		fStaticLowWater;
								// lowest fStaticSize since what the kernel
								// has was installed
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
