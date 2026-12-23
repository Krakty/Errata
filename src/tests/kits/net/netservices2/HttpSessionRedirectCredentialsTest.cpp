/*
 * Copyright 2026, RenkuOS contributors.
 * SPDX-License-Identifier: MIT
 */

/*!	What BHttpSession sends to the server a redirect leads to: the
	authentication set with BHttpRequest::SetAuthentication() and the
	Authorization and Cookie fields among the request's own fields are for
	the origin (scheme, host and port) the request was made for, and must
	not follow a redirect to another one.

	Two servers in this process, A and B, on 127.0.0.1 with different ports
	(A also as "localhost"), record what each request brings: /open answers
	200, /go?<url> answers 302 to <url>.

	HttpSessionRedirectCredentialsTest [<https-prefix>]

	With <https-prefix>, a URL that answers 302 to whatever follows it (for
	example https://host:port/redirect?to= of h2edge -std), requests to it
	are redirected to server B: from https to http.
*/


#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include <mutex>
#include <string>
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
using namespace std::literals;


struct Record {
	int port;
	std::string path;
	std::string host;
	std::string authorization;
	std::string cookie;
};

static std::vector<Record> sRecords;
static std::mutex sRecordLock;
static int sFailures;


static void
check(bool ok, const char* what, const std::string& detail = "")
{
	printf("%s %s%s%s\n", ok ? "ok  " : "FAIL", what, detail.empty() ? "" : ": ",
		detail.c_str());
	fflush(stdout);
	if (!ok)
		sFailures++;
}


static std::string
field_value(const std::string& header, const char* name)
{
	std::string start = "\r\n"s + name + ":";
	for (size_t i = 0; i + start.size() <= header.size(); i++) {
		if (strncasecmp(header.c_str() + i, start.c_str(), start.size()) != 0)
			continue;
		size_t begin = header.find_first_not_of(' ', i + start.size());
		return header.substr(begin, header.find("\r\n", begin) - begin);
	}
	return "";
}


static void
serve(int client, int port)
{
	std::string header;
	char c;
	while (header.size() < 16384 && recv(client, &c, 1, 0) == 1) {
		header += c;
		if (header.size() >= 4 && header.compare(header.size() - 4, 4, "\r\n\r\n") == 0)
			break;
	}

	size_t space = header.find(' ');
	size_t space2 = header.find(' ', space + 1);
	if (space == std::string::npos || space2 == std::string::npos)
		return;
	std::string path = header.substr(space + 1, space2 - space - 1);
	{
		std::lock_guard<std::mutex> lock(sRecordLock);
		sRecords.push_back(Record{port, path, field_value(header, "Host"),
			field_value(header, "Authorization"), field_value(header, "Cookie")});
	}

	std::string response;
	if (path.compare(0, 4, "/go?") == 0) {
		response = "HTTP/1.1 302 Found\r\nLocation: " + path.substr(4)
			+ "\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
	} else
		response = "HTTP/1.1 200 OK\r\nContent-Length: 2\r\nConnection: close\r\n\r\nok";
	send(client, response.data(), response.size(), 0);
}


static status_t
server_thread(void* data)
{
	int listener = (int)(addr_t)data;
	sockaddr_storage address;
	socklen_t length = sizeof(address);
	getsockname(listener, (sockaddr*)&address, &length);
	int port = ntohs(address.ss_family == AF_INET ? ((sockaddr_in*)&address)->sin_port
		: ((sockaddr_in6*)&address)->sin6_port);

	while (true) {
		int client = accept(listener, NULL, NULL);
		if (client < 0) {
			if (errno == EINTR)
				continue;
			return B_OK;
		}
		serve(client, port);
		close(client);
	}
}


/*!	Starts a server on 127.0.0.1 (any port), and on ::1 with the same port
	if \a both, as "localhost" may be either. Returns the port.
*/
static int
start_server(bool both)
{
	int listener = socket(AF_INET, SOCK_STREAM, 0);
	sockaddr_in address = {};
	address.sin_family = AF_INET;
	address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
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
		sockaddr_in6 address6 = {};
		address6.sin6_family = AF_INET6;
		address6.sin6_addr = in6addr_loopback;
		address6.sin6_port = address.sin_port;
		if (listener6 >= 0 && bind(listener6, (sockaddr*)&address6, sizeof(address6)) == 0
			&& listen(listener6, 8) == 0) {
			resume_thread(spawn_thread(server_thread, "server6", B_NORMAL_PRIORITY,
				(void*)(addr_t)listener6));
		}
	}
	return ntohs(address.sin_port);
}


