/*
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


#include "VesaSettings.h"

#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>

#include <File.h>
#include <String.h>


static bool
is_mode_line(const BString& line)
{
	int32 start = 0;
	while (start < line.Length()
		&& (line[start] == ' ' || line[start] == '\t')) {
		start++;
	}
	if (line.Length() - start < 4 || strncmp(line.String() + start, "mode", 4))
		return false;

	char next = line.Length() > start + 4 ? line[start + 4] : '\0';
	return next == '\0' || next == ' ' || next == '\t';
}


/*!	Sets the "mode" line of the vesa driver settings file at \a path.
	Everything else in the file (like "bios_patching") is kept. A file that
	exists but has no write permission is left alone: the user made it
	read-only on purpose, and the file system won't stop root from writing
	it.
	\return \c B_NOT_ALLOWED for a read-only file.
*/
status_t
update_vesa_mode_settings(const char* path, int32 width, int32 height,
	int32 depth)
{
	BString contents;

	struct stat st;
	if (stat(path, &st) == 0) {
		if (!S_ISREG(st.st_mode))
			return S_ISDIR(st.st_mode) ? B_IS_A_DIRECTORY : B_BAD_VALUE;
		if ((st.st_mode & (S_IWUSR | S_IWGRP | S_IWOTH)) == 0)
			return B_NOT_ALLOWED;

		BFile file(path, B_READ_ONLY);
		status_t status = file.InitCheck();
		if (status != B_OK)
			return status;

		char* buffer = contents.LockBuffer(st.st_size + 1);
		if (buffer == NULL)
			return B_NO_MEMORY;
		ssize_t bytesRead = file.Read(buffer, st.st_size);
		contents.UnlockBuffer(bytesRead > 0 ? bytesRead : 0);
		if (bytesRead < 0)
			return bytesRead;
	} else if (errno != ENOENT)
		return errno;

	BString modeLine;
	modeLine.SetToFormat("mode %" B_PRId32 " %" B_PRId32 " %" B_PRId32,
		width, height, depth);

	// Replace the first mode line, drop any further ones, keep the rest.
	BString result;
	bool replaced = false;
	int32 start = 0;
	while (start < contents.Length()) {
		int32 end = contents.FindFirst('\n', start);
		if (end < 0)
			end = contents.Length();

		BString line;
		contents.CopyInto(line, start, end - start);
		if (is_mode_line(line)) {
			if (!replaced)
				result << modeLine << "\n";
			replaced = true;
		} else
			result << line << "\n";

		start = end + 1;
	}
	if (!replaced)
		result << modeLine << "\n";

	BFile file(path, B_CREATE_FILE | B_WRITE_ONLY | B_ERASE_FILE);
	status_t status = file.InitCheck();
	if (status != B_OK)
		return status;

	ssize_t bytesWritten = file.Write(result.String(), result.Length());
	if (bytesWritten < 0)
		return bytesWritten;
	if (bytesWritten != result.Length())
		return B_IO_ERROR;

	return B_OK;
}
