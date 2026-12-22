/*
 * Copyright 2009-2010, Ingo Weinhold, ingo_weinhold@gmx.de.
 * Distributed under the terms of the MIT License.
 */
#ifndef ELF_SYMBOL_LOOKUP_H
#define ELF_SYMBOL_LOOKUP_H


#include <stdlib.h>
#include <string.h>

#include <runtime_loader.h>


// values for SymbolLookupInfo::flags
#define LOOKUP_FLAG_DEFAULT_VERSION	0x01


uint32 elf_hash(const char* name);
uint32 elf_gnuhash(const char* name);


struct SymbolLookupInfo {
	const char*				name;
	int32					type;
	uint32					hash, gnuhash;
	uint32					flags;
	const elf_version_info*	version;
	elf_sym*				requestingSymbol;

	SymbolLookupInfo(const char* name, int32 type,
		const elf_version_info* version = NULL, uint32 flags = 0,
		elf_sym* requestingSymbol = NULL)
		:
		name(name),
		type(type),
		hash(0),
		gnuhash(0),
		flags(flags),
		version(version),
		requestingSymbol(requestingSymbol)
	{
	}
};


/*!	Returns the number of entries of \a image's dynamic symbol table, from
	its DT_HASH table, or, for an image that has only DT_GNU_HASH, from the
	end of the last hash chain.
*/
static inline uint32
image_symbol_count(const image_t* image)
{
	if (image->symhash != NULL)
		return image->symhash[1];
	if (image->gnuhash.buckets == NULL)
		return 0;

	// the symbols before the first hashed one are not in the table
	uint32 count = image->gnuhash.buckets + image->gnuhash.bucket_count
		- image->gnuhash.chain0;
	uint32 lastChain = 0;
	for (uint32 i = 0; i < image->gnuhash.bucket_count; i++) {
		if (image->gnuhash.buckets[i] > lastChain)
			lastChain = image->gnuhash.buckets[i];
	}
	if (lastChain == 0)
		return count;

	while ((image->gnuhash.chain0[lastChain] & 1) == 0)
		lastChain++;
	return lastChain + 1;
}


struct SymbolLookupCache {
	SymbolLookupCache(image_t* image)
		:
		fTableSize(image_symbol_count(image)),
		fValues(NULL),
		fDSOs(NULL),
		fValuesResolved(NULL)
	{
		if (fTableSize > 0) {
			fValues = (addr_t*)malloc(sizeof(addr_t) * fTableSize);
			fDSOs = (image_t**)malloc(sizeof(image_t*) * fTableSize);

			size_t elementCount = (fTableSize + 31) / 32;
			fValuesResolved = (uint32*)malloc(4 * elementCount);

			if (fValues == NULL || fDSOs == NULL || fValuesResolved == NULL) {
				free(fValuesResolved);
				fValuesResolved = NULL;
				free(fValues);
				fValues = NULL;
				free(fDSOs);
				fDSOs = NULL;
				fTableSize = 0;
			} else {
				memset(fValuesResolved, 0, 4 * elementCount);
			}
		}
	}

	~SymbolLookupCache()
	{
		free(fValuesResolved);
		free(fValues);
		free(fDSOs);
	}

	bool IsSymbolValueCached(size_t index) const
	{
		return index < fTableSize
			&& (fValuesResolved[index / 32] & (1 << (index % 32))) != 0;
	}

	addr_t SymbolValueAt(size_t index) const
	{
		return fValues[index];
	}

	addr_t SymbolValueAt(size_t index, image_t** image) const
	{
		if (image)
			*image = fDSOs[index];
		return fValues[index];
	}

	void SetSymbolValueAt(size_t index, addr_t value, image_t* image)
	{
		if (index < fTableSize) {
			fValues[index] = value;
			fDSOs[index] = image;
			fValuesResolved[index / 32] |= 1 << (index % 32);
		}
	}

private:
	size_t		fTableSize;
	addr_t*		fValues;
	image_t**	fDSOs;
	uint32*		fValuesResolved;
};


void		patch_defined_symbol(image_t* image, const char* name,
				void** symbol, int32* type);
void		patch_undefined_symbol(image_t* rootImage, image_t* image,
				const char* name, image_t** foundInImage, void** symbol,
				int32* type);

elf_sym*	find_symbol(image_t* image, const SymbolLookupInfo& lookupInfo);
status_t	find_symbol(image_t* image, const SymbolLookupInfo& lookupInfo,
				void** _location);
status_t	find_symbol_breadth_first(image_t* image,
				const SymbolLookupInfo& lookupInfo, image_t** _foundInImage,
				void** _location);
elf_sym*	find_undefined_symbol_dependencies_only(image_t* rootImage, image_t* image,
				const SymbolLookupInfo& lookupInfo, image_t** foundInImage);
elf_sym*	find_undefined_symbol_global(image_t* rootImage, image_t* image,
				const SymbolLookupInfo& lookupInfo, image_t** foundInImage);
elf_sym*	find_undefined_symbol_add_on(image_t* rootImage, image_t* image,
				const SymbolLookupInfo& lookupInfo, image_t** foundInImage);
elf_sym*	find_undefined_symbol_lazy(image_t* rootImage, image_t* image,
				const SymbolLookupInfo& lookupInfo, image_t** foundInImage);

addr_t		resolve_lazy_symbol(image_t* image, uint32 symbolIndex);


#endif	// ELF_SYMBOL_LOOKUP_H
