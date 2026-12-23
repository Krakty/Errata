/*
 * Copyright 2026, RenkuOS contributors.
 * SPDX-License-Identifier: MIT
 */

/*!	BSecureSocket against local TLS servers with known good and bad
	certificates. Needs the servers below on <server-ip> (default
	192.168.122.1), each an "openssl s_server -www" with the given options,
	and a CA bundle that trusts the test CA in SSL_CERT_FILE. The names
	good.renku.test, x.wild.renku.test and a.b.wild.renku.test must resolve
	to <server-ip>.

	8441  -cert good.pem -alpn h2,http/1.1        TLS 1.3 capable, good chain
	8442  -cert wronghost.pem                     names other.example.org only
	8443  -cert expired.pem                       expired in 2021
	8444  -cert selfsigned.pem                    not issued by the test CA
	8445  -cert good.pem -tls1_1                  TLS 1.1 only
	8446  -cert good.pem -tls1_2                  TLS 1.2 only
	8447  -cert wronghost.pem -servername good.renku.test -servername_fatal
	      -cert2 good.pem                         fails without the right SNI
	      (s_server answers with -cert2 when the client sends the name of
	      -servername, with -cert when it sends none, and with a fatal alert
	      when it sends another name)
	8448  -cert good.pem -tls1                    TLS 1.0 only

	good.pem names good.renku.test, *.wild.renku.test and the server IP.
*/


#include <errno.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <Certificate.h>
#include <NetworkAddress.h>
#include <SecureSocket.h>
#include <String.h>


static int sFailures = 0;
static const char* sServer = "192.168.122.1";


static void
check(bool ok, const char* what, const char* detail = "")
{
	printf("%s %s%s%s\n", ok ? "ok  " : "FAIL", what, detail[0] ? ": " : "",
		detail);
	if (!ok)
		sFailures++;
}


class RecordingSocket : public BSecureSocket {
public:
	RecordingSocket(bool accept = false)
		:
		fAccept(accept),
		fFailedCalls(0)
	{
	}

	virtual bool CertificateVerificationFailed(BCertificate& certificate,
		const char* message)
	{
		fFailedCalls++;
		fMessage = message;
		return fAccept;
	}

	bool		fAccept;
	int			fFailedCalls;
	BString		fMessage;
};


/*!	Sends "GET /" and reads the s_server status page until the server
	closes. Returns the last Read() result (0 for a clean end of stream).
*/
static ssize_t
fetch_status_page(BSecureSocket& socket, BString& page)
{
	const char* request = "GET / HTTP/1.0\r\n\r\n";
	ssize_t written = socket.Write(request, strlen(request));
	if (written != (ssize_t)strlen(request))
		return written < 0 ? written : B_ERROR;

	char buffer[4096];
	ssize_t bytesRead;
	while ((bytesRead = socket.Read(buffer, sizeof(buffer))) > 0)
		page.Append(buffer, bytesRead);
	return bytesRead;
}


static BNetworkAddress
named(const char* host, uint16 port)
{
	return BNetworkAddress(host, port);
}


static void
expect_ok(const char* what, const BNetworkAddress& address,
	const char* mustContain = NULL)
{
	RecordingSocket socket;
	status_t status = socket.Connect(address, 5000000);
	BString detail;
	detail.SetToFormat("%s", strerror(status));
	if (status != B_OK) {
		if (socket.fFailedCalls > 0)
			detail << " (" << socket.fMessage << ")";
		check(false, what, detail.String());
		return;
	}

	BString page;
	ssize_t last = fetch_status_page(socket, page);
	int32 protocol = page.FindFirst("Protocol  : ");
	BString version;
	if (protocol >= 0)
		page.CopyInto(version, protocol + 12, 7);
	detail.SetToFormat("%s, %" B_PRId32 " bytes, last read %zd, %s",
		version.String(), page.Length(), last,
		page.FindFirst("Reused,") >= 0 ? "reused" : "new");
	check(page.Length() > 0 && socket.fFailedCalls == 0
			&& (mustContain == NULL || page.FindFirst(mustContain) >= 0),
		what, detail.String());
}


