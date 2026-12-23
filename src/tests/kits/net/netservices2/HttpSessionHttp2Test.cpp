/*
 * Copyright 2026, RenkuOS contributors.
 * SPDX-License-Identifier: MIT
 */

/*!	BHttpSession over HTTP/2, against the h2edge servers on another machine
	(see h2edge/main.go): what happens to the other streams of a connection,
	and to the session, when one request stalls, is reset, redirected to
	something that cannot be fetched, cancelled, or the connection goes away.

	HttpSessionHttp2Test [-e <url>] [-s <url>] [-n <url>] [-x <host:port>]
		[-t <url>] [<test>...]

	-e  h2edge (HTTP/2 only), for example https://good.renku.test:9450
	-s  h2edge -std (HTTP/2 and HTTP/1.1)
	-n  h2edge -std -noh2 (HTTP/1.1 only)
	-x  h2edge -proxy
	-t  h2edge -stallTLS, as an https URL

	Without <test> arguments all tests run whose servers were given. The
	servers' names must resolve and SSL_CERT_FILE must trust their
	certificate. /refuse and /goaway answer differently the first time, so
	start the servers anew for every run.
*/


#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <unistd.h>

#include <memory>
#include <set>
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


static int sFailures = 0;
static std::string sEdge;
static std::string sStd;
static std::string sNoH2;
static std::string sProxyHost;
static uint16 sProxyPort = 0;
static std::string sStall;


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
seconds(bigtime_t time)
{
	char buffer[32];
	snprintf(buffer, sizeof(buffer), "%.2f s", time / 1e6);
	return buffer;
}


struct Pending {
	BHttpResult result;
	BExclusiveBorrow<BMallocIO> body;
	bigtime_t start;
};


struct Outcome {
	int status = 0;
		// 0: the request had failed when its status was asked for (BHttpResult::Status()
		// throws from then on, also if a status had arrived before)
	std::string body;
	std::string longField;
		// value of the response field "x-long"
	std::string error;
		// empty if the whole response arrived
	BNetworkRequestError::ErrorType errorType = BNetworkRequestError::NetworkError;
	status_t errorCode = B_OK;
	bool canceled = false;
	bigtime_t elapsed = 0;

	bool Ok() const { return status == 200 && error.empty(); }
	bool TimedOut() const
	{
		return !error.empty() && errorType == BNetworkRequestError::NetworkError
			&& errorCode == B_TIMED_OUT;
	}
	std::string Text() const
	{
		std::string text = "status " + std::to_string(status);
		if (!error.empty())
			text += ", " + error;
		else
			text += ", " + std::to_string(body.size()) + " bytes";
		return text + ", " + seconds(elapsed);
	}
};


static Pending
start(BHttpSession& session, const std::string& url, bigtime_t timeout = 10000000)
{
	auto body = make_exclusive_borrow<BMallocIO>();
	BHttpRequest request(BUrl(url.c_str(), true));
	request.SetTimeout(timeout);
	bigtime_t startTime = system_time();
	BHttpResult result = session.Execute(std::move(request), BBorrow<BDataIO>(body));
	return Pending{std::move(result), std::move(body), startTime};
}


static void
set_error(Outcome& outcome, const BError& error)
{
	outcome.error = error.DebugMessage().String();
	if (auto requestError = dynamic_cast<const BNetworkRequestError*>(&error)) {
		outcome.errorType = requestError->Type();
		outcome.errorCode = requestError->ErrorCode();
		outcome.canceled = requestError->Type() == BNetworkRequestError::Canceled;
	}
}


static Outcome
finish(Pending& pending)
{
	Outcome outcome;
	try {
		outcome.status = pending.result.Status().code;
		const BHttpFields& fields = pending.result.Fields();
		auto field = fields.FindField("x-long"sv);
		if (field != fields.end())
			outcome.longField = std::string((*field).Value());
	} catch (const BError& error) {
		set_error(outcome, error);
	}
	if (outcome.error.empty()) {
		try {
			pending.result.Body();
			outcome.body.assign((const char*)pending.body->Buffer(),
				pending.body->BufferLength());
		} catch (const BError& error) {
			set_error(outcome, error);
		}
	}
	outcome.elapsed = system_time() - pending.start;
	return outcome;
}


