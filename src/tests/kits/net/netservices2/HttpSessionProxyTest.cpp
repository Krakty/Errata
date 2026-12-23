/*
 * Copyright 2026, RenkuOS contributors.
 * SPDX-License-Identifier: MIT
 */

/*!	BHttpSession::SetProxy() against an in-process fake proxy. These check
	what goes on the wire and how replies are parsed; they are not a test of
	compatibility with real proxies (tinyproxy, squid).

	The fake proxy listens on 127.0.0.1. In "tunnel" mode it really connects
	to the CONNECT target, so the TLS checks run against real servers:
	<server-ip> (default 192.168.122.1) must run the openssl s_server
	instances of SecureSocketTest (8441 good, 8442 wrong host) and a server
	for https://good.renku.test:9443/small/1.json (caddy in the tests), and
	SSL_CERT_FILE must trust the test CA.

	HttpSessionProxyTest [<server-ip>]
*/


#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include <string>

#include <DataIO.h>
#include <ErrorsExt.h>
#include <ExclusiveBorrow.h>
#include <HttpRequest.h>
#include <HttpResult.h>
#include <HttpSession.h>
#include <NetServicesDefs.h>
#include <NetworkAddress.h>
#include <OS.h>
#include <ProxySecureSocket.h>
#include <Url.h>

#include "HttpBuffer.h"
#include "HttpPrivate.h"
#include "HttpSerializer.h"
#include "ProxyTunnelSocket.h"

using namespace BPrivate::Network;


static int sFailures = 0;
static const char* sServer = "192.168.122.1";


static void
check(bool ok, const char* what, const std::string& detail = "")
{
	printf("%s %s%s%s\n", ok ? "ok  " : "FAIL", what, detail.empty() ? "" : ": ",
		detail.c_str());
	if (!ok)
		sFailures++;
}


static std::string
printable(const std::string& bytes)
{
	std::string result;
	for (char c: bytes) {
		if (c == '\r')
			result += "\\r";
		else if (c == '\n')
			result += "\\n";
		else
			result += c;
	}
	return result;
}


// #pragma mark - fake proxy


/*!	read() and write() that go on after an interruption. */
static ssize_t
read_retry(int fd, void* buffer, size_t size)
{
	ssize_t result;
	do {
		result = read(fd, buffer, size);
	} while (result < 0 && errno == EINTR);
	return result;
}


static bool
write_all(int fd, const void* data, size_t size)
{
	const char* bytes = static_cast<const char*>(data);
	while (size > 0) {
		ssize_t written = write(fd, bytes, size);
		if (written < 0 && errno == EINTR)
			continue;
		if (written <= 0)
			return false;
		bytes += written;
		size -= written;
	}
	return true;
}


class FakeProxy {
public:
	enum Mode { Reply, Tunnel, Drip };

	FakeProxy(Mode mode, const std::string& reply = "")
		:
		fMode(mode),
		fReply(reply)
	{
		fListener = socket(AF_INET, SOCK_STREAM, 0);
		sockaddr_in address = {};
		address.sin_len = sizeof(address);
		address.sin_family = AF_INET;
		address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
		bind(fListener, (sockaddr*)&address, sizeof(address));
		socklen_t length = sizeof(address);
		getsockname(fListener, (sockaddr*)&address, &length);
		fPort = ntohs(address.sin_port);
		listen(fListener, 4);
		fThread = spawn_thread(_Run, "fake proxy", B_NORMAL_PRIORITY, this);
		resume_thread(fThread);
	}

	~FakeProxy()
	{
		close(fListener);
		status_t result;
		wait_for_thread(fThread, &result);
	}

	uint16 Port() const { return fPort; }
	std::string Received() const { return fReceived; }
		// the request header the proxy got (first connection)

private:
	static status_t _Run(void* data)
	{
		static_cast<FakeProxy*>(data)->_Serve();
		return B_OK;
	}

