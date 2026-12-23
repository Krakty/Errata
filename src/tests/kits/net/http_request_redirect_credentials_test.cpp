/*
 * Copyright 2026, RenkuOS contributors.
 * SPDX-License-Identifier: MIT
 */

/*!	The user name and password set on a BHttpRequest, and the Authorization
	and Cookie fields among the header fields set on it, are for the server
	the request is made to. They must not go to another origin (scheme, host
	or port) that a redirect leads to, and must go again when a redirect
	leads back.

	Two servers in this process, A and B, on 127.0.0.1 with different ports
	(A also as "localhost"), record what each request brings:

		/open           200
		/secret         401 with a Basic challenge, 200 with any Authorization
		/go?<url>       302 to <url>
		/secretgo?<url> like /secret, but 302 to <url> instead of 200

	http_request_redirect_credentials_test [<https-prefix>]

	With <https-prefix>, a URL that answers 302 to whatever follows it (for
	example https://host:port/redirect?to=), a request to it is redirected
	to server B: from https to http.
*/


#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include <Autolock.h>
#include <DataIO.h>
#include <HttpHeaders.h>
#include <HttpRequest.h>
#include <HttpResult.h>
#include <Locker.h>
#include <OS.h>
#include <String.h>
#include <Url.h>
#include <UrlContext.h>
#include <UrlProtocolRoster.h>
#include <UrlRequest.h>

using namespace BPrivate::Network;



static const char* kBearer = "Bearer own-token";
static const char* kCookie = "session=own-cookie";


struct Record {
	int		port;
	BString	path;
	BString	host;
	BString	authorization;
	BString	cookie;
};

static const int kMaxRecords = 64;
static Record sRecords[kMaxRecords];
static int sRecordCount;
static BLocker sRecordLock("records");
static int sFailures;


static void
check(bool ok, const char* what, const char* detail = "")
{
	printf("%s %s%s%s\n", ok ? "ok  " : "FAIL", what, detail[0] != '\0' ? ": " : "",
		detail);
	fflush(stdout);
	if (!ok)
		sFailures++;
}


static BString
field_value(const BString& header, const char* name)
{
	BString start("\r\n");
	start << name << ":";
	int32 position = header.IFindFirst(start);
	if (position < 0)
		return "";
	position += start.Length();
	int32 end = header.FindFirst("\r\n", position);
	BString value;
	header.CopyInto(value, position, end - position);
	value.Trim();
	return value;
}


static void
serve(int client, int port)
{
	BString header;
	char c;
	while (header.Length() < 16384 && recv(client, &c, 1, 0) == 1) {
		header.Append(c, 1);
		if (header.EndsWith("\r\n\r\n"))
			break;
	}

	// "GET <path> HTTP/1.1"
	int32 space = header.FindFirst(' ');
	int32 space2 = header.FindFirst(' ', space + 1);
	BString path;
	if (space > 0 && space2 > space)
		header.CopyInto(path, space + 1, space2 - space - 1);

	Record record;
	record.port = port;
	record.path = path;
	record.host = field_value(header, "Host");
	record.authorization = field_value(header, "Authorization");
	record.cookie = field_value(header, "Cookie");
	sRecordLock.Lock();
	if (sRecordCount < kMaxRecords)
		sRecords[sRecordCount++] = record;
	sRecordLock.Unlock();

	BString target;
	int32 query = path.FindFirst('?');
	if (query >= 0) {
		path.CopyInto(target, query + 1, path.Length() - query - 1);
		path.Truncate(query);
	}

	BString response;
	bool authorized = !record.authorization.IsEmpty();
	if ((path == "/secret" || path == "/secretgo") && !authorized) {
		response = "HTTP/1.1 401 Unauthorized\r\n"
			"WWW-Authenticate: Basic realm=\"test\"\r\n"
			"Content-Length: 0\r\nConnection: close\r\n\r\n";
	} else if (path == "/go" || path == "/secretgo") {
		response << "HTTP/1.1 302 Found\r\nLocation: " << target
			<< "\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
	} else if (path == "/secret" || path == "/open") {
		response = "HTTP/1.1 200 OK\r\nContent-Length: 2\r\n"
			"Connection: close\r\n\r\nok";
	} else {
		response = "HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\n"
			"Connection: close\r\n\r\n";
	}
	send(client, response.String(), response.Length(), 0);
}