static Outcome
fetch(BHttpSession& session, const std::string& url, bigtime_t timeout = 10000000)
{
	Pending pending = start(session, url, timeout);
	return finish(pending);
}


/*!	The number of the server's connection that carried the request, from the
	body of /conn or /proto ("... conn=<n> ..."), -1 if it is not there.
*/
static int
connection_of(const Outcome& outcome)
{
	size_t position = outcome.body.find("conn=");
	if (!outcome.Ok() || position == std::string::npos)
		return -1;
	return atoi(outcome.body.c_str() + position + 5);
}


static bool
wait_for_status(Pending& pending, bigtime_t timeout = 5000000)
{
	bigtime_t end = system_time() + timeout;
	while (!pending.result.HasStatus() && !pending.result.IsCompleted()) {
		if (system_time() > end)
			return false;
		snooze(10000);
	}
	return true;
}


// #pragma mark - tests


static void
test_basic()
{
	BHttpSession session;
	Outcome first = fetch(session, sEdge + "/conn");
	check(first.Ok() && first.body.compare(0, 8, "h2 conn=") == 0,
		"GET over HTTP/2 (the server only speaks HTTP/2)", first.Text() + " " + first.body);
	Outcome second = fetch(session, sEdge + "/conn");
	check(second.Ok() && connection_of(second) == connection_of(first),
		"the next request is a stream on the same connection", second.body);
}


static void
test_concurrent()
{
	BHttpSession session;
	const int kCount = 300;
		// the server allows 100 streams at a time
	std::vector<Pending> pending;
	for (int i = 0; i < kCount; i++)
		pending.push_back(start(session, sEdge + "/conn", 30000000));

	std::set<int> connections;
	std::set<std::string> streams;
	int failures = 0;
	std::string firstError;
	for (auto& one: pending) {
		Outcome outcome = finish(one);
		if (!outcome.Ok()) {
			if (failures++ == 0)
				firstError = outcome.Text();
			continue;
		}
		connections.insert(connection_of(outcome));
		streams.insert(outcome.body);
	}
	check(failures == 0, "300 concurrent requests: all answered",
		std::to_string(failures) + " failed " + firstError);
	check(connections.size() == 1 && streams.size() == (size_t)(kCount - failures),
		"300 concurrent requests: one connection, a stream each",
		std::to_string(connections.size()) + " connection(s), " + std::to_string(streams.size())
			+ " streams");
}


static bool
is_pattern(const std::string& body, size_t size)
{
	if (body.size() != size)
		return false;
	for (size_t i = 0; i < size; i++) {
		if ((uint8)body[i] != i % 251)
			return false;
	}
	return true;
}


static void
test_large()
{
	BHttpSession session;
	const size_t kSize = 20 * 1000 * 1000;
		// more than the connection's window (16 MiB)
	Outcome outcome = fetch(session, sEdge + "/pattern?n=" + std::to_string(kSize), 30000000);
	check(outcome.Ok() && is_pattern(outcome.body, kSize),
		"20 MB response arrives complete and unchanged", outcome.Text());

	// Several at once share the connection's window
	std::vector<Pending> pending;
	for (int i = 0; i < 6; i++)
		pending.push_back(start(session, sEdge + "/pattern?n=5000000", 30000000));
	int good = 0;
	std::string text;
	for (auto& one: pending) {
		Outcome each = finish(one);
		if (each.Ok() && is_pattern(each.body, 5000000))
			good++;
		else
			text = each.Text();
	}
	check(good == 6, "6 concurrent 5 MB responses arrive complete and unchanged", text);
}


