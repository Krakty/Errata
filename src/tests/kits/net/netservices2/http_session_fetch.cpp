/*
 * Copyright 2026, RenkuOS contributors.
 * SPDX-License-Identifier: MIT
 */

/*!	Fetches URLs with one BHttpSession, all at once, as an application that
	makes many requests would (HaikuDepot, for example), and reports each
	result and the total time. Used to test HTTP/2 against local servers.

	http_session_fetch [-r <repeat>] [-p <post-bytes>] [-q] <url>...

	-r  fetch the list of URLs this many times (all requests run concurrently)
	-p  send a POST with a body of this many bytes instead of a GET
	-q  only print the summary
	-k  cancel all requests this many milliseconds after starting them, then
	    fetch the first URL again on the same session (it must still work)
	-x  send the requests through the HTTP proxy at host:port
	-a  user:password for the proxy (Basic, sent only to the proxy)

	Each line: index, HTTP status, body bytes, FNV-1a hash of the body (or
	the error). The exit status is 0 only if every request got a 2xx status.
*/


#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <memory>
#include <vector>

#include <DataIO.h>
#include <ErrorsExt.h>
#include <ExclusiveBorrow.h>
#include <HttpFields.h>
#include <HttpRequest.h>
#include <HttpResult.h>
#include <HttpSession.h>
#include <NetServicesDefs.h>
#include <OS.h>
#include <Url.h>

using namespace BPrivate::Network;


static uint32
fnv1a(const char* data, size_t size)
{
	uint32 hash = 2166136261u;
	for (size_t i = 0; i < size; i++) {
		hash ^= (uint8)data[i];
		hash *= 16777619u;
	}
	return hash;
}


int
main(int argc, char** argv)
{
	int repeat = 1;
	ssize_t postBytes = -1;
	bool quiet = false;
	bigtime_t cancelAfter = -1;
	BString proxyHost;
	uint16 proxyPort = 0;
	BString proxyUser;
	BString proxyPassword;
	int option;
	while ((option = getopt(argc, argv, "r:p:qk:x:a:")) != -1) {
		switch (option) {
			case 'r':
				repeat = atoi(optarg);
				break;
			case 'p':
				postBytes = atol(optarg);
				break;
			case 'q':
				quiet = true;
				break;
			case 'k':
				cancelAfter = atol(optarg) * 1000LL;
				break;
			case 'x':
			{
				const char* colon = strrchr(optarg, ':');
				if (colon == NULL)
					return 2;
				proxyHost.SetTo(optarg, colon - optarg);
				proxyPort = atoi(colon + 1);
				break;
			}
			case 'a':
			{
				const char* colon = strchr(optarg, ':');
				if (colon == NULL)
					return 2;
				proxyUser.SetTo(optarg, colon - optarg);
				proxyPassword = colon + 1;
				break;
			}
			default:
				fprintf(stderr, "usage: %s [-r repeat] [-p post-bytes] [-q] [-k ms] [-x host:port] [-a user:pass] <url>...\n",
					argv[0]);
				return 2;
		}
	}
	if (optind >= argc) {
		fprintf(stderr, "usage: %s [-r repeat] [-p post-bytes] [-q] [-k ms] [-x host:port] [-a user:pass] <url>...\n", argv[0]);
		return 2;
	}

	BHttpSession session;
	if (proxyPort != 0) {
		if (proxyUser.IsEmpty())
			session.SetProxy(proxyHost, proxyPort);
		else
			session.SetProxy(proxyHost, proxyPort, proxyUser, proxyPassword);
	}
	std::vector<BHttpResult> results;
	std::vector<BExclusiveBorrow<BMallocIO>> bodies;
		// the bodies go to memory, so that binary data is kept as it is
	bigtime_t start = system_time();

	try {
		for (int round = 0; round < repeat; round++) {
			for (int i = optind; i < argc; i++) {
				BHttpRequest request(BUrl(argv[i], true));
				request.SetTimeout(30000000);
				if (postBytes >= 0) {
					auto body = std::make_unique<BMallocIO>();
					std::vector<char> data(postBytes);
					for (ssize_t j = 0; j < postBytes; j++)
						data[j] = 'a' + j % 26;
					body->Write(data.data(), postBytes);
					body->Seek(0, SEEK_SET);
					request.SetMethod(BHttpMethod::Post);
					request.SetRequestBody(std::move(body), "application/octet-stream",
						postBytes);
				}
				bodies.push_back(make_exclusive_borrow<BMallocIO>());
				results.push_back(session.Execute(std::move(request),
					BBorrow<BDataIO>(bodies.back())));
			}
		}
	} catch (const BError& error) {
		fprintf(stderr, "cannot start request: %s\n", error.DebugMessage().String());
		return 1;
	}

	int cancelled = 0;
	if (cancelAfter >= 0) {
		snooze(cancelAfter);
		for (auto& result: results)
			session.Cancel(result);
	}

	int failures = 0;
	off_t totalBytes = 0;
	for (size_t i = 0; i < results.size(); i++) {
		try {
			const BHttpStatus& status = results[i].Status();
			results[i].Body();
				// waits for the end of the request
			const BMallocIO& body = *bodies[i];
			size_t size = body.BufferLength();
			totalBytes += size;
			if (status.code < 200 || status.code > 299)
				failures++;
			if (!quiet) {
				printf("%zu %d %zu %08" B_PRIx32 "\n", i, status.code, size,
					fnv1a(static_cast<const char*>(body.Buffer()), size));
			}
		} catch (const BNetworkRequestError& error) {
			if (error.Type() == BNetworkRequestError::Canceled) {
				cancelled++;
				continue;
			}
			failures++;
			printf("%zu error %s\n", i, error.DebugMessage().String());
		} catch (const BError& error) {
			failures++;
			printf("%zu error %s\n", i, error.DebugMessage().String());
		} catch (const std::exception& error) {
			failures++;
			printf("%zu error %s\n", i, error.what());
		}
	}

	bigtime_t elapsed = system_time() - start;
	printf("requests %zu failures %d cancelled %d bytes %" B_PRIdOFF " time %.3f ms\n",
		results.size(), failures, cancelled, totalBytes, elapsed / 1000.0);

	if (cancelAfter >= 0) {
		// The session must still work after the cancellations
		auto body = make_exclusive_borrow<BMallocIO>();
		auto result = session.Execute(BHttpRequest(BUrl(argv[optind], true)),
			BBorrow<BDataIO>(body));
		try {
			int code = result.Status().code;
			result.Body();
			printf("after cancel: %d %zu\n", code, body->BufferLength());
			if (code < 200 || code > 299)
				failures++;
		} catch (const BError& error) {
			printf("after cancel: error %s\n", error.DebugMessage().String());
			failures++;
		}
	}
	return failures == 0 ? 0 : 1;
}