	void _Serve()
	{
		int client;
		do {
			client = accept(fListener, NULL, NULL);
		} while (client < 0 && errno == EINTR);
		if (client < 0)
			return;

		std::string header;
		char c;
		while (header.size() < 65536 && read_retry(client, &c, 1) == 1) {
			header += c;
			if (header.size() >= 4 && header.compare(header.size() - 4, 4, "\r\n\r\n") == 0)
				break;
		}
		fReceived = header;

		if (fMode == Reply) {
			write_all(client, fReply.data(), fReply.size());
			close(client);
			return;
		}

		if (fMode == Drip) {
			// The reply, one byte every 250 ms, for as long as the client takes them
			for (size_t i = 0; i < fReply.size(); i++) {
				snooze(250000);
				if (send(client, fReply.data() + i, 1, MSG_NOSIGNAL) != 1)
					break;
			}
			close(client);
			return;
		}

		// Tunnel: "CONNECT host:port HTTP/1.0"
		std::string target = header.substr(8, header.find(' ', 8) - 8);
		size_t colon = target.rfind(':');
		std::string host = target.substr(0, colon);
		int port = atoi(target.c_str() + colon + 1);
		BNetworkAddress address(host.c_str(), port);
		int server = socket(AF_INET, SOCK_STREAM, 0);
		if (address.InitCheck() != B_OK
			|| connect(server, &address.SockAddr(), address.Length()) != 0) {
			const char* failed = "HTTP/1.1 502 Bad Gateway\r\n\r\n";
			write_all(client, failed, strlen(failed));
			close(client);
			close(server);
			return;
		}
		const char* established = "HTTP/1.1 200 Connection established\r\n\r\n";
		write_all(client, established, strlen(established));

		pollfd fds[2] = {{client, POLLIN, 0}, {server, POLLIN, 0}};
		char buffer[16384];
		while (true) {
			int ready = poll(fds, 2, 10000);
			if (ready < 0 && errno == EINTR)
				continue;
			if (ready <= 0)
				break;
			bool done = false;
			for (int i = 0; i < 2; i++) {
				if ((fds[i].revents & (POLLIN | POLLHUP | POLLERR)) == 0)
					continue;
				ssize_t bytes = read_retry(fds[i].fd, buffer, sizeof(buffer));
				if (bytes <= 0 || !write_all(fds[1 - i].fd, buffer, bytes))
					done = true;
			}
			if (done)
				break;
		}
		close(client);
		close(server);
	}

	Mode		fMode;
	std::string	fReply;
	int			fListener;
	uint16		fPort;
	thread_id	fThread;
	std::string	fReceived;
};


// #pragma mark - helpers


struct Outcome {
	int status = 0;
	std::string body;
	std::string error;
	BNetworkRequestError::ErrorType errorType = BNetworkRequestError::NetworkError;
	status_t errorCode = B_OK;
};


static Outcome
fetch(BHttpSession& session, const char* url, bigtime_t timeout = 10000000)
{
	Outcome outcome;
	auto body = make_exclusive_borrow<BMallocIO>();
	BHttpRequest request(BUrl(url, true));
	request.SetTimeout(timeout);
	auto result = session.Execute(std::move(request), BBorrow<BDataIO>(body));
	try {
		outcome.status = result.Status().code;
		result.Body();
		outcome.body.assign((const char*)body->Buffer(), body->BufferLength());
	} catch (const BNetworkRequestError& error) {
		outcome.error = error.DebugMessage().String();
		outcome.errorType = error.Type();
		outcome.errorCode = error.ErrorCode();
	} catch (const BError& error) {
		outcome.error = error.DebugMessage().String();
	}
	return outcome;
}


static const char* kOkReply = "HTTP/1.1 200 OK\r\nContent-Length: 5\r\n\r\nhello";


/*!	The request header sent through a fake proxy that answers kOkReply. */
static std::string
http_through_proxy(const char* url, bool credentials, Outcome* outcome = NULL)
{
	FakeProxy proxy(FakeProxy::Reply, kOkReply);
	BHttpSession session;
	if (credentials)
		session.SetProxy("127.0.0.1", proxy.Port(), "user", "pass");
	else
		session.SetProxy("127.0.0.1", proxy.Port());
	Outcome result = fetch(session, url);
	if (outcome != NULL)
		*outcome = result;
	return proxy.Received();
}


/*!	Whether \a with is \a without with exactly the line \a line inserted. */
static bool
is_with_one_line_added(const std::string& without, const std::string& with,
	const std::string& line)
{
	size_t position = with.find(line);
	if (position == std::string::npos)
		return false;
	std::string removed = with;
	removed.erase(position, line.size());
	return removed == without;
}


