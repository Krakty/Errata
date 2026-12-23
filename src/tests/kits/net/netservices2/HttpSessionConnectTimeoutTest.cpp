/*
 * Copyright 2026, RenkuOS contributors.
 * SPDX-License-Identifier: MIT
 */

/*!	The timeout of a BHttpRequest must also hold while BHttpSession connects
	directly (no proxy) and during the TLS handshake. Before the fix it was
	set before the socket existed and Connect() then replaced it with "no
	timeout", so a server that accepted the connection and never answered the
	TLS ClientHello kept the request, and the session's control thread with
	all later requests, forever.

	The servers are in this process, on 127.0.0.1, and serve any number of
	connections:
	- "silent": accepts and never sends a byte (https: the handshake stalls
	  before the ServerHello)
	- "partial": accepts, reads the ClientHello, sends the first bytes of a
	  TLS record and stalls

	HttpSessionConnectTimeoutTest [<url>]

	With <url>, a request to it must time out as well. Give one whose TCP
	connection is never established (a listener with a full backlog on
	another machine, for example) to test the timeout of connect() itself.
*/


#include <errno.h>
#include <netinet/in.h>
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
#include <OS.h>
#include <Url.h>

using namespace BPrivate::Network;


// Every case runs with two timeouts, and the time it takes must follow them:
// that shows the configured value ended the request, and not something else
// after some time of its own. The bounds are wide on purpose, for a machine
// that is busy.
static const bigtime_t kTimeouts[] = {2000000, 6000000};
static const bigtime_t kSlack = 3500000;
	// how much longer than its timeout a request may take
static const bigtime_t kPatience = 20000000;
	// when to stop waiting for a request that should have timed out

static int sFailures = 0;


static void
check(bool ok, const char* what, const std::string& detail = "")
{
	printf("%s %s%s%s\n", ok ? "ok  " : "FAIL", what, detail.empty() ? "" : ": ",
		detail.c_str());
	fflush(stdout);
	if (!ok)
		sFailures++;
}


class StallingServer {
public:
	enum Mode { Silent, Partial };

	StallingServer(Mode mode)
		:
		fMode(mode)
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
		fThread = spawn_thread(_Run, "stalling server", B_NORMAL_PRIORITY, this);
		resume_thread(fThread);
	}

	~StallingServer()
	{
		close(fListener);
		status_t result;
		wait_for_thread(fThread, &result);
	}

	uint16 Port() const { return fPort; }

private:
	static status_t _Run(void* data)
	{
		static_cast<StallingServer*>(data)->_Serve();
		return B_OK;
	}

	void _Serve()
	{
		while (true) {
			int client = accept(fListener, NULL, NULL);
			if (client < 0) {
				if (errno == EINTR)
					continue;
				return;
			}
			Connection* connection = new Connection{fMode, client};
			resume_thread(spawn_thread(_Stall, "stalling connection", B_NORMAL_PRIORITY,
				connection));
		}
	}

	struct Connection {
		Mode	mode;
		int		socket;
	};

	static status_t _Stall(void* data)
	{
		Connection* connection = static_cast<Connection*>(data);
		int client = connection->socket;
		if (connection->mode == Partial) {
			// A handshake record (22) of TLS 1.2 that announces 80 bytes and brings 10
			char hello[512];
			recv(client, hello, sizeof(hello), 0);
			static const uint8 kRecord[] = {22, 3, 3, 0, 80, 2, 0, 0, 76, 3, 3, 1, 2, 3, 4};
			send(client, kRecord, sizeof(kRecord), MSG_NOSIGNAL);
		}

		// Keep the connection open until the client gives up
		char buffer[512];
		while (true) {
			ssize_t bytes = recv(client, buffer, sizeof(buffer), 0);
			if (bytes == 0 || (bytes < 0 && errno != EINTR))
				break;
		}
		close(client);
		delete connection;
		return B_OK;
	}

	Mode		fMode;
	int			fListener;
	uint16		fPort;
	thread_id	fThread;
};


/*!	Fetch \a url with \a timeout. It must fail with B_TIMED_OUT, not before
	the timeout and not more than kSlack after it. A request that is still
	not done after kPatience would also block the destruction of the session,
	so the test ends there. Returns the time the request took.
*/
static bigtime_t
expect_timeout(const char* url, const char* what, bigtime_t timeout)
{
	BHttpSession session;
	auto body = make_exclusive_borrow<BMallocIO>();
	BHttpRequest request(BUrl(url, true));
	request.SetTimeout(timeout);
	bigtime_t start = system_time();
	auto result = session.Execute(std::move(request), BBorrow<BDataIO>(body));
	while (!result.IsCompleted() && system_time() - start < kPatience)
		snooze(20000);
	bigtime_t elapsed = system_time() - start;

	char text[128];
	snprintf(text, sizeof(text), "%s, timeout %.0f s", what, timeout / 1e6);
	char time[64];
	snprintf(time, sizeof(time), "after %.2f s", elapsed / 1e6);
	if (!result.IsCompleted()) {
		check(false, text, std::string("still waiting ") + time
			+ "; the session cannot be deleted, giving up");
		printf("FAILED: %d\n", sFailures);
		fflush(stdout);
		_exit(1);
	}

	std::string outcome;
	bool timedOut = false;
	try {
		outcome = "status " + std::to_string(result.Status().code);
	} catch (const BNetworkRequestError& error) {
		outcome = error.DebugMessage().String();
		timedOut = error.Type() == BNetworkRequestError::NetworkError
			&& error.ErrorCode() == B_TIMED_OUT;
	} catch (const BError& error) {
		outcome = error.DebugMessage().String();
	}
	check(timedOut && elapsed >= timeout - 100000 && elapsed < timeout + kSlack, text,
		outcome + " " + time);
	return elapsed;
}


static void
expect_timeouts(const char* url, const char* what)
{
	bigtime_t shorter = expect_timeout(url, what, kTimeouts[0]);
	bigtime_t longer = expect_timeout(url, what, kTimeouts[1]);
	char text[160];
	snprintf(text, sizeof(text), "%s: the time follows the timeout", what);
	char times[64];
	snprintf(times, sizeof(times), "%.2f s and %.2f s", shorter / 1e6, longer / 1e6);
	check(longer - shorter > (kTimeouts[1] - kTimeouts[0]) / 2, text, times);
}


int
main(int argc, char** argv)
{
	char url[128];
	{
		StallingServer server(StallingServer::Silent);
		snprintf(url, sizeof(url), "https://127.0.0.1:%u/", server.Port());
		expect_timeouts(url, "https, no answer to the ClientHello");
	}
	{
		StallingServer server(StallingServer::Partial);
		snprintf(url, sizeof(url), "https://127.0.0.1:%u/", server.Port());
		expect_timeouts(url, "https, stall within the ServerHello");
	}
	{
		// The existing behaviour that must stay: the timeout after the connection is made
		StallingServer server(StallingServer::Silent);
		snprintf(url, sizeof(url), "http://127.0.0.1:%u/", server.Port());
		expect_timeouts(url, "http, no answer to the request");
	}
	if (argc > 1)
		expect_timeouts(argv[1], "connection that is never established");

	printf("%s: %d\n", sFailures == 0 ? "PASSED" : "FAILED", sFailures);
	return sFailures == 0 ? 0 : 1;
}