static int32
server_thread(void* data)
{
	int listener = (int)(addr_t)data;
	sockaddr_storage address;
	socklen_t length = sizeof(address);
	getsockname(listener, (sockaddr*)&address, &length);
	int port = ntohs(address.ss_family == AF_INET
		? ((sockaddr_in*)&address)->sin_port
		: ((sockaddr_in6*)&address)->sin6_port);

	while (true) {
		int client = accept(listener, NULL, NULL);
		if (client < 0) {
			if (errno == EINTR)
				continue;
			return 0;
		}
		serve(client, port);
		close(client);
	}
}


/*!	Starts a server on 127.0.0.1, port \a port (0: any), and on ::1 with the
	same port if \a both, as "localhost" may be either. Returns the port.
*/
static int
start_server(int port, bool both)
{
	int listener = socket(AF_INET, SOCK_STREAM, 0);
	sockaddr_in address;
	memset(&address, 0, sizeof(address));
	address.sin_family = AF_INET;
	address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	address.sin_port = htons(port);
	socklen_t length = sizeof(address);
	if (listener < 0 || bind(listener, (sockaddr*)&address, length) != 0
		|| listen(listener, 8) != 0
		|| getsockname(listener, (sockaddr*)&address, &length) != 0) {
		perror("listener");
		exit(2);
	}
	resume_thread(spawn_thread(server_thread, "server", B_NORMAL_PRIORITY,
		(void*)(addr_t)listener));

	if (both) {
		int listener6 = socket(AF_INET6, SOCK_STREAM, 0);
		sockaddr_in6 address6;
		memset(&address6, 0, sizeof(address6));
		address6.sin6_family = AF_INET6;
		address6.sin6_addr = in6addr_loopback;
		address6.sin6_port = address.sin_port;
		if (listener6 >= 0
			&& bind(listener6, (sockaddr*)&address6, sizeof(address6)) == 0
			&& listen(listener6, 8) == 0) {
			resume_thread(spawn_thread(server_thread, "server6",
				B_NORMAL_PRIORITY, (void*)(addr_t)listener6));
		}
	}
	return ntohs(address.sin_port);
}


/*!	Runs a request for \a url with user name and password, or with its own
	Authorization and Cookie header fields if \a ownFields. Returns the HTTP
	status, or a negative error.
*/
static int32
fetch(const char* url, bool ownFields)
{
	sRecordLock.Lock();
	sRecordCount = 0;
	sRecordLock.Unlock();

	BUrlContext* context = new BUrlContext();
	context->AcquireReference();
	BMallocIO output;
	BUrlRequest* request = BUrlProtocolRoster::MakeRequest(BUrl(url, true),
		&output, NULL, context);
	BHttpRequest* http = dynamic_cast<BHttpRequest*>(request);
	if (http == NULL) {
		printf("no HTTP request for %s\n", url);
		exit(2);
	}
	if (ownFields) {
		BHttpHeaders headers;
		headers.AddHeader("Authorization", kBearer);
		headers.AddHeader("Cookie", kCookie);
		headers.AddHeader("X-Other", "kept");
		http->SetHeaders(headers);
	} else {
		http->SetUserName("user");
		http->SetPassword("pass");
	}
	http->SetTimeout(10000000);

	thread_id thread = http->Run();
	status_t exitValue;
	wait_for_thread(thread, &exitValue);

	int32 result = http->Status();
	if (result == B_OK) {
		result = dynamic_cast<const BHttpResult&>(http->Result())
			.StatusCode();
	}
	delete request;
	context->ReleaseReference();
	return result;
}


/*!	How many of the recorded requests to \a port (0: any) and \a host (NULL:
	any) brought credentials, and how many there were.
*/
static void
count(int port, const char* host, int& total, int& withCredentials)
{
	total = withCredentials = 0;
	BAutolock _(sRecordLock);
	for (int i = 0; i < sRecordCount; i++) {
		if ((port != 0 && sRecords[i].port != port)
			|| (host != NULL && !sRecords[i].host.IStartsWith(host))) {
			continue;
		}
		total++;
		if (!sRecords[i].authorization.IsEmpty()
			|| !sRecords[i].cookie.IsEmpty()) {
			withCredentials++;
		}
	}
}


static BString
describe(int32 status)
{
	BString text;
	text << "status " << status << ";";
	BAutolock _(sRecordLock);
	for (int i = 0; i < sRecordCount; i++) {
		text << " [" << sRecords[i].host << sRecords[i].path;
		if (!sRecords[i].authorization.IsEmpty())
			text << " Authorization: " << sRecords[i].authorization;
		if (!sRecords[i].cookie.IsEmpty())
			text << " Cookie: " << sRecords[i].cookie;
		text << "]";
	}
	return text;
}


