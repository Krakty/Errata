/*
 * Copyright 2026, Errata contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

/*!	Limits on what one client can make the app_server keep or walk for its
	pictures and layers:
	- layers nested in layers were blended recursively, as deep as the
	  client had begun them;
	- a picture that is being recorded grew without limit;
	- uploaded picture data was allocated by the size that the message
	  announced, not by what it held.

	Nests 100000 layers, records 320 MiB of bitmaps into one picture, and
	uploads pictures with sizes that do not match their data. The server
	must survive, draw the layers it does keep, stop the picture from
	growing beyond its limit, and refuse the uploads.
*/


#include "ValidationTest.h"

#include <AppServerLink.h>
#include <PictureProtocol.h>
#include <ServerProtocol.h>


class CountingIO : public BDataIO {
public:
	CountingIO()
		:
		fSize(0)
	{
	}

	virtual ssize_t Read(void* buffer, size_t size)
	{
		return B_NOT_SUPPORTED;
	}

	virtual ssize_t Write(const void* buffer, size_t size)
	{
		fSize += size;
		return size;
	}

	off_t Size() const
	{
		return fSize;
	}

private:
	off_t	fSize;
};


static status_t
upload(int32 announcedSize, const void* data, int32 size)
{
	BPrivate::AppServerLink link;
	link.StartMessage(AS_CREATE_PICTURE);
	link.Attach<int32>(0);
	link.Attach<int32>(announcedSize);
	if (size > 0)
		link.Attach(data, size);

	int32 code = B_ERROR;
	status_t status = link.FlushWithReply(code);
	if (status != B_OK)
		return status;
	if (code == B_OK) {
		int32 token;
		link.Read<int32>(&token);
		link.StartMessage(AS_DELETE_PICTURE);
		link.Attach<int32>(token);
		link.Flush();
	}
	return code;
}


static bool
limits_case(BWindow* window, BView* view)
{
	bool ok = true;

	// layers in layers
	const int32 kDepth = 100000;
	view->SetHighColor(255, 255, 255);
	view->FillRect(view->Bounds());
	view->SetHighColor(255, 0, 0);
	for (int32 i = 0; i < kDepth; i++)
		view->BeginLayer(255);
	view->FillRect(BRect(20, 20, 120, 120));
	for (int32 i = 0; i < kDepth; i++)
		view->EndLayer();
	rgb_color color = view_pixel(view, BPoint(70, 70));
	if (color.red != 255 || color.green != 0 || color.blue != 0) {
		printf("what was drawn in the innermost layer: %d %d %d\n", color.red,
			color.green, color.blue);
		ok = false;
	}
	// all layers were ended: this is drawn at once, not kept for a layer
	view->SetHighColor(0, 0, 255);
	view->FillRect(BRect(20, 20, 120, 120));
	color = view_pixel(view, BPoint(70, 70));
	if (color.red != 0 || color.green != 0 || color.blue != 255) {
		printf("after as many EndLayer() as BeginLayer(): %d %d %d\n",
			color.red, color.green, color.blue);
		ok = false;
	}

	// uploads whose announced size is not what the message holds
	uint8 data[64];
	memset(data, 0, sizeof(data));
	static const int32 kSizes[] = { 0x7fffffff, 0x10000001, 1 << 20, 65,
		-1, (int32)0x80000000 };
	for (size_t i = 0; i < sizeof(kSizes) / sizeof(kSizes[0]); i++) {
		status_t status = upload(kSizes[i], data, sizeof(data));
		if (status == B_OK) {
			printf("upload of 64 bytes announced as %" B_PRId32
				": accepted\n", kSizes[i]);
			ok = false;
		}
	}
	if (upload(sizeof(data), data, sizeof(data)) != B_OK) {
		printf("a proper upload was refused\n");
		ok = false;
	}

	// a recorded picture that grows: 20 bitmaps of 16 MiB
	BBitmap* bitmap = new BBitmap(BRect(0, 0, 2047, 2047), B_RGB32);
	if (bitmap->InitCheck() != B_OK) {
		printf("no memory for the test bitmap\n");
		return false;
	}
	memset(bitmap->Bits(), 0x80, bitmap->BitsLength());
	view->BeginPicture(new BPicture);
	for (int32 i = 0; i < 20; i++) {
		view->DrawBitmap(bitmap, BPoint(0, 0));
		view->Sync();
	}
	BPicture* picture = view->EndPicture();
	delete bitmap;
	CountingIO counter;
	status_t status = picture != NULL ? picture->Flatten(&counter) : B_ERROR;
	printf("recorded picture: %" B_PRIdOFF " bytes (%s)\n", counter.Size(),
		strerror(status));
	if (counter.Size() > (256 + 17) * 1024 * 1024) {
		printf("no limit to the size of a recorded picture\n");
		ok = false;
	}
	delete picture;

	return ok;
}


int
main()
{
	return run_validation_test("picture_limits_test", limits_case,
		600000000);
}
