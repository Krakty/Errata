// SPDX-License-Identifier: MIT
/* directbmp: draws frames the way a BDirectWindow application does, straight
 * into the buffer it is given, the classic way: the drawing thread and
 * DirectConnected() share a lock. Each frame is one flat colour (cycling
 * through a few) with its number in the top rows, like viewbmp, and is drawn
 * row by row over a few milliseconds, as a software renderer would. A
 * captured frame that shows more than one colour inside the window is a tear.
 *
 * By default a frame is drawn with the lock held throughout, as a renderer
 * that copies its finished frame in does. With "bands" the lock is let go
 * between bands of rows, as a renderer that draws tile by tile straight into
 * the screen does.
 *
 * With "bands-fc" it draws in bands and calls FrameComplete() after each
 * frame.
 *
 * usage: directbmp <seconds> [bands|bands-fc]
 */
#include <Application.h>
#include <DirectWindow.h>
#include <Locker.h>
#include <OS.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const uint32 kColors[] = { 0xffff0000, 0xff00ff00, 0xff0000ff, 0xffffff00 };
static const int kW = 480, kH = 360;
static const size_t kInfoSize = B_PAGE_SIZE;

class DirectBmpWindow : public BDirectWindow {
public:
	DirectBmpWindow(double seconds)
		:
		BDirectWindow(BRect(300, 150, 300 + kW - 1, 150 + kH - 1),
			"directbmp", B_TITLED_WINDOW,
			B_NOT_RESIZABLE | B_QUIT_ON_WINDOW_CLOSE),
		fLocker("directbmp"),
		fConnected(false),
		fInfo((direct_buffer_info*)malloc(kInfoSize)),
		fSeconds(seconds),
		fBands(false),
		fFrameComplete(false),
		fStops(0)
	{
	}

	virtual ~DirectBmpWindow()
	{
		Hide();
		Sync();
	}

	virtual void DirectConnected(direct_buffer_info* info)
	{
		fLocker.Lock();
		switch (info->buffer_state & B_DIRECT_MODE_MASK) {
			case B_DIRECT_START:
			case B_DIRECT_MODIFY:
				memcpy(fInfo, info, kInfoSize);
				fConnected = true;
				break;
			case B_DIRECT_STOP:
				fConnected = false;
				fStops++;
				break;
		}
		fLocker.Unlock();
	}

	static int32 DrawThread(void* data)
	{
		return ((DirectBmpWindow*)data)->_Draw();
	}

private:
	int32 _Draw()
	{
		bigtime_t start = system_time(), due = start;
		int n = 0, drawn = 0;
		while (system_time() - start < fSeconds * 1000000) {
			due += 16667;
			snooze_until(due, B_SYSTEM_TIMEBASE);
			uint32 color = kColors[n % 4];
			// Row by row, over a few milliseconds.
			if (!fBands)
				fLocker.Lock();
			for (int band = 0; band < kH; band += 40) {
				if (fBands)
					fLocker.Lock();
				if (fConnected) {
					uint8* bits = (uint8*)fInfo->bits;
					int32 bpr = fInfo->bytes_per_row;
					clipping_rect bounds = fInfo->window_bounds;
					for (uint32 c = 0; c < fInfo->clip_list_count; c++) {
						clipping_rect clip = fInfo->clip_list[c];
						for (int32 y = max_c(clip.top, bounds.top + band);
								y <= min_c(clip.bottom, bounds.top + band + 39);
								y++) {
							int32 row = y - bounds.top;
							uint32* p = (uint32*)(bits + y * bpr);
							for (int32 x = clip.left; x <= clip.right; x++) {
								int32 col = x - bounds.left;
								p[x] = row < 16
									? (((n + 1) >> (col / 30)) & 1
										? 0xffffffff : 0xff000000)
									: color;
							}
						}
					}
				}
				if (fBands)
					fLocker.Unlock();
				snooze(500);
			}
			if (!fBands)
				fLocker.Unlock();
			if (fFrameComplete)
				FrameComplete();
			drawn++;
			n++;
		}
		printf("drew %d frames in %.1f s, %d stops\n", drawn,
			(system_time() - start) / 1e6, (int)fStops);
		PostMessage(B_QUIT_REQUESTED);
		return 0;
	}

	BLocker				fLocker;
	bool				fConnected;
	direct_buffer_info*	fInfo;
	double				fSeconds;
public:
	bool				fBands;
	bool				fFrameComplete;
private:
	int32				fStops;
};

int main(int argc, char** argv)
{
	double seconds = argc > 1 ? atof(argv[1]) : 8;
	BApplication app("application/x-vnd.renku-directbmp");
	DirectBmpWindow* w = new DirectBmpWindow(seconds);
	w->fBands = argc > 2 && strncmp(argv[2], "bands", 5) == 0;
	w->fFrameComplete = argc > 2 && strcmp(argv[2], "bands-fc") == 0;
	w->Show();
	thread_id t = spawn_thread(DirectBmpWindow::DrawThread, "draw",
		B_DISPLAY_PRIORITY, w);
	resume_thread(t);
	app.Run();
	status_t s;
	wait_for_thread(t, &s);
	return 0;
}
