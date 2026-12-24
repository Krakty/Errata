/*
 * Copyright 2011-2021, Haiku, Inc. All Rights Reserved.
 * Distributed under the terms of the MIT License.
 *
 * Authors:
 *		Axel Dörfler <axeld@pinc-software.de>
 *		Rene Gollent <rene@gollent.com>
 *		Oliver Tappe <zooey@hirschkaefer.de>
 *		Stephan Aßmus <superstippi@gmx.de>
 */


#include "FetchFileJob.h"

#include <stdio.h>
#include <string.h>
#include <sys/wait.h>

#include <Autolock.h>
#include <OS.h>

#include <Path.h>
#include <StringForSize.h>
#include <Volume.h>

#ifdef HAIKU_TARGET_PLATFORM_HAIKU
#	include <HttpRequest.h>
#	include <UrlRequest.h>
#	include <UrlProtocolRoster.h>
using namespace BPrivate::Network;
#endif

#include "FetchUtils.h"


namespace BPackageKit {

namespace BPrivate {


#ifdef HAIKU_TARGET_PLATFORM_HAIKU

// Give up on a connection when the server sends nothing for this long, so
// that a stalled download can't hang pkgman forever.
static const bigtime_t kInactivityTimeout = 60000000LL;
// How often a download that went quiet or broke off is resumed.
static const int32 kMaxStallRetries = 5;
// How long to wait before resuming it.
static const bigtime_t kRetryDelay = 1000000LL;


FetchFileJob::FetchFileJob(const BContext& context, const BString& title,
	const BString& fileURL, const BEntry& targetEntry)
	:
	inherited(context, title),
	fFileURL(fileURL),
	fTargetEntry(targetEntry),
	fTargetFile(&targetEntry, B_CREATE_FILE | B_WRITE_ONLY),
	fError(B_ERROR),
	fDownloadProgress(0.0),
	fBytes(0),
	fTotalBytes(0),
	fResumePosition(0),
	fHttpError(false),
	fBadRange(false),
	fUrlRequest(NULL),
	fNoSpace(false),
	fRequestLock("fetch file request"),
	fStopped(false)
{
}


FetchFileJob::~FetchFileJob()
{
	delete fUrlRequest;
}


float
FetchFileJob::DownloadProgress() const
{
	return fDownloadProgress;
}


const char*
FetchFileJob::DownloadURL() const
{
	return fFileURL.String();
}


const char*
FetchFileJob::DownloadFileName() const
{
	return fTargetEntry.Name();
}


off_t
FetchFileJob::DownloadBytes() const
{
	return fBytes;
}


off_t
FetchFileJob::DownloadTotalBytes() const
{
	return fTotalBytes;
}


status_t
FetchFileJob::Execute()
{
	status_t result = fTargetFile.InitCheck();
	if (result != B_OK)
		return result;

	result = FetchUtils::SetFileType(fTargetFile,
		"application/x-vnd.haiku-package");
	if (result != B_OK) {
		fprintf(stderr, "failed to set file type for '%s': %s\n",
			DownloadFileName(), strerror(result));
	}

	int32 stallRetries = 0;
	bool retry;
	do {
		{
			// Stop() must neither use the request of the last attempt
			// while it is deleted, nor get lost between two attempts.
			BAutolock locker(fRequestLock);
			delete fUrlRequest;
			fUrlRequest = NULL;
			if (fStopped) {
				fError = B_CANCELED;
				break;
			}
			fUrlRequest = BUrlProtocolRoster::MakeRequest(fFileURL.String(),
				&fTargetFile, this);
		}
		if (fUrlRequest == NULL)
			return B_BAD_VALUE;

		fUrlRequest->SetTimeout(kInactivityTimeout);

		// Try to resume the download where we left off
		fResumePosition = 0;
		fHttpError = false;
		fBadRange = false;
		BHttpRequest* http = dynamic_cast<BHttpRequest*>(fUrlRequest);
		// Don't let a redirect, at any hop, take an https download to
		// plain http.
		if (http != NULL)
			http->SetRefuseDowngrade(true);
		if (http != NULL && fTargetFile.GetSize(&fResumePosition) == B_OK
			&& fResumePosition > 0) {
			http->SetRangeStart(fResumePosition);
			fTargetFile.Seek(0, SEEK_END);
		} else
			fResumePosition = 0;

		fNoSpace = false;
		thread_id thread = fUrlRequest->Run();
		wait_for_thread(thread, NULL);

		// The connection went quiet or broke off: resume where it stopped,
		// but only a few times, and only when the attempt got some data, or
		// a dead server would have us retry forever. An error answer from
		// the server is not retried: it would only send it again.
		off_t newPosition;
		bool transient = !fHttpError && (fError == B_TIMED_OUT
			|| fError == B_IO_ERROR || fError == B_DEV_TIMEOUT);
		bool progressed = fTargetFile.GetSize(&newPosition) == B_OK
			&& newPosition > fResumePosition;
		// What a server sent for another range than the one asked for is
		// not kept, and there is nothing to resume after it.
		retry = transient && !fBadRange && progressed
			&& stallRetries < kMaxStallRetries;
		if (retry) {
			BAutolock locker(fRequestLock);
			if (fStopped) {
				retry = false;
				fError = B_CANCELED;
			}
		}

		if (fError != B_OK && !retry) {
			// Something went wrong with the download. Remove whatever we
			// wrote to the file, since the content returned by the server was
			// probably not part of the file.
			fTargetFile.SetSize(fResumePosition);
		}

		if (retry) {
			stallRetries++;
			snooze(kRetryDelay);
		}
	} while (retry);

	if (fError == B_DEVICE_FULL && ErrorString().IsEmpty()) {
		// The volume filled up while writing (the server did not say how
		// large the file is, or other writers took the space meanwhile).
		_CheckFreeSpace(-1);
	}

	if (fError == B_OK) {
		result = FetchUtils::MarkDownloadComplete(fTargetFile);
		if (result != B_OK) {
			fprintf(stderr, "failed to mark download '%s' as complete: %s\n",
				DownloadFileName(), strerror(result));
		}
	}

	return fError;
}


void
FetchFileJob::DownloadProgress(BUrlRequest*, off_t bytesReceived,
	off_t bytesTotal)
{
	if (bytesTotal != 0) {
		fBytes = bytesReceived;
		fTotalBytes = bytesTotal;
		fDownloadProgress = (float)bytesReceived/bytesTotal;
		NotifyStateListeners();
	}
}


void
FetchFileJob::HeadersReceived(BUrlRequest* request)
{
	const BHttpResult* httpResult = dynamic_cast<const BHttpResult*>
		(&request->Result());
	if (httpResult == NULL)
		return;

	if (fResumePosition == 0) {
		// not resuming
	} else if (httpResult->StatusCode() == B_HTTP_STATUS_OK) {
		// The server ignored the Range header and sends the whole file:
		// start over instead of appending it to what we have.
		fTargetFile.SetSize(0);
		fTargetFile.Seek(0, SEEK_SET);
		fResumePosition = 0;
	} else if (httpResult->StatusCode() == B_HTTP_STATUS_PARTIAL_CONTENT) {
		// "Content-Range: bytes <first>-<last>/<length>" must start where
		// the file ends.
		off_t start = -1;
		const char* range = httpResult->Headers()["Content-Range"];
		if (range == NULL
			|| sscanf(range, "bytes %" B_SCNdOFF "-", &start) != 1
			|| start != fResumePosition) {
			// Not the bytes that were asked for: don't append them.
			fBadRange = true;
			request->Stop();
			return;
		}
	}

	// Do not start writing a file that cannot fit on the target volume: it
	// would fill the volume up and then fail anyway (haiku#12435).
	// Content-Length is what is still to come, also when resuming.
	if (BHttpRequest::IsSuccessStatusCode(httpResult->StatusCode())
		&& _CheckFreeSpace(httpResult->Length()) == B_DEVICE_FULL) {
		fNoSpace = true;
		request->Stop();
	}
}


void
FetchFileJob::RequestCompleted(BUrlRequest* request, bool success)
{
	if (fNoSpace) {
		fError = B_DEVICE_FULL;
		return;
	}
	if (fBadRange) {
		fError = B_BAD_DATA;
		return;
	}

	fError = request->Status();

	if (success) {
		const BHttpResult* httpResult = dynamic_cast<const BHttpResult*>
			(&request->Result());
		if (httpResult != NULL) {
			uint16 code = httpResult->StatusCode();
			uint16 codeClass = BHttpRequest::StatusCodeClass(code);

			switch (codeClass) {
				case B_HTTP_STATUS_CLASS_CLIENT_ERROR:
				case B_HTTP_STATUS_CLASS_SERVER_ERROR:
					fError = B_IO_ERROR;
					fHttpError = true;
					break;
				case B_HTTP_STATUS_CLASS_REDIRECTION:
					// A redirect that wasn't followed: there is no file.
					fError = B_NOT_SUPPORTED;
					break;
				case B_HTTP_STATUS_CLASS_SUCCESS:
					fError = B_OK;
					break;
				default:
					// No answer at all, or not one we understand.
					fError = B_BAD_DATA;
					break;
			}
			switch (code) {
				case B_HTTP_STATUS_OK:
				case B_HTTP_STATUS_PARTIAL_CONTENT:
					fError = B_OK;
					break;
				case B_HTTP_STATUS_REQUEST_TIMEOUT:
				case B_HTTP_STATUS_GATEWAY_TIMEOUT:
					fError = B_DEV_TIMEOUT;
					break;
				case B_HTTP_STATUS_NOT_IMPLEMENTED:
					fError = B_NOT_SUPPORTED;
					break;
				case B_HTTP_STATUS_UNSUPPORTED_MEDIA_TYPE:
					fError = B_UNKNOWN_MIME_TYPE;
					break;
				case B_HTTP_STATUS_REQUESTED_RANGE_NOT_SATISFIABLE:
					fError = B_RESULT_NOT_REPRESENTABLE; // alias for ERANGE
					break;
				case B_HTTP_STATUS_UNAUTHORIZED:
					fError = B_PERMISSION_DENIED;
					break;
				case B_HTTP_STATUS_FORBIDDEN:
				case B_HTTP_STATUS_METHOD_NOT_ALLOWED:
				case B_HTTP_STATUS_NOT_ACCEPTABLE:
					fError = B_NOT_ALLOWED;
					break;
				case B_HTTP_STATUS_NOT_FOUND:
					fError = B_NAME_NOT_FOUND;
					break;
				case B_HTTP_STATUS_BAD_GATEWAY:
					fError = B_BAD_DATA;
					break;
				default:
					break;
			}

		}
	}

}


void
FetchFileJob::Cleanup(status_t jobResult)
{
	if (jobResult != B_OK)
		fTargetEntry.Remove();
}


status_t
FetchFileJob::Stop()
{
	BAutolock locker(fRequestLock);

	// Also for the attempt that Execute() may be about to make
	fStopped = true;
	if (fUrlRequest == NULL)
		return B_BAD_VALUE;
	return fUrlRequest->Stop();
}


/*!	Returns B_DEVICE_FULL and sets the error string when the volume of the
	target file has less than \a bytesNeeded free bytes. With a negative
	\a bytesNeeded, the volume is known to be full and only the error
	string is set.
*/
status_t
FetchFileJob::_CheckFreeSpace(off_t bytesNeeded)
{
	if (bytesNeeded == 0)
		return B_OK;

	struct stat st;
	if (fTargetFile.GetStat(&st) != B_OK)
		return B_OK;

	BVolume volume(st.st_dev);
	off_t freeBytes = volume.FreeBytes();
	if (volume.InitCheck() != B_OK || freeBytes < 0)
		return B_OK;
	if (bytesNeeded > 0 && bytesNeeded <= freeBytes)
		return B_OK;

	char volumeName[B_FILE_NAME_LENGTH];
	if (volume.GetName(volumeName) != B_OK)
		strlcpy(volumeName, "?", sizeof(volumeName));

	char neededBuffer[128];
	char freeBuffer[128];
	BString message;
	if (bytesNeeded > 0) {
		message.SetToFormat("Not enough free disk space on volume \"%s\" to "
			"download %s: %s needed, %s free.\n", volumeName,
			DownloadFileName(),
			string_for_size(bytesNeeded, neededBuffer, sizeof(neededBuffer)),
			string_for_size(freeBytes, freeBuffer, sizeof(freeBuffer)));
	} else {
		message.SetToFormat("Volume \"%s\" became full while downloading "
			"%s (%s free).\n", volumeName, DownloadFileName(),
			string_for_size(freeBytes, freeBuffer, sizeof(freeBuffer)));
	}
	SetErrorString(message);
	return B_DEVICE_FULL;
}


#else // HAIKU_TARGET_PLATFORM_HAIKU


FetchFileJob::FetchFileJob(const BContext& context, const BString& title,
	const BString& fileURL, const BEntry& targetEntry)
	:
	inherited(context, title),
	fFileURL(fileURL),
	fTargetEntry(targetEntry),
	fTargetFile(&targetEntry, B_CREATE_FILE | B_WRITE_ONLY),
	fDownloadProgress(0.0),
	fBytes(0),
	fTotalBytes(0)
{
}


FetchFileJob::~FetchFileJob()
{
}


float
FetchFileJob::DownloadProgress() const
{
	return fDownloadProgress;
}


const char*
FetchFileJob::DownloadURL() const
{
	return fFileURL.String();
}


const char*
FetchFileJob::DownloadFileName() const
{
	return fTargetEntry.Name();
}


off_t
FetchFileJob::DownloadBytes() const
{
	return fBytes;
}


off_t
FetchFileJob::DownloadTotalBytes() const
{
	return fTotalBytes;
}


status_t
FetchFileJob::Execute()
{
	return B_UNSUPPORTED;
}


status_t
FetchFileJob::Stop()
{
	return B_UNSUPPORTED;
}


void
FetchFileJob::Cleanup(status_t jobResult)
{
	if (jobResult != B_OK)
		fTargetEntry.Remove();
}


#endif // HAIKU_TARGET_PLATFORM_HAIKU

}	// namespace BPrivate

}	// namespace BPackageKit
