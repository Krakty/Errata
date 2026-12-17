/*
 * Copyright 2012, Alex Smith, alex@alex-smith.me.uk.
 * Distributed under the terms of the MIT License.
 */


#include "runtime_loader_private.h"
#include "elf_symbol_lookup.h"
#include "elf_tls.h"
#include "images.h"

#include <runtime_loader.h>
#include <tls.h>

#include <string.h>
#include <stdio.h>
#include <stdlib.h>


static status_t
relocate_rela(image_t* rootImage, image_t* image, Elf64_Rela* rel,
	size_t relLength, SymbolLookupCache* cache)
{
	for (size_t i = 0; i < relLength / sizeof(Elf64_Rela); i++) {
		int type = ELF64_R_TYPE(rel[i].r_info);
		int symIndex = ELF64_R_SYM(rel[i].r_info);
		Elf64_Addr symAddr = 0;
		image_t* symbolImage = NULL;

		// Resolve the symbol, if any.
		if (symIndex != 0) {
			Elf64_Sym* sym = SYMBOL(image, symIndex);

			status_t status = resolve_symbol(rootImage, image, sym, cache,
				&symAddr, &symbolImage);
			if (status != B_OK) {
				TRACE(("resolve symbol \"%s\" returned: %" B_PRId32 "\n",
					SYMNAME(image, sym), status));
				printf("resolve symbol \"%s\" returned: %" B_PRId32 "\n",
					SYMNAME(image, sym), status);
				return status;
			}
		}

		// Address of the relocation.
		Elf64_Addr relocAddr = image->regions[0].delta + rel[i].r_offset;

		// Calculate the relocation value.
		Elf64_Addr relocValue;
		switch (type) {
			case R_X86_64_NONE:
				continue;
			case R_X86_64_64:
			case R_X86_64_GLOB_DAT:
			case R_X86_64_JUMP_SLOT:
				relocValue = symAddr + rel[i].r_addend;
				break;
			case R_X86_64_PC32:
				relocValue = symAddr + rel[i].r_addend - rel[i].r_offset;
				break;
			case R_X86_64_RELATIVE:
				relocValue = image->regions[0].delta + rel[i].r_addend;
				break;
			case R_X86_64_DTPMOD64:
			{
				// For a module in the static TLS, the module ID passed to
				// __tls_get_addr() is the block's offset below the thread
				// pointer, marked with the top bit, so that it need not ask
				// the runtime loader (see libroot's tls.cpp).
				unsigned dso = symbolImage == NULL
					? image->dso_tls_id : symbolImage->dso_tls_id;
				size_t staticOffset
					= TLSBlockTemplates::Get().StaticOffset(dso);
				relocValue = staticOffset != 0
					? TLS_STATIC_MODULE_FLAG | staticOffset : dso;
				break;
			}
			case R_X86_64_DTPOFF32:
			case R_X86_64_DTPOFF64:
				relocValue = symAddr;
				break;
			case R_X86_64_TPOFF32:
			case R_X86_64_TPOFF64:
			{
				// initial-exec: offset from the thread pointer to the
				// variable in the static TLS
				image_t* tlsImage = symbolImage != NULL ? symbolImage : image;
				size_t staticOffset = TLSBlockTemplates::Get().StaticOffset(
					tlsImage->dso_tls_id);
				if (staticOffset == 0) {
					FATAL("%s: initial-exec TLS reference into %s, which has "
						"no static TLS\n", image->path, tlsImage->path);
					return B_BAD_DATA;
				}
				relocValue = symAddr + rel[i].r_addend - staticOffset;
				break;
			}
			default:
				TRACE(("unhandled relocation type %d\n", type));
				return B_BAD_DATA;
		}

		if (type == R_X86_64_PC32 || type == R_X86_64_DTPOFF32
			|| type == R_X86_64_TPOFF32)
			*(Elf32_Addr *)relocAddr = relocValue;
		else
			*(Elf64_Addr *)relocAddr = relocValue;
	}

	return B_OK;
}


// #pragma mark - lazy binding


// How runtime_loader_lazy_bind_entry saves the extended register state (the
// vector argument registers): 0 = fxsave, 1 = xsave, 2 = xsavec; with which
// feature mask, and how much stack that takes.
extern "C" {
__attribute__((visibility("hidden"))) uint32 gLazyBindSaveMode;
__attribute__((visibility("hidden"))) uint64 gLazyBindSaveMask;
__attribute__((visibility("hidden"))) uint64 gLazyBindSaveSize;

__attribute__((visibility("hidden"))) void runtime_loader_lazy_bind_entry();
__attribute__((visibility("hidden"))) addr_t runtime_loader_lazy_bind(
	image_t* image, uint64 relocationIndex);
}