static void
test_stall()
{
	BHttpSession session;
	int connection = connection_of(fetch(session, sEdge + "/conn"));

	// The timeout is for the time without progress. Two different ones, to see that each
	// request ends by its own; the bounds are wide for a busy machine. The slow response
	// takes 4.2 s, in steps of 0.3 s, with a timeout of 3 s.
	Pending stalled = start(session, sEdge + "/stall", 2000000);
	Pending stalledBody = start(session, sEdge + "/stallbody", 6000000);
	Pending slow = start(session, sEdge + "/slow?ms=300&n=14", 3000000);
	Pending quick = start(session, sEdge + "/conn", 2000000);

	Outcome outcome = finish(quick);
	check(outcome.Ok() && connection_of(outcome) == connection && outcome.elapsed < 1500000,
		"a request next to stalled ones is answered at once", outcome.Text());
	outcome = finish(stalled);
	bigtime_t shorter = outcome.elapsed;
	check(outcome.TimedOut() && outcome.status == 0 && outcome.elapsed >= 1900000
			&& outcome.elapsed < 5500000,
		"no response at all: the request times out after its 2 s", outcome.Text());
	outcome = finish(slow);
	check(outcome.Ok() && outcome.body.size() == 14 * 1024 && outcome.elapsed > 4000000,
		"a response that keeps making progress for 4.2 s is not timed out (3 s)",
		outcome.Text());
	outcome = finish(stalledBody);
	check(outcome.TimedOut() && outcome.elapsed >= 5900000
			&& outcome.elapsed < 9500000 && outcome.elapsed - shorter > 2000000,
		"body stops: the request times out after its 6 s", outcome.Text());

	outcome = fetch(session, sEdge + "/conn");
	check(outcome.Ok() && connection_of(outcome) == connection,
		"the connection is still used after two of its streams timed out", outcome.Text());
}


static void
test_long_header()
{
	BHttpSession session;
	for (size_t size: {100, 9000, 30000, 60000, 65000}) {
		Outcome outcome = fetch(session, sEdge + "/longheader?n=" + std::to_string(size));
		std::string what = "response field of " + std::to_string(size) + " bytes";
		check(outcome.Ok() && outcome.body == "long" && outcome.longField.size() == size
				&& outcome.longField.find_first_not_of('h') == std::string::npos,
			what.c_str(), outcome.Text() + ", field " + std::to_string(outcome.longField.size()));
	}

	// One that is too long (nghttp2 takes 64 KiB for a name and its value) fails
	Outcome outcome = fetch(session, sEdge + "/longheader?n=70000");
	check(!outcome.error.empty() && !outcome.TimedOut(),
		"response field of 70000 bytes: the request fails", outcome.Text());
	outcome = fetch(session, sEdge + "/conn");
	check(outcome.Ok(), "the session works after it", outcome.Text());
}


static void
test_redirect()
{
	BHttpSession session;
	int connection = connection_of(fetch(session, sEdge + "/conn"));

	Pending unsupported = start(session, sEdge + "/redirect?to=ftp://example.invalid/file");
	Pending followed = start(session, sEdge + "/redirect?to=/conn");
	Pending slow = start(session, sEdge + "/slow?ms=50&n=10");
	Pending plain = start(session, sEdge + "/conn");

	Outcome outcome = finish(unsupported);
	check(!outcome.error.empty() && !outcome.TimedOut() && !outcome.canceled
			&& outcome.elapsed < 3000000,
		"redirect to an ftp: URL fails the request", outcome.Text());
	outcome = finish(followed);
	check(outcome.Ok() && connection_of(outcome) == connection,
		"redirect to a path on the server is followed on the same connection",
		outcome.Text() + " " + outcome.body);
	outcome = finish(slow);
	check(outcome.Ok() && outcome.body.size() == 10 * 1024,
		"a response in progress next to the failed redirect completes", outcome.Text());
	outcome = finish(plain);
	check(outcome.Ok() && connection_of(outcome) == connection,
		"a request next to the failed redirect is answered", outcome.Text());

	outcome = fetch(session, sEdge + "/conn");
	check(outcome.Ok() && connection_of(outcome) == connection,
		"the session and the connection are used after the failed redirect", outcome.Text());
}


