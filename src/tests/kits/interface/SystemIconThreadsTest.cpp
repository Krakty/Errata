/*
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

/*!	BIconUtils::GetSystemIcon() keeps the resources of libbe.so in a static
	object that it set up, and loaded from, without a lock. Two threads that
	asked for their first system icon at the same time, as two windows that
	show an alert each do, crashed in BResources (StyledEdit aborted that
	way when two documents asked "Save changes?" at once).

	Asks for the alert icons from several threads at once, as the first
	thing the program does. The race is only at the first use, so
	system_icon_threads_test.sh runs this many times.
*/


#include <stdio.h>
#include <string.h>

#include <Application.h>
#include <Bitmap.h>
#include <IconUtils.h>
#include <OS.h>


static const int kThreadCount = 8;
static const char* const kIcons[] = {
	"dialog-information", "dialog-idea", "dialog-warning", "dialog-error"
};
static sem_id sStart;
static int32 sFailures;


static status_t
icon_thread(void* data)
{
	const char* name = kIcons[(addr_t)data % 4];
	BBitmap bitmap(BRect(0, 0, 31, 31), 0, B_RGBA32);

	acquire_sem(sStart);

	status_t status = BIconUtils::GetSystemIcon(name, &bitmap);
	if (status != B_OK) {
		printf("GetSystemIcon(\"%s\"): %s\n", name, strerror(status));
		atomic_add(&sFailures, 1);
	}
	return 0;
}


int
main()
{
	BApplication app("application/x-vnd.Errata-SystemIconThreadsTest");

	sStart = create_sem(0, "start");
	thread_id threads[kThreadCount];
	for (int i = 0; i < kThreadCount; i++) {
		threads[i] = spawn_thread(icon_thread, "icon", B_NORMAL_PRIORITY,
			(void*)(addr_t)i);
		resume_thread(threads[i]);
	}
	snooze(20000);
	release_sem_etc(sStart, kThreadCount, 0);

	for (int i = 0; i < kThreadCount; i++) {
		status_t result;
		wait_for_thread(threads[i], &result);
	}

	printf(sFailures == 0 ? "PASS\n" : "FAIL\n");
	return sFailures == 0 ? 0 : 1;
}