/*!	Fetches \a url with SetAuthentication(), or with own Authorization and
	Cookie fields if \a ownFields. Returns the status, 0 on an error.
*/
static int
fetch(const std::string& url, bool ownFields)
{
	{
		std::lock_guard<std::mutex> lock(sRecordLock);
		sRecords.clear();
	}

	BHttpSession session;
	BHttpRequest request(BUrl(url.c_str(), true));
	request.SetTimeout(10000000);
	if (ownFields) {
		BHttpFields fields;
		fields.AddField("Authorization"sv, "Bearer own-token"sv);
		fields.AddField("Cookie"sv, "session=own-cookie"sv);
		fields.AddField("X-Other"sv, "kept"sv);
		request.SetFields(fields);
	} else
		request.SetAuthentication({"user", "pass"});

	auto body = make_exclusive_borrow<BMallocIO>();
	auto result = session.Execute(std::move(request), BBorrow<BDataIO>(body));
	try {
		int status = result.Status().code;
		result.Body();
		return status;
	} catch (const BError& error) {
		printf("     %s\n", error.DebugMessage().String());
		return 0;
	}
}


/*!	How many of the recorded requests to \a port (0: any) and \a host
	(NULL: any) brought credentials, and how many there were.
*/
static void
count(int port, const char* host, int& total, int& withCredentials)
{
	total = withCredentials = 0;
	std::lock_guard<std::mutex> lock(sRecordLock);
	for (const Record& record: sRecords) {
		if ((port != 0 && record.port != port)
			|| (host != NULL && record.host.compare(0, strlen(host), host) != 0)) {
			continue;
		}
		total++;
		if (!record.authorization.empty() || !record.cookie.empty())
			withCredentials++;
	}
}


static std::string
describe(int status)
{
	std::string text = "status " + std::to_string(status) + ";";
	std::lock_guard<std::mutex> lock(sRecordLock);
	for (const Record& record: sRecords) {
		text += " [" + record.host + record.path;
		if (!record.authorization.empty())
			text += " Authorization: " + record.authorization;
		if (!record.cookie.empty())
			text += " Cookie: " + record.cookie;
		text += "]";
	}
	return text;
}


int
main(int argc, char** argv)
{
	std::string a = "http://127.0.0.1:" + std::to_string(start_server(true));
	int portA = atoi(a.c_str() + a.rfind(':') + 1);
	int portB = start_server(false);
	std::string b = "http://127.0.0.1:" + std::to_string(portB);
	std::string aByName = "http://localhost:" + std::to_string(portA);
	int total;
	int with;

	for (bool ownFields: {false, true}) {
		const char* kind = ownFields ? "own fields" : "SetAuthentication()";
		auto name = [kind](const char* what) { return std::string(kind) + ", " + what; };

		int status = fetch(a + "/go?" + a + "/open", ownFields);
		count(portA, NULL, total, with);
		check(status == 200 && total == 2 && with == 2,
			name("redirect within the origin: sent to both").c_str(), describe(status));

		status = fetch(a + "/go?" + b + "/open", ownFields);
		count(portB, NULL, total, with);
		int totalA;
		int withA;
		count(portA, NULL, totalA, withA);
		check(status == 200 && total == 1 && with == 0 && withA == 1,
			name("redirect to another port: not sent there").c_str(), describe(status));

		status = fetch(a + "/go?" + aByName + "/open", ownFields);
		count(0, "localhost", total, with);
		check(status == 200 && total == 1 && with == 0,
			name("redirect to another host name: not sent there").c_str(), describe(status));

		status = fetch(a + "/go?" + b + "/go?" + a + "/open", ownFields);
		count(portB, NULL, total, with);
		check(status == 200 && total == 1 && with == 0,
			name("redirect away and back: not sent to the other origin").c_str(),
			describe(status));

		if (argc > 1) {
			status = fetch(std::string(argv[1]) + b + "/open", ownFields);
			count(portB, NULL, total, with);
			check(status == 200 && total == 1 && with == 0,
				name("redirect from https to http: not sent there").c_str(), describe(status));
		}
	}

	printf("%s: %d failure(s)\n", sFailures == 0 ? "PASS" : "FAIL", sFailures);
	return sFailures == 0 ? 0 : 1;
}