static void
test_reset()
{
	BHttpSession session;
	int connection = connection_of(fetch(session, sEdge + "/conn"));

	Pending resetMid = start(session, sEdge + "/resetmid");
	Pending reset = start(session, sEdge + "/reset");
	Pending slow = start(session, sEdge + "/slow?ms=50&n=10");
	Pending refused = start(session, sEdge + "/refuse");

	Outcome outcome = finish(resetMid);
	check(outcome.error.find("Stream reset by the server") != std::string::npos,
		"RST_STREAM in the body fails the request", outcome.Text());
	outcome = finish(reset);
	check(outcome.error.find("Stream reset by the server") != std::string::npos,
		"RST_STREAM after the header fails the request", outcome.Text());
	outcome = finish(slow);
	check(outcome.Ok() && outcome.body.size() == 10 * 1024,
		"a response in progress on the same connection completes", outcome.Text());
	outcome = finish(refused);
	check(outcome.Ok() && outcome.body == "ok",
		"RST_STREAM REFUSED_STREAM: the request is sent again", outcome.Text());

	outcome = fetch(session, sEdge + "/conn");
	check(outcome.Ok() && connection_of(outcome) == connection,
		"the connection is still used after the resets", outcome.Text());
}


static void
test_goaway()
{
	BHttpSession session;
	int connection = connection_of(fetch(session, sEdge + "/conn"));

	// Graceful: the server finishes the streams it has and takes no new ones
	Pending slow = start(session, sEdge + "/slow?ms=50&n=20");
	Pending graceful = start(session, sEdge + "/goawaymid");
	wait_for_status(graceful);
	snooze(100000);
		// the GOAWAY has arrived, the rest of the body has not
	Outcome after = fetch(session, sEdge + "/conn");
	check(after.Ok() && connection_of(after) != connection,
		"GOAWAY: a new request goes to a new connection", after.Text() + " " + after.body);
	Outcome outcome = finish(graceful);
	check(outcome.Ok() && outcome.body == std::string(1000, 'g'),
		"GOAWAY with the stream in progress: the response completes", outcome.Text());
	outcome = finish(slow);
	check(outcome.Ok() && outcome.body.size() == 20 * 1024,
		"GOAWAY: another stream in progress completes too", outcome.Text());
	connection = connection_of(after);

	// The server gives up the connection in the middle of a response
	slow = start(session, sEdge + "/slow?ms=50&n=40");
	wait_for_status(slow);
	Pending lost = start(session, sEdge + "/goawaylost");
	outcome = finish(lost);
	check(!outcome.error.empty() && !outcome.TimedOut() && !outcome.canceled,
		"GOAWAY and close in the body: the request fails", outcome.Text());
	outcome = finish(slow);
	check(!outcome.error.empty() && !outcome.TimedOut() && !outcome.canceled,
		"the other response in progress on that connection fails", outcome.Text());
	outcome = fetch(session, sEdge + "/conn");
	check(outcome.Ok() && connection_of(outcome) != connection,
		"the next request gets a new connection", outcome.Text());

	// GOAWAY before anything of the response: the request is sent again
	outcome = fetch(session, sEdge + "/goaway");
	check(outcome.Ok() && outcome.body == "ok",
		"GOAWAY that excludes the stream: the request is sent again", outcome.Text());
}


static void
test_cancel()
{
	// In the body
	{
		BHttpSession session;
		int connection = connection_of(fetch(session, sEdge + "/conn"));
		Pending slow = start(session, sEdge + "/slow?ms=100&n=50");
		Pending other = start(session, sEdge + "/slow?ms=100&n=10");
		bool started = wait_for_status(slow);
		snooze(300000);
		bigtime_t cancelTime = system_time();
		session.Cancel(slow.result);
		Outcome outcome = finish(slow);
		check(started && outcome.canceled && system_time() - cancelTime < 2500000,
			"cancel in the body: the request ends as cancelled at once", outcome.Text());
		outcome = finish(other);
		check(outcome.Ok() && outcome.body.size() == 10 * 1024,
			"cancel: another stream on the connection completes", outcome.Text());
		outcome = fetch(session, sEdge + "/conn");
		check(outcome.Ok() && connection_of(outcome) == connection,
			"cancel: the connection is still used", outcome.Text());
	}

	// While the connection is made: the request ends as cancelled, or was quicker
	int canceled = 0;
	int completed = 0;
	int wrong = 0;
	int unusable = 0;
	std::string text;
	for (int i = 0; i < 40; i++) {
		BHttpSession session;
		Pending pending = start(session, sEdge + "/conn");
		snooze(i * 500);
		session.Cancel(pending.result);
		Outcome outcome = finish(pending);
		if (outcome.canceled)
			canceled++;
		else if (outcome.Ok())
			completed++;
		else {
			wrong++;
			text = outcome.Text();
		}
		outcome = fetch(session, sEdge + "/conn");
		if (!outcome.Ok()) {
			unusable++;
			text = outcome.Text();
		}
	}
	char counts[64];
	snprintf(counts, sizeof(counts), "%d cancelled, %d completed, %d other ", canceled,
		completed, wrong);
	check(wrong == 0 && canceled > 0, "cancel while connecting, 40 sessions", counts + text);
	check(unusable == 0, "cancel while connecting: each session works afterwards", text);

	if (!sStall.empty()) {
		// The handshake hangs. A cancelled request does not interrupt it; it ends when the
		// request's timeout does, and then the session goes on.
		BHttpSession session;
		Pending pending = start(session, sStall + "/", 2000000);
		snooze(300000);
		session.Cancel(pending.result);
		Outcome outcome = finish(pending);
		check((outcome.canceled || outcome.TimedOut()) && outcome.elapsed < 5500000,
			"cancel during a stalled handshake: ends by the timeout (2 s)", outcome.Text());
		outcome = fetch(session, sEdge + "/conn");
		check(outcome.Ok(), "the session works afterwards", outcome.Text());
	}
}