// #pragma mark - tests


static void
test_http()
{
	Outcome outcome;
	std::string plain = http_through_proxy("http://example.invalid:8080/path?q=1", false,
		&outcome);
	std::string firstLine = plain.substr(0, plain.find("\r\n"));
	check(firstLine == "GET http://example.invalid:8080/path?q=1 HTTP/1.1",
		"http: absolute form with port, as the old BHttpRequest", firstLine);
	check(plain.find("\r\nHost: example.invalid:8080\r\n") != std::string::npos,
		"http: Host is the origin");
	check(plain.find("Proxy-Authorization") == std::string::npos,
		"http: no Proxy-Authorization without credentials");
	check(outcome.status == 200 && outcome.body == "hello",
		"http: the proxy's response is the result", std::to_string(outcome.status) + " "
			+ outcome.body + outcome.error);

	std::string noPort = http_through_proxy("http://example.invalid/path", false);
	firstLine = noPort.substr(0, noPort.find("\r\n"));
	check(firstLine == "GET http://example.invalid/path HTTP/1.1",
		"http: absolute form without port", firstLine);

	// With credentials the bytes are the same, plus one field
	std::string again = http_through_proxy("http://example.invalid:8080/path?q=1", false);
	check(again == plain, "http: the same request gives the same bytes");
	std::string withAuth = http_through_proxy("http://example.invalid:8080/path?q=1", true);
	check(is_with_one_line_added(plain, withAuth,
			"Proxy-Authorization: Basic dXNlcjpwYXNz\r\n"),
		"http: credentials add exactly one Proxy-Authorization field",
		printable(withAuth));

	// A 407 from the proxy is an ordinary response, as in the old kit
	{
		FakeProxy proxy(FakeProxy::Reply,
			"HTTP/1.1 407 Proxy Authentication Required\r\nContent-Length: 0\r\n\r\n");
		BHttpSession session;
		session.SetProxy("127.0.0.1", proxy.Port());
		Outcome result = fetch(session, "http://example.invalid/");
		check(result.status == 407, "http: 407 is returned as the status",
			std::to_string(result.status) + result.error);
	}

	// A new session has no proxy: the only source of proxy settings is SetProxy(), as
	// BUrlContext::SetProxy() was for the old kit
	{
		FakeProxy proxy(FakeProxy::Reply, kOkReply);
		BHttpSession session;
		Outcome result = fetch(session, "http://127.0.0.1:1/");
		check(proxy.Received().empty() && !result.error.empty(),
			"default: a new session connects directly");
	}

	// Without a proxy, nothing changes
	{
		FakeProxy proxy(FakeProxy::Reply, kOkReply);
		BHttpSession session;
		session.SetProxy("127.0.0.1", proxy.Port());
		session.ClearProxy();
		Outcome result = fetch(session, "http://127.0.0.1:1/");
		check(proxy.Received().empty() && !result.error.empty(),
			"ClearProxy(): requests go directly again");
	}
}


