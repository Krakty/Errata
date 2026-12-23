// SPDX-License-Identifier: MIT
/* viewbmp: presents frames the way the Vulkan WSI (wsi_common_renku.cpp)
 * does: two BBitmaps, alternately filled and made the view bitmap with
 * SetViewBitmap() + Sync(), paced at 60 Hz. Each frame is one flat colour
 * (cycling through a few), so a captured frame that shows more than one of
 * them inside the view is a tear.
 *
 * usage: viewbmp <seconds>
 */
#include <Application.h>
#include <Bitmap.h>
#include <View.h>
#include <Window.h>
#include <OS.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const uint32 kColors[] = { 0xffff0000, 0xff00ff00, 0xff0000ff, 0xffffff00 };
static const int kW = 480, kH = 360;

struct Args { BView* view; double seconds; };
static bigtime_t gLock[4096], gSync[4096];
static int cmp(const void* a, const void* b)
{
	bigtime_t x = *(const bigtime_t*)a, y = *(const bigtime_t*)b;
	return x < y ? -1 : x > y;
}

static int32 present_thread(void* data)
{
	Args* a = (Args*)data;
	BRect frame(0, 0, kW - 1, kH - 1);
	BBitmap* bitmaps[2] = { new BBitmap(frame, 0, B_RGB32), new BBitmap(frame, 0, B_RGB32) };
	int next = 0;
	bigtime_t start = system_time(), due = start;
	int n = 0;
	while (system_time() - start < a->seconds * 1000000) {
		BBitmap* b = bitmaps[next];
		uint32 c = kColors[n % 4];
		uint32* p = (uint32*)b->Bits();
		int32 stride = b->BytesPerRow() / 4;
		for (int y = 0; y < kH; y++)
			for (int x = 0; x < kW; x++)
				p[y * stride + x] = c;
		// the frame number, in 16 blocks of 30 pixels in the top 16 rows
		for (int y = 0; y < 16; y++)
			for (int x = 0; x < kW; x++)
				p[y * stride + x] = ((n + 1) >> (x / 30)) & 1 ? 0xffffffff : 0xff000000;
		due += 16667;
		snooze_until(due, B_SYSTEM_TIMEBASE);
		bigtime_t t0 = system_time();
		if (a->view->LockLooperWithTimeout(100000) != B_OK)
			continue;
		bigtime_t t1 = system_time();
		a->view->SetViewBitmap(b, frame, frame, B_FOLLOW_TOP | B_FOLLOW_LEFT, 0);
		a->view->Sync();
		a->view->UnlockLooper();
		bigtime_t t2 = system_time();
		if (n < 4096) { gLock[n] = t1 - t0; gSync[n] = t2 - t1; }
		next ^= 1;
		n++;
	}
	printf("presented %d frames in %.1f s\n", n, (system_time() - start) / 1e6);
	int m = n < 4096 ? n : 4096;
	if (m > 0) {
		qsort(gLock, m, sizeof(bigtime_t), cmp);
		qsort(gSync, m, sizeof(bigtime_t), cmp);
		printf("lock us: median %lld p90 %lld max %lld; set+sync us: median %lld p90 %lld max %lld\n",
			(long long)gLock[m / 2], (long long)gLock[m * 9 / 10], (long long)gLock[m - 1],
			(long long)gSync[m / 2], (long long)gSync[m * 9 / 10], (long long)gSync[m - 1]);
	}
	be_app->PostMessage(B_QUIT_REQUESTED);
	return 0;
}

int main(int argc, char** argv)
{
	double seconds = argc > 1 ? atof(argv[1]) : 8;
	BApplication app("application/x-vnd.renku-viewbmp");
	BWindow* w = new BWindow(BRect(300, 150, 300 + kW - 1, 150 + kH - 1), "viewbmp",
		B_TITLED_WINDOW, B_NOT_RESIZABLE | B_QUIT_ON_WINDOW_CLOSE);
	BView* v = new BView(w->Bounds(), "v", B_FOLLOW_ALL, B_WILL_DRAW);
	v->SetViewColor(B_TRANSPARENT_COLOR);
	w->AddChild(v);
	w->Show();
	Args a = { v, seconds };
	thread_id t = spawn_thread(present_thread, "present", B_DISPLAY_PRIORITY, &a);
	resume_thread(t);
	app.Run();
	status_t s;
	wait_for_thread(t, &s);
	return 0;
}