static status_t
expect_refused(const char* what, const BNetworkAddress& address,
	bool needCallback)
{
	RecordingSocket socket;
	status_t status = socket.Connect(address, 5000000);
	BString detail;
	detail.SetToFormat("status %s (%" B_PRId32 "), callback %d", strerror(status),
		status, socket.fFailedCalls);
	if (socket.fFailedCalls > 0)
		detail << " \"" << socket.fMessage << "\"";
	check(status != B_OK && (!needCallback || socket.fFailedCalls > 0),
		what, detail.String());
	return status;
}


int
main(int argc, char** argv)
{
	if (argc > 1)
		sServer = argv[1];
	if (getenv("SSL_CERT_FILE") == NULL)
		printf("note: SSL_CERT_FILE is not set; the test CA must be trusted\n");

	BNetworkAddress byIP(sServer, 8441);

	expect_ok("TLS 1.3 to a good server by name",
		named("good.renku.test", 8441), "TLSv1.3");
	expect_ok("good server by IP address (IP SAN)", byIP);
	expect_ok("wildcard name x.wild.renku.test",
		named("x.wild.renku.test", 8441));
	expect_refused("wildcard does not cover a.b.wild.renku.test",
		named("a.b.wild.renku.test", 8441), true);
	expect_ok("TLS 1.2 only server still works",
		named("good.renku.test", 8446), "TLSv1.2");
	expect_ok("SNI is sent (server rejects a wrong or missing name)",
		named("good.renku.test", 8447));

	expect_refused("wrong host name is refused",
		named("good.renku.test", 8442), true);
	expect_refused("expired certificate is refused",
		named("good.renku.test", 8443), true);
	expect_refused("self-signed certificate is refused",
		named("good.renku.test", 8444), true);
	expect_refused("TLS 1.1 only server is refused",
		named("good.renku.test", 8445), false);
	expect_refused("TLS 1.0 only server is refused",
		named("good.renku.test", 8448), false);

	// An address without a host name (built from a sockaddr) must still be
	// checked against the certificate: the peer's IP address is the name.
	{
		sockaddr_in in;
		memset(&in, 0, sizeof(in));
		in.sin_len = sizeof(in);
		in.sin_family = AF_INET;
		in.sin_port = htons(8442);
		inet_pton(AF_INET, sServer, &in.sin_addr);
		BNetworkAddress bare(in);
		expect_refused("address without host name, wrong certificate",
			bare, true);
		in.sin_port = htons(8441);
		BNetworkAddress bareGood(in);
		expect_ok("address without host name, IP SAN matches", bareGood);
	}

	// A subclass may accept a certificate after the user agreed to it.
	{
		RecordingSocket socket(true);
		status_t status = socket.Connect(named("good.renku.test", 8444),
			5000000);
		BString page;
		if (status == B_OK)
			fetch_status_page(socket, page);
		check(status == B_OK && socket.fFailedCalls > 0 && page.Length() > 0,
			"callback can accept a self-signed certificate", strerror(status));
	}

	// The second connection to the same server resumes the session.
	{
		RecordingSocket first;
		BString page;
		if (first.Connect(named("good.renku.test", 8441), 5000000) == B_OK)
			fetch_status_page(first, page);
		first.Disconnect();
			// openssl s_server serves one connection at a time
		RecordingSocket second;
		page = "";
		status_t status = second.Connect(named("good.renku.test", 8441),
			5000000);
		if (status == B_OK)
			fetch_status_page(second, page);
		check(page.FindFirst("Reused,") >= 0,
			"second connection resumes the TLS session",
			page.FindFirst("Reused,") >= 0 ? "reused" : "new session");
	}

	// ALPN: the server at 8441 offers h2 and http/1.1, the one at 8446
	// offers none.
	{
		const char* protocols[] = { "h2", "http/1.1" };
		RecordingSocket socket;
		socket.SetALPNProtocols(protocols, 2);
		status_t status = socket.Connect(named("good.renku.test", 8441),
			5000000);
		BString detail;
		detail.SetToFormat("%s, selected \"%s\", %s", strerror(status),
			socket.ALPNProtocol().String(), socket.ProtocolVersion().String());
		check(status == B_OK && socket.ALPNProtocol() == "h2"
				&& socket.ProtocolVersion() == "TLSv1.3",
			"ALPN selects h2, TLS 1.3 reported", detail.String());
		socket.Disconnect();

		const char* only11[] = { "http/1.1" };
		RecordingSocket socket11;
		socket11.SetALPNProtocols(only11, 1);
		status = socket11.Connect(named("good.renku.test", 8441), 5000000);
		check(status == B_OK && socket11.ALPNProtocol() == "http/1.1",
			"ALPN selects http/1.1 when only that is offered",
			socket11.ALPNProtocol().String());
		socket11.Disconnect();

		RecordingSocket none;
		none.SetALPNProtocols(protocols, 2);
		status = none.Connect(named("good.renku.test", 8446), 5000000);
		check(status == B_OK && none.ALPNProtocol() == "",
			"server without ALPN: no protocol selected", strerror(status));

		const char* bad[] = { "" };
		check(socket.SetALPNProtocols(bad, 1) == B_BAD_VALUE,
			"empty ALPN protocol name is refused");
	}

	// TLS 1.2 sessions are resumed too.
	{
		BString page;
		RecordingSocket first;
		if (first.Connect(named("good.renku.test", 8446), 5000000) == B_OK)
			fetch_status_page(first, page);
		first.Disconnect();
		RecordingSocket second;
		status_t status = second.Connect(named("good.renku.test", 8446),
			5000000);
		check(status == B_OK && second.IsSessionResumed(),
			"TLS 1.2 session is resumed", strerror(status));
	}

	// A session with a certificate the callback accepted is not kept: the
	// next connection must ask again.
	{
		BString page;
		RecordingSocket first(true);
		if (first.Connect(named("good.renku.test", 8444), 5000000) == B_OK)
			fetch_status_page(first, page);
		first.Disconnect();
		RecordingSocket second(true);
		status_t status = second.Connect(named("good.renku.test", 8444),
			5000000);
		check(status == B_OK && !second.IsSessionResumed()
				&& second.fFailedCalls > 0,
			"accepted bad certificate is asked about again",
			strerror(status));
	}

	// Error codes: certificate failures and refused protocol versions differ.
	{
		RecordingSocket socket;
		status_t status = socket.Connect(named("good.renku.test", 8443),
			5000000);
		check(status == B_NOT_ALLOWED, "bad certificate gives B_NOT_ALLOWED",
			strerror(status));
		RecordingSocket old;
		status = old.Connect(named("good.renku.test", 8445), 5000000);
		check(status == B_NOT_SUPPORTED,
			"refused protocol version gives B_NOT_SUPPORTED", strerror(status));
	}

	// Read() returns 0 at the end of the stream, as BDataIO requires.
	{
		RecordingSocket socket;
		BString page;
		ssize_t last = B_ERROR;
		if (socket.Connect(named("good.renku.test", 8441), 5000000) == B_OK)
			last = fetch_status_page(socket, page);
		BString detail;
		detail.SetToFormat("last read %zd (%s)", last,
			last < 0 ? strerror(last) : "eof");
		check(last == 0, "Read() returns 0 when the server closes",
			detail.String());
	}

	printf("%s: %d failure(s)\n", sFailures == 0 ? "PASS" : "FAIL",
		sFailures);
	return sFailures == 0 ? 0 : 1;
}
