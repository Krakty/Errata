/*
 * Copyright 2008, Ingo Weinhold, ingo_weinhold@gmx.de.
 * Copyright 2003-2010, Axel Dörfler, axeld@pinc-software.de.
 * Distributed under the terms of the MIT License.
 *
 * Copyright 2002, Manuel J. Petit. All rights reserved.
 * Distributed under the terms of the NewOS License.
 */


#include <libroot_private.h>

#include <dlfcn.h>
#include <stdio.h>
#include <string.h>

#include <runtime_loader.h>
#include <user_runtime.h>


// Error state of the last failed dl*() call, reported (once) by dlerror().
// Note, this is not thread-safe.
static status_t sStatus;
static char sErrorObject[B_PATH_NAME_LENGTH];
static char sErrorMessage[B_PATH_NAME_LENGTH + 128];


static void
set_status(status_t status, const char* object)
{
	sStatus = status;
	if (status < B_OK && object != NULL)
		strlcpy(sErrorObject, object, sizeof(sErrorObject));
	else
		sErrorObject[0] = '\0';
}


void *
dlopen(char const *name, int mode)
{
	void* handle;
	void* caller = __builtin_return_address(0);
	image_id imageID = __gRuntimeLoader->load_library(name, mode, caller,
		&handle);

	set_status(imageID >= 0 ? B_OK : imageID, name);

	return imageID >= 0 ? handle : NULL;
}


void *
dlsym(void *handle, char const *name)
{
	void* location;
	status_t status;
	void* caller = NULL;

	if (handle == RTLD_NEXT) {
		caller = __builtin_return_address(0);
	}

	status = __gRuntimeLoader->get_library_symbol(handle, caller, name,
		&location);
	set_status(status, name);

	if (status < B_OK)
		return NULL;

	return location;
}


int
dlclose(void *handle)
{
	status_t status = __gRuntimeLoader->unload_library(handle);
	set_status(status, NULL);
	return status;
}


char *
dlerror(void)
{
	// POSIX: return NULL if no error occurred since the last call, and
	// report each error only once. Like other systems, name the object or
	// symbol the error is about.
	if (sStatus >= B_OK)
		return NULL;

	if (sErrorObject[0] != '\0') {
		snprintf(sErrorMessage, sizeof(sErrorMessage), "%s: %s",
			sErrorObject, strerror(sStatus));
	} else
		strlcpy(sErrorMessage, strerror(sStatus), sizeof(sErrorMessage));

	sStatus = B_OK;
	sErrorObject[0] = '\0';
	return sErrorMessage;
}


int
dladdr(const void *address, Dl_info *info)
{
	image_id image;
	char* imagePath;
	char* symbolName;
	void* location;
	image_info imageInfo;

	status_t status = __gRuntimeLoader->get_nearest_symbol_at_address(address,
		&image, &imagePath, NULL, &symbolName, NULL, &location, NULL);
	if (status == B_OK)
		status = get_image_info(image, &imageInfo);
	set_status(status, NULL);
	if (status != B_OK)
		return 0;

	info->dli_fname = imagePath;
	info->dli_fbase = imageInfo.text;
	info->dli_sname = symbolName;
	info->dli_saddr = location;

	return 1;
}


// __libc_dl*** wrappers
// We use a mixed glibc / bsd libc, and glibc wants these
void *__libc_dlopen(const char *name);
void *__libc_dlsym(void *handle, const char *name);
void __libc_dlclose(void *handle);

void *
__libc_dlopen(const char *name)
{
	return dlopen(name, 0);
}


void *
__libc_dlsym(void *handle, const char *name)
{
	return dlsym(handle, name);
}


void
__libc_dlclose(void *handle)
{
	dlclose(handle);
}