static void
test_delete_session()
{
	std::vector<Pending> pending;
	bigtime_t deleteTime;
	{
		BHttpSession session;
		fetch(session, sEdge + "/conn");
		for (int i = 0; i < 20; i++)
			pending.push_back(start(session, sEdge + "/slow?ms=100&n=100", 30000000));
		pending.push_back(start(session, sEdge + "/stall", 30000000));
		pending.push_back(start(session, sEdge + "/pattern?n=20000000", 30000000));
		if (!sNoH2.empty()) {
			for (int i = 0; i < 4; i++)
				pending.push_back(start(session, sNoH2 + "/slow?ms=100&n=100", 30000000));
				// HTTP/1.1: two in progress, two waiting for a connection
		}
		wait_for_status(pending[0]);
		snooze(300000);
		deleteTime = system_time();
	}
	bigtime_t deleted = system_time() - deleteTime;
	check(deleted < 4000000, "deleting a session with requests in progress returns",
		seconds(deleted));

	int canceled = 0;
	std::string text;
	for (auto& one: pending) {
		Outcome outcome = finish(one);
		if (outcome.canceled)
			canceled++;
		else
			text = outcome.Text();
	}
	check(canceled == (int)pending.size() && system_time() - deleteTime < 5000000,
		"all of its requests end as cancelled",
		std::to_string(canceled) + " of " + std::to_string(pending.size()) + " " + text);
}


/*!	The descriptor of the socket connected to \a port of some other host. */
static int
socket_to_port(uint16 port)
{
	for (int fd = 3; fd < 256; fd++) {
		sockaddr_storage address;
		socklen_t length = sizeof(address);
		if (getpeername(fd, (sockaddr*)&address, &length) != 0)
			continue;
		if (address.ss_family == AF_INET && ntohs(((sockaddr_in&)address).sin_port) == port)
			return fd;
		if (address.ss_family == AF_INET6 && ntohs(((sockaddr_in6&)address).sin6_port) == port)
			return fd;
	}
	return -1;
}


