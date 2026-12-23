/*
 * Copyright 2026, Haiku, Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	Ticket #16414: a BPath added to a message with AddFlat() came back from
	FindRef() as an entry_ref with an empty name. BPath::Flatten() wrote the
	entry_ref through a struct, which on x86_64 has 4 bytes of padding after
	the dev_t, while BMessage stores entry_refs packed (AddRef(), FindRef()).
	The name ended up 4 bytes later than FindRef() reads it (and 4 bytes past
	the end of the flattened size). Unflatten() had the same mismatch for refs
	added with AddRef().

	The test round-trips paths both ways (AddFlat() -> FindRef(), AddRef() ->
	FindFlat()) and compares the result with the original path.
*/


#include <stdio.h>
#include <string.h>

#include <Entry.h>
#include <Message.h>
#include <Path.h>


static int sFailures = 0;


static void
check(const char* what, const char* path, const char* result)
{
	if (result == NULL || strcmp(path, result) != 0) {
		printf("FAIL: %s %s -> \"%s\"\n", what, path,
			result != NULL ? result : "(null)");
		sFailures++;
	} else
		printf("ok: %s %s\n", what, path);
}


int
main()
{
	const char* paths[] = {
		"/boot/home",
		"/boot/home/Desktop",
		"/boot/home/path_flatten_test_does_not_exist",
		"/boot/system/lib/libbe.so",
	};

	for (size_t i = 0; i < sizeof(paths) / sizeof(paths[0]); i++) {
		const char* path = paths[i];
		// BPath flattened, read as entry_ref
		BPath original(path);
		BMessage message;
		entry_ref ref;
		if (message.AddFlat("refs", &original) != B_OK
			|| message.FindRef("refs", &ref) != B_OK) {
			printf("FAIL: AddFlat/FindRef %s: error\n", path);
			sFailures++;
		} else {
			BPath result(&ref);
			check("AddFlat -> FindRef", path, result.Path());
		}

		// entry_ref added, read as BPath
		entry_ref pathRef;
		BMessage refMessage;
		BPath result;
		if (get_ref_for_path(path, &pathRef) != B_OK
			|| refMessage.AddRef("refs", &pathRef) != B_OK
			|| refMessage.FindFlat("refs", &result) != B_OK) {
			printf("FAIL: AddRef/FindFlat %s: error\n", path);
			sFailures++;
		} else
			check("AddRef -> FindFlat", path, result.Path());

		// BPath flattened, read as BPath
		BPath flat;
		if (message.FindFlat("refs", &flat) != B_OK) {
			printf("FAIL: AddFlat/FindFlat %s: error\n", path);
			sFailures++;
		} else
			check("AddFlat -> FindFlat", path, flat.Path());
	}

	printf("%d failures\n", sFailures);
	return sFailures == 0 ? 0 : 1;
}