static void
test_connect()
{
	// The CONNECT request is byte for byte what BProxySecureSocket sends
	std::string oldBytes;
	{
		FakeProxy proxy(FakeProxy::Reply, "HTTP/1.1 403 Forbidden\r\n\r\n");
		BProxySecureSocket socket(BNetworkAddress("127.0.0.1", proxy.Port()));
		socket.Connect(BNetworkAddress("good.renku.test", 8441), 5000000);
		oldBytes = proxy.Received();
	}
	std::string newBytes;
	Outcome outcome;
	{
		FakeProxy proxy(FakeProxy::Reply, "HTTP/1.1 403 Forbidden\r\n\r\n");
		BHttpSession session;
		session.SetProxy("127.0.0.1", proxy.Port());
		outcome = fetch(session, "https://good.renku.test:8441/");
		newBytes = proxy.Received();
	}
	check(!oldBytes.empty() && newBytes == oldBytes,
		"https: CONNECT bytes equal BProxySecureSocket's", printable(newBytes));
	check(!outcome.error.empty() && outcome.errorType == BNetworkRequestError::NetworkError,
		"https: a refused CONNECT (403) fails the request", outcome.error);

	std::string withAuth;
	{
		FakeProxy proxy(FakeProxy::Reply, "HTTP/1.1 403 Forbidden\r\n\r\n");
		BHttpSession session;
		session.SetProxy("127.0.0.1", proxy.Port(), "user", "pass");
		fetch(session, "https://good.renku.test:8441/");
		withAuth = proxy.Received();
	}
	check(is_with_one_line_added(newBytes, withAuth,
			"Proxy-Authorization: Basic dXNlcjpwYXNz\r\n"),
		"https: credentials add exactly one field to CONNECT", printable(withAuth));

	check(ProxyTunnelSocket::ConnectRequest("::1", 443, "") == "CONNECT [::1]:443 HTTP/1.0\r\n\r\n",
		"https: an IPv6 origin is bracketed");

	// The origin's name goes to the proxy unresolved: ".invalid" never resolves (RFC 6761),
	// so a local lookup would fail the request before the proxy is contacted.
	{
		FakeProxy proxy(FakeProxy::Reply, "HTTP/1.1 200 Connection established\r\n\r\n");
		BHttpSession session;
		session.SetProxy("127.0.0.1", proxy.Port());
		Outcome result = fetch(session, "https://origin.invalid/");
		std::string received = proxy.Received();
		check(received == "CONNECT origin.invalid:443 HTTP/1.0\r\n\r\n"
				&& result.errorType != BNetworkRequestError::HostnameError,
			"https: no local lookup of the origin; the proxy gets its name",
			printable(received) + " / " + result.error);
	}
}


/*!	A proxy that answers CONNECT slowly must not hold the request (and the
	session's control thread, which connects all requests) for longer than the
	request's timeout. The reply is read a byte at a time, and the timeout
	used to start again for each byte.
*/
static void
test_slow_proxy()
{
	// 121 bytes at 4 per second: 30 seconds to deliver
	std::string reply = "HTTP/1.1 200 Connection established\r\nX-Padding: ";
	reply.append(121 - 4 - reply.size(), 'x');
	reply += "\r\n\r\n";

	// With two timeouts, to see that the time follows the timeout. The bounds are wide for
	// a busy machine; without the deadline, the request takes the 30 seconds.
	BHttpSession session;
	bigtime_t times[2];
	const bigtime_t kTimeouts[2] = {2000000, 6000000};
	for (int i = 0; i < 2; i++) {
		FakeProxy proxy(FakeProxy::Drip, reply);
		session.SetProxy("127.0.0.1", proxy.Port());
		bigtime_t start = system_time();
		Outcome outcome = fetch(session, "https://origin.invalid/", kTimeouts[i]);
		times[i] = system_time() - start;

		char what[128];
		snprintf(what, sizeof(what), "https: a proxy that drips its CONNECT reply is given up "
			"at the timeout (%d s)", (int)(kTimeouts[i] / 1000000));
		char detail[64];
		snprintf(detail, sizeof(detail), " after %.2f s", times[i] / 1e6);
		check(outcome.errorType == BNetworkRequestError::NetworkError
				&& outcome.errorCode == B_TIMED_OUT
				&& times[i] >= kTimeouts[i] - 100000 && times[i] < kTimeouts[i] + 3500000,
			what, outcome.error + detail);
	}
	check(times[1] - times[0] > 2000000, "https: the time follows the timeout");

	// The session is not held up: the next request is served
	FakeProxy second(FakeProxy::Reply, kOkReply);
	session.SetProxy("127.0.0.1", second.Port());
	Outcome outcome = fetch(session, "http://origin.invalid/after");
	check(outcome.status == 200, "http: the session works after the slow proxy", outcome.error);
}


/*!	What the session's serializer writes for \a url with a proxy set. */
static std::string
serialized_header(const char* url, const char* authorization)
{
	HttpProxySettings proxy;
	proxy.host = "127.0.0.1";
	proxy.port = 3128;
	proxy.authorization = authorization;
	BHttpRequest request(BUrl(url, true));
	HttpBuffer buffer;
	HttpSerializer serializer;
	serializer.SetTo(buffer, request, &proxy);
	return std::string(buffer.Data());
}