/*!	Something else in the team closes the session's socket, and the number
	is used for another file at once. The session must leave that file alone:
	not read from it, not close it. Its requests fail or go to a new
	connection.
*/
static void
test_socket_closed()
{
	BUrl url(sEdge.c_str(), true);
	BHttpSession session;
	fetch(session, sEdge + "/conn");
	Pending slow = start(session, sEdge + "/slow?ms=100&n=30");
	wait_for_status(slow);
	Pending waiting = start(session, sEdge + "/late?ms=1500");
		// nothing of its response has arrived when the socket goes
	snooze(200000);

	int fd = socket_to_port(url.Port());
	int ends[2] = {-1, -1};
	char data[100];
	memset(data, 'p', sizeof(data));
	if (fd < 0 || pipe(ends) != 0 || write(ends[1], data, sizeof(data)) != sizeof(data)) {
		check(false, "socket closed by someone else: cannot set up", std::to_string(fd));
		return;
	}
	dup2(ends[0], fd);
		// closes the socket, and the number now is the pipe

	Outcome outcome = finish(slow);
	check(outcome.errorType == BNetworkRequestError::SystemError && outcome.elapsed < 3000000,
		"socket closed by someone else: the response in progress fails", outcome.Text());
	outcome = finish(waiting);
	check(outcome.Ok() && outcome.body == "late",
		"a request without any response yet is sent again on a new connection", outcome.Text());
	outcome = fetch(session, sEdge + "/conn");
	check(outcome.Ok(), "the session works afterwards", outcome.Text());

	int available = -1;
	bool open = fcntl(fd, F_GETFD) != -1;
	ioctl(fd, FIONREAD, &available);
	check(open && available == (int)sizeof(data),
		"the file that got the descriptor number was neither closed nor read from",
		std::string(open ? "open" : "closed") + ", " + std::to_string(available)
			+ " of 100 bytes left");
	close(fd);
	close(ends[0]);
	close(ends[1]);
}


/*!	The session's data thread ends because of an internal error (here: its
	semaphore is deleted behind its back). The requests on HTTP/2 connections
	must end with that error like the others, and so must later ones.
*/
static void
test_session_failure()
{
	BHttpSession session;
	fetch(session, sEdge + "/conn");
	std::vector<Pending> pending;
	for (int i = 0; i < 5; i++)
		pending.push_back(start(session, sEdge + "/slow?ms=100&n=100", 30000000));
	pending.push_back(start(session, sEdge + "/stall", 30000000));
	if (!sNoH2.empty())
		pending.push_back(start(session, sNoH2 + "/slow?ms=100&n=100", 30000000));
	wait_for_status(pending[0]);
	if (!sNoH2.empty())
		wait_for_status(pending.back());

	sem_id semaphore = -1;
	int32 cookie = 0;
	sem_info info;
	while (get_next_sem_info(0, &cookie, &info) == B_OK) {
		if (strcmp(info.name, "http:data") == 0)
			semaphore = info.sem;
	}
	if (semaphore < 0) {
		check(false, "session failure: the data thread's semaphore was not found");
		return;
	}
	bigtime_t failTime = system_time();
	delete_sem(semaphore);

	int failed = 0;
	std::string text;
	for (auto& one: pending) {
		Outcome outcome = finish(one);
		if (!outcome.error.empty() && outcome.errorType == BNetworkRequestError::SystemError)
			failed++;
		else
			text = outcome.Text();
	}
	check(failed == (int)pending.size() && system_time() - failTime < 4000000,
		"session failure: every request in progress ends with the error, at once",
		std::to_string(failed) + " of " + std::to_string(pending.size()) + " " + text + " "
			+ seconds(system_time() - failTime));

	Outcome outcome = fetch(session, sEdge + "/conn");
	check(!outcome.error.empty() && outcome.errorType == BNetworkRequestError::SystemError
			&& outcome.elapsed < 3000000,
		"session failure: a later request ends with the error", outcome.Text());
}


static void
test_fallback()
{
	BHttpSession session;
	Outcome outcome = fetch(session, sNoH2 + "/proto");
	check(outcome.Ok() && outcome.body.compare(0, 9, "HTTP/1.1 ") == 0,
		"a server without HTTP/2 is used with HTTP/1.1", outcome.Text() + " " + outcome.body);

	std::vector<Pending> pending;
	for (int i = 0; i < 20; i++)
		pending.push_back(start(session, sNoH2 + "/proto"));
	int good = 0;
	std::string text;
	for (auto& one: pending) {
		outcome = finish(one);
		if (outcome.Ok() && outcome.body.compare(0, 9, "HTTP/1.1 ") == 0)
			good++;
		else
			text = outcome.Text();
	}
	check(good == 20, "20 concurrent requests to it", text);

	// The session speaks both at the same time
	if (!sEdge.empty()) {
		Pending two = start(session, sEdge + "/conn");
		Pending one = start(session, sNoH2 + "/proto");
		Outcome first = finish(one);
		Outcome second = finish(two);
		check(first.Ok() && second.Ok() && second.body.compare(0, 3, "h2 ") == 0,
			"HTTP/1.1 and HTTP/2 servers in one session", first.Text() + " / " + second.Text());
	}
}