static inline void
cpuid(uint32 leaf, uint32 subLeaf, uint32* eax, uint32* ebx, uint32* ecx,
	uint32* edx)
{
	__asm__ __volatile__("cpuid"
		: "=a" (*eax), "=b" (*ebx), "=c" (*ecx), "=d" (*edx)
		: "a" (leaf), "c" (subLeaf));
}


static void
init_lazy_binding_save_area()
{
	static bool sInitialized = false;
	if (sInitialized)
		return;
	sInitialized = true;

	gLazyBindSaveMode = 0;
	gLazyBindSaveMask = 0;
	gLazyBindSaveSize = 512;

	uint32 eax, ebx, ecx, edx;
	cpuid(0, 0, &eax, &ebx, &ecx, &edx);
	if (eax < 0xd)
		return;

	cpuid(1, 0, &eax, &ebx, &ecx, &edx);
	const uint32 kXsave = 1 << 26, kOsXsave = 1 << 27;
	if ((ecx & (kXsave | kOsXsave)) != (kXsave | kOsXsave))
		return;

	uint32 xcr0Low, xcr0High;
	__asm__ __volatile__("xgetbv" : "=a" (xcr0Low), "=d" (xcr0High) : "c" (0));
	uint64 xcr0 = ((uint64)xcr0High << 32) | xcr0Low;

	// x87, SSE, AVX, and the AVX-512 opmask and upper ZMM registers: all
	// the state an argument may be passed in. Not AMX.
	const uint64 kArgumentState = 0x01 | 0x02 | 0x04 | 0x20 | 0x40 | 0x80;

	cpuid(0xd, 0, &eax, &ebx, &ecx, &edx);
	uint32 size = ebx;
		// standard format size for the features enabled in XCR0; the
		// compacted format of a subset is never larger
	if (size < 512 + 64)
		return;

	cpuid(0xd, 1, &eax, &ebx, &ecx, &edx);
	gLazyBindSaveMode = (eax & (1 << 1)) != 0 ? 2 : 1;
	gLazyBindSaveMask = xcr0 & kArgumentState;
	gLazyBindSaveSize = size;
}


/*!	Called by runtime_loader_lazy_bind_entry (from PLT0) on the first call
	through a PLT entry of \a image: binds the entry and returns its target.
	Thread-safe; several threads may bind the same entry, with the same
	result.
*/
addr_t
runtime_loader_lazy_bind(image_t* image, uint64 relocationIndex)
{
	Elf64_Rela* rel = (Elf64_Rela*)image->pltrel + relocationIndex;
	addr_t target = resolve_lazy_symbol(image, ELF64_R_SYM(rel->r_info))
		+ rel->r_addend;

	addr_t* slot = (addr_t*)(image->regions[0].delta + rel->r_offset);
	__atomic_store_n(slot, target, __ATOMIC_RELEASE);
	return target;
}


/*!	Leaves the R_X86_64_JUMP_SLOT relocations of \a image to be bound on the
	first call: their GOT entries keep pointing back into the PLT, which
	pushes the relocation index and jumps to PLT0, which pushes GOT[1] (the
	image) and jumps to GOT[2] (the runtime loader). Other PLT relocations are
	done right away.
*/
static status_t
relocate_plt_lazily(image_t* rootImage, image_t* image,
	SymbolLookupCache* cache)
{
	init_lazy_binding_save_area();

	Elf64_Rela* rel = (Elf64_Rela*)image->pltrel;
	size_t count = image->pltrel_len / sizeof(Elf64_Rela);
	addr_t delta = image->regions[0].delta;

	for (size_t i = 0; i < count; i++) {
		if (ELF64_R_TYPE(rel[i].r_info) != R_X86_64_JUMP_SLOT) {
			status_t status = relocate_rela(rootImage, image, rel + i,
				sizeof(Elf64_Rela), cache);
			if (status != B_OK)
				return status;
			continue;
		}

		*(addr_t*)(delta + rel[i].r_offset) += delta;
	}

	image->plt_got[1] = (addr_t)image;
	image->plt_got[2] = (addr_t)&runtime_loader_lazy_bind_entry;
	image->lazy_root = rootImage;
	return B_OK;
}


status_t
arch_relocate_image(image_t* rootImage, image_t* image,
	SymbolLookupCache* cache)
{
	status_t status;

	// No REL on x86_64.

	// Perform RELA relocations.
	if (image->rela) {
		status = relocate_rela(rootImage, image, image->rela, image->rela_len,
			cache);
		if (status != B_OK)
			return status;
	}

	// PLT relocations (they are RELA on x86_64).
	if (image->pltrel) {
		if ((image->flags & RFLAG_BIND_LAZILY) != 0 && image->plt_got != NULL)
			return relocate_plt_lazily(rootImage, image, cache);

		status = relocate_rela(rootImage, image, (Elf64_Rela*)image->pltrel,
			image->pltrel_len, cache);
		if (status != B_OK)
			return status;
	}

	return B_OK;
}