static void
test_tunnel_request()
{
	// Inside the tunnel the origin gets the origin form (RFC 9112, section 3.2.1) and no
	// Proxy-Authorization, which is meant for the proxy only. The old kit sent the absolute
	// form here; kProxyAbsoluteFormInTunnel brings that back.
	std::string header = serialized_header("https://good.renku.test:9443/a/b?c=d", "Basic eA==");
	std::string firstLine = header.substr(0, header.find("\r\n"));
	check(firstLine == "GET /a/b?c=d HTTP/1.1", "tunnel: origin form inside the tunnel",
		firstLine);
	check(header.find("Proxy-Authorization") == std::string::npos,
		"tunnel: no Proxy-Authorization to the origin");
	check(header.find("\r\nHost: good.renku.test:9443\r\n") != std::string::npos,
		"tunnel: Host is the origin");

	header = serialized_header("http://example.invalid/x", "Basic eA==");
	firstLine = header.substr(0, header.find("\r\n"));
	check(firstLine == "GET http://example.invalid/x HTTP/1.1"
			&& header.find("\r\nProxy-Authorization: Basic eA==\r\n") != std::string::npos,
		"serializer: http keeps the absolute form and the proxy's credentials", firstLine);
}


static void
test_reply_parser()
{
	struct {
		const char* reply;
		status_t expected;
	} cases[] = {
		{"HTTP/1.1 200 Connection established\r\n\r\n", B_OK},
		{"HTTP/1.0 200\r\n\r\n", B_OK},
		{"HTTP/1.1 204 No Content\r\n\r\n", B_OK},
		{"HTTP/1.1 407 Proxy Authentication Required\r\n\r\n", B_BAD_VALUE},
		{"HTTP/1.1 502 Bad Gateway\r\n\r\n", B_BAD_VALUE},
		{"HTTP/1.1 20 short\r\n\r\n", B_BAD_DATA},
		{"HTTP/1.1 2000 long\r\n\r\n", B_BAD_DATA},
		{"HTTP/x.1 200 OK\r\n\r\n", B_BAD_DATA},
		{"ICY 200 OK\r\n\r\n", B_BAD_DATA},
		{"HTTP/1.1 200 OK", B_BAD_DATA},
	};
	for (auto& test: cases) {
		status_t result = ProxyTunnelSocket::ParseConnectReply(test.reply, strlen(test.reply));
		check(result == test.expected, "CONNECT reply parser",
			printable(test.reply) + " -> " + strerror(result));
	}

	// A reply header that never ends is cut off
	{
		std::string endless = "HTTP/1.1 200 OK\r\nX: " + std::string(8000, 'a');
		FakeProxy proxy(FakeProxy::Reply, endless);
		BHttpSession session;
		session.SetProxy("127.0.0.1", proxy.Port());
		Outcome result = fetch(session, "https://good.renku.test:8441/");
		check(!result.error.empty(), "an endless CONNECT reply fails the request", result.error);
	}
}


static void
test_tunnel()
{
	// A real tunnel to a real server: the certificate is checked against the origin
	{
		FakeProxy proxy(FakeProxy::Tunnel);
		BHttpSession session;
		session.SetProxy("127.0.0.1", proxy.Port());
		Outcome result = fetch(session, "https://good.renku.test:9443/small/1.json");
		check(result.status == 200 && result.body.size() == 2871,
			"tunnel: https through the tunnel works",
			std::to_string(result.status) + " " + std::to_string(result.body.size()) + " "
				+ result.error);
	}
	{
		FakeProxy proxy(FakeProxy::Tunnel);
		BHttpSession session;
		session.SetProxy("127.0.0.1", proxy.Port());
		Outcome result = fetch(session, "https://good.renku.test:8442/");
		check(result.status == 0 && !result.error.empty(),
			"tunnel: an origin certificate for another name is refused", result.error);
	}
}


int
main(int argc, char** argv)
{
	if (argc > 1)
		sServer = argv[1];

	test_http();
	test_connect();
	test_slow_proxy();
	test_reply_parser();
	test_tunnel_request();
	test_tunnel();

	printf("%s: %d failure(s)\n", sFailures == 0 ? "PASS" : "FAIL", sFailures);
	return sFailures == 0 ? 0 : 1;
}