static void
test_proxy()
{
	BHttpSession session;
	Outcome direct = fetch(session, sStd + "/proto");
	check(direct.Ok() && direct.body.compare(0, 9, "HTTP/2.0 ") == 0,
		"direct: HTTP/2", direct.Text() + " " + direct.body);

	session.SetProxy(sProxyHost.c_str(), sProxyPort);
	Outcome tunneled = fetch(session, sStd + "/proto");
	check(tunneled.Ok() && tunneled.body.compare(0, 9, "HTTP/1.1 ") == 0
			&& connection_of(tunneled) != connection_of(direct),
		"SetProxy(): the same server through the tunnel, HTTP/1.1 on another connection",
		tunneled.Text() + " " + tunneled.body);

	// Both at once: requests made before the proxy was set stay direct
	session.ClearProxy();
	Pending slowDirect = start(session, sStd + "/slow?ms=50&n=20");
	session.SetProxy(sProxyHost.c_str(), sProxyPort);
	Pending slowTunneled = start(session, sStd + "/slow?ms=50&n=20");
	Outcome outcome = finish(slowDirect);
	Outcome second = finish(slowTunneled);
	check(outcome.Ok() && second.Ok() && outcome.body.size() == 20 * 1024
			&& second.body == outcome.body,
		"a direct and a tunneled response at the same time",
		outcome.Text() + " / " + second.Text());

	session.ClearProxy();
	Outcome again = fetch(session, sStd + "/proto");
	check(again.Ok() && again.body.compare(0, 9, "HTTP/2.0 ") == 0
			&& connection_of(again) == connection_of(direct),
		"ClearProxy(): HTTP/2 again, on the connection from before",
		again.Text() + " " + again.body);
}


int
main(int argc, char** argv)
{
	int option;
	while ((option = getopt(argc, argv, "e:s:n:x:t:")) != -1) {
		switch (option) {
			case 'e':
				sEdge = optarg;
				break;
			case 's':
				sStd = optarg;
				break;
			case 'n':
				sNoH2 = optarg;
				break;
			case 'x':
			{
				const char* colon = strrchr(optarg, ':');
				if (colon == NULL)
					return 2;
				sProxyHost.assign(optarg, colon - optarg);
				sProxyPort = atoi(colon + 1);
				break;
			}
			case 't':
				sStall = optarg;
				break;
			default:
				fprintf(stderr, "usage: %s [-e url] [-s url] [-n url] [-x host:port] [-t url] "
					"[test...]\n", argv[0]);
				return 2;
		}
	}

	struct Test {
		const char* name;
		void (*function)();
		bool available;
	};
	const Test tests[] = {
		{"basic", test_basic, !sEdge.empty()},
		{"concurrent", test_concurrent, !sEdge.empty()},
		{"large", test_large, !sEdge.empty()},
		{"stall", test_stall, !sEdge.empty()},
		{"longheader", test_long_header, !sEdge.empty()},
		{"redirect", test_redirect, !sEdge.empty()},
		{"reset", test_reset, !sEdge.empty()},
		{"goaway", test_goaway, !sEdge.empty()},
		{"cancel", test_cancel, !sEdge.empty()},
		{"delete", test_delete_session, !sEdge.empty()},
		{"closed", test_socket_closed, !sEdge.empty()},
		{"failure", test_session_failure, !sEdge.empty()},
		{"fallback", test_fallback, !sNoH2.empty()},
		{"proxy", test_proxy, !sStd.empty() && sProxyPort != 0},
	};

	int ran = 0;
	for (const Test& test: tests) {
		bool wanted = optind >= argc;
		for (int i = optind; i < argc; i++)
			wanted |= strcmp(argv[i], test.name) == 0;
		if (!wanted)
			continue;
		if (!test.available) {
			printf("skip %s: its server was not given\n", test.name);
			continue;
		}
		printf("--- %s\n", test.name);
		fflush(stdout);
		test.function();
		ran++;
	}

	printf("%s: %d test(s), %d failure(s)\n", sFailures == 0 ? "PASS" : "FAIL", ran, sFailures);
	return sFailures == 0 && ran > 0 ? 0 : 1;
}
