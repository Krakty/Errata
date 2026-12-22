/*
 * Copyright 2026, Haiku, Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 */

/*!	A BHttpRequest that is still looking up its host name must stop when
	Stop() is called, and must honour its timeout (#16314: HaikuDepot froze
	when it was closed without a route to the name server). The resolver
	waits out its own timeouts and restarts its waits when a signal arrives,
	so before the fix Stop() and the request's timeout both waited for it.

	The lookup must block for the test to mean anything: run it with a name
	server that doesn't answer (in /boot/system/settings/network/resolv.conf,
	for instance "nameserver 192.0.2.1"). When the lookup ends by itself
	before the test stops it, the test reports SKIP.
*/


#include <stdio.h>

#include <DataIO.h>
#include <HttpRequest.h>
#include <OS.h>
#include <Url.h>
#include <UrlProtocolRoster.h>
#include <UrlRequest.h>

using namespace BPrivate::Network;


static const bigtime_t kStopLimit = 1000000;
static const bigtime_t kTimeout = 2000000;


static BUrlRequest*
make_request(const char* host, BMallocIO& output)
{
	BString urlString;
	urlString.SetToFormat("http://%s/", host);
	BUrl url(urlString.String(), true);
	return BUrlProtocolRoster::MakeRequest(url, &output, NULL);
}


static int
test_stop()
{
	BMallocIO output;
	BUrlRequest* request = make_request("stop-16314.renkuos-test.invalid",
		output);
	if (request == NULL) {
		printf("FAIL stop: no request\n");
		return 1;
	}

	thread_id thread = request->Run();
	snooze(500000);
	if (!request->IsRunning()) {
		printf("SKIP stop: the lookup didn't block\n");
		delete request;
		return 0;
	}

	bigtime_t start = system_time();
	request->Stop();
	status_t status;
	wait_for_thread(thread, &status);
	bigtime_t took = system_time() - start;
	delete request;

	if (took > kStopLimit) {
		printf("FAIL stop: Stop() took %" B_PRIdBIGTIME " ms during the "
			"lookup\n", took / 1000);
		return 1;
	}
	printf("PASS stop: Stop() took %" B_PRIdBIGTIME " ms during the lookup\n",
		took / 1000);
	return 0;
}


static int
test_timeout()
{
	BMallocIO output;
	BUrlRequest* request = make_request("timeout-16314.renkuos-test.invalid",
		output);
	BHttpRequest* httpRequest = dynamic_cast<BHttpRequest*>(request);
	if (httpRequest == NULL) {
		printf("FAIL timeout: no request\n");
		delete request;
		return 1;
	}
	httpRequest->SetTimeout(kTimeout);

	bigtime_t start = system_time();
	thread_id thread = request->Run();
	status_t status;
	wait_for_thread(thread, &status);
	bigtime_t took = system_time() - start;
	delete request;

	if (took < kTimeout / 2) {
		printf("SKIP timeout: the lookup ended after %" B_PRIdBIGTIME
			" ms\n", took / 1000);
		return 0;
	}
	if (took > kTimeout + kStopLimit) {
		printf("FAIL timeout: the request took %" B_PRIdBIGTIME " ms with a "
			"%" B_PRIdBIGTIME " ms timeout\n", took / 1000, kTimeout / 1000);
		return 1;
	}
	printf("PASS timeout: the request ended after %" B_PRIdBIGTIME " ms\n",
		took / 1000);
	return 0;
}


int
main()
{
	int failures = test_stop();
	failures += test_timeout();
	return failures == 0 ? 0 : 1;
}