int
main(int argc, char** argv)
{
	int portA = start_server(0, true);
	int portB = start_server(0, false);
	char url[512];
	int total;
	int with;
	int32 status;

	// user name and password

	snprintf(url, sizeof(url), "http://127.0.0.1:%d/secret", portA);
	status = fetch(url, false);
	count(portA, NULL, total, with);
	check(status == 200 && total == 2 && with == 1,
		"no redirect: the credentials answer the 401", describe(status));

	snprintf(url, sizeof(url),
		"http://127.0.0.1:%d/go?http://127.0.0.1:%d/secret", portA, portA);
	status = fetch(url, false);
	count(portA, NULL, total, with);
	check(status == 200 && total == 3 && with == 1,
		"redirect within the origin: the credentials answer the 401",
		describe(status));

	snprintf(url, sizeof(url),
		"http://127.0.0.1:%d/go?http://127.0.0.1:%d/secret", portA, portB);
	status = fetch(url, false);
	count(portB, NULL, total, with);
	check(status == 401 && total >= 1 && with == 0,
		"redirect to another port: no credentials for its 401",
		describe(status));

	snprintf(url, sizeof(url),
		"http://127.0.0.1:%d/go?http://localhost:%d/secret", portA, portA);
	status = fetch(url, false);
	count(0, "localhost", total, with);
	check(status == 401 && total >= 1 && with == 0,
		"redirect to another host name: no credentials for its 401",
		describe(status));

	snprintf(url, sizeof(url),
		"http://127.0.0.1:%d/secretgo?http://127.0.0.1:%d/secret", portA,
		portB);
	status = fetch(url, false);
	count(portB, NULL, total, with);
	int totalA;
	int withA;
	count(portA, NULL, totalA, withA);
	check(status == 401 && total >= 1 && with == 0 && withA == 1,
		"authenticated, then redirected to another port: no credentials "
		"there", describe(status));

	snprintf(url, sizeof(url),
		"http://127.0.0.1:%d/secretgo?http://127.0.0.1:%d/open", portA, portB);
	status = fetch(url, false);
	count(portB, NULL, total, with);
	check(status == 200 && total == 1 && with == 0,
		"authenticated, then redirected to an open page elsewhere: no "
		"credentials there", describe(status));

	snprintf(url, sizeof(url), "http://127.0.0.1:%d/go?http://127.0.0.1:%d/"
		"go?http://127.0.0.1:%d/secret", portA, portB, portA);
	status = fetch(url, false);
	count(portB, NULL, total, with);
	count(portA, NULL, totalA, withA);
	check(status == 200 && total == 1 && with == 0 && withA == 1,
		"redirect away and back: the credentials answer the origin's 401",
		describe(status));

	// own Authorization and Cookie fields

	snprintf(url, sizeof(url),
		"http://127.0.0.1:%d/go?http://127.0.0.1:%d/open", portA, portA);
	status = fetch(url, true);
	count(portA, NULL, total, with);
	check(status == 200 && total == 2 && with == 2,
		"own fields, redirect within the origin: sent to both",
		describe(status));

	snprintf(url, sizeof(url),
		"http://127.0.0.1:%d/go?http://127.0.0.1:%d/open", portA, portB);
	status = fetch(url, true);
	count(portB, NULL, total, with);
	count(portA, NULL, totalA, withA);
	check(status == 200 && total == 1 && with == 0 && withA == 1,
		"own fields, redirect to another port: not sent there",
		describe(status));

	snprintf(url, sizeof(url),
		"http://127.0.0.1:%d/go?http://localhost:%d/open", portA, portA);
	status = fetch(url, true);
	count(0, "localhost", total, with);
	check(status == 200 && total == 1 && with == 0,
		"own fields, redirect to another host name: not sent there",
		describe(status));

	if (argc > 1) {
		// from https to http
		snprintf(url, sizeof(url), "%shttp://127.0.0.1:%d/secret", argv[1],
			portB);
		status = fetch(url, false);
		count(portB, NULL, total, with);
		check(status == 401 && total >= 1 && with == 0,
			"redirect from https to http: no credentials for its 401",
			describe(status));

		snprintf(url, sizeof(url), "%shttp://127.0.0.1:%d/open", argv[1],
			portB);
		status = fetch(url, true);
		count(portB, NULL, total, with);
		check(status == 200 && total == 1 && with == 0,
			"own fields, redirect from https to http: not sent there",
			describe(status));
	}

	printf("%s: %d failure(s)\n", sFailures == 0 ? "PASS" : "FAIL", sFailures);
	return sFailures == 0 ? 0 : 1;
}
