/*
 * Copyright 2026, RenkuOS contributors.
 * SPDX-License-Identifier: MIT
 */


#include "ProxyTunnelSocket.h"

#include <errno.h>
#include <string.h>

#include <algorithm>

#include <NetworkAddress.h>


using namespace BPrivate::Network;


static const size_t kMaxReplySize = 4096;


ProxyTunnelSocket::ProxyTunnelSocket()
	:
	BSecureSocket()
{
}


/*!
	\brief The CONNECT request for \a host and \a port.

	Without \a authorization these are exactly the bytes BProxySecureSocket (and with it the old
	BHttpRequest) sends: no header fields at all.
*/
/*static*/ BString
ProxyTunnelSocket::ConnectRequest(const BString& host, uint16 port, const BString& authorization)
{
	BString target = host;
	if (target.FindFirst(':') >= 0 && target[0] != '[')
		target.Prepend("[").Append("]");

	BString request;
	request.SetToFormat("CONNECT %s:%d HTTP/1.0\r\n", target.String(), port);
	if (!authorization.IsEmpty())
		request << "Proxy-Authorization: " << authorization << "\r\n";
	request << "\r\n";
	return request;
}


/*!
	\brief Check the proxy's reply to CONNECT, given up to the end of its header.

	\returns B_OK for a 2xx status, B_BAD_VALUE for any other status (as BProxySecureSocket does)
		and B_BAD_DATA for a malformed reply. The status is put into \a httpStatus if it could be
		parsed.
*/
/*static*/ status_t
ProxyTunnelSocket::ParseConnectReply(const char* reply, size_t length, int* httpStatus)
{
	const char* end = reply + length;
	const char* lineEnd = NULL;
	for (const char* p = reply; p + 1 < end; p++) {
		if (p[0] == '\r' && p[1] == '\n') {
			lineEnd = p;
			break;
		}
	}
	if (lineEnd == NULL)
		return B_BAD_DATA;

	// HTTP/<digits>.<digits> SP <three digit status> [SP reason]
	if (lineEnd - reply < 12 || strncmp(reply, "HTTP/", 5) != 0)
		return B_BAD_DATA;
	const char* cursor = reply + 5;
	if (*cursor < '0' || *cursor > '9')
		return B_BAD_DATA;
	while (cursor < lineEnd && *cursor >= '0' && *cursor <= '9')
		cursor++;
	if (cursor >= lineEnd || *cursor != '.')
		return B_BAD_DATA;
	cursor++;
	if (cursor >= lineEnd || *cursor < '0' || *cursor > '9')
		return B_BAD_DATA;
	while (cursor < lineEnd && *cursor >= '0' && *cursor <= '9')
		cursor++;
	if (lineEnd - cursor < 4 || *cursor != ' '
		|| cursor[1] < '0' || cursor[1] > '9'
		|| cursor[2] < '0' || cursor[2] > '9'
		|| cursor[3] < '0' || cursor[3] > '9'
		|| (lineEnd - cursor > 4 && cursor[4] != ' ')) {
		return B_BAD_DATA;
	}

	int status = (cursor[1] - '0') * 100 + (cursor[2] - '0') * 10 + cursor[3] - '0';
	if (httpStatus != nullptr)
		*httpStatus = status;
	return status >= 200 && status <= 299 ? B_OK : B_BAD_VALUE;
}


/*!
	\brief Connect to \a proxy, ask it for a tunnel to \a host:\a port, and set up TLS with the
		origin through the tunnel.
*/
status_t
ProxyTunnelSocket::ConnectThrough(const BNetworkAddress& proxy, const BString& host, uint16 port,
	const BString& authorization, bigtime_t timeout)
{
	status_t status = InitCheck();
	if (status != B_OK)
		return status;

	// The timeout holds for connecting, then once for the whole exchange with the proxy, and
	// then for every write and read of the TLS handshake. The exchange gets one deadline and
	// not a timeout per read: the reply is read a byte at a time, so a proxy that sends a byte
	// just before each timeout could otherwise hold the caller for kMaxReplySize timeouts.
	status = BSocket::Connect(proxy, timeout);
	if (status != B_OK)
		return status == B_WOULD_BLOCK ? B_TIMED_OUT : status;

	const bool limited = timeout > 0 && timeout < B_INFINITE_TIMEOUT - system_time();
	const bigtime_t deadline = limited ? system_time() + timeout : B_INFINITE_TIMEOUT;

	BString request = ConnectRequest(host, port, authorization);
	for (int32 offset = 0; offset < request.Length();) {
		status = _WaitForExchange(false, deadline);
		if (status != B_OK)
			return _ExchangeFailed(status);
		ssize_t written = BSocket::Write(request.String() + offset, request.Length() - offset);
		if (written <= 0)
			return _ExchangeFailed(written == 0 ? B_ERROR : written);
		offset += written;
	}

	// Read the reply up to the end of its header, one byte at a time: what follows belongs to
	// the TLS handshake. Bounded, so that a broken proxy cannot keep us reading.
	char reply[kMaxReplySize + 1];
	size_t length = 0;
	while (true) {
		if (length == kMaxReplySize) {
			BSocket::Disconnect();
			return B_BAD_DATA;
		}
		status = _WaitForExchange(true, deadline);
		if (status != B_OK)
			return _ExchangeFailed(status);
		ssize_t bytesRead = BSocket::Read(reply + length, 1);
		if (bytesRead <= 0)
			return _ExchangeFailed(bytesRead == 0 ? B_ERROR : bytesRead);
		length++;
		if (length >= 4 && memcmp(reply + length - 4, "\r\n\r\n", 4) == 0)
			break;
	}
	reply[length] = '\0';

	status = ParseConnectReply(reply, length);
	if (status != B_OK) {
		BSocket::Disconnect();
		return status;
	}

	// Check the certificate against the origin's name: _SetupConnect() uses it for SNI and for
	// verification.
	return _SetupConnect(host.String());
}


/*!
	\brief Wait until the socket to the proxy can be read from (or written to), but not past
		\a deadline, the end of the time the whole exchange with the proxy may take.

	\returns B_OK when a read (or write) will not block, B_TIMED_OUT at the deadline.
*/
status_t
ProxyTunnelSocket::_WaitForExchange(bool read, bigtime_t deadline)
{
	if (deadline == B_INFINITE_TIMEOUT)
		return B_OK;
			// the socket blocks without a limit

	bigtime_t remaining = deadline - system_time();
	if (remaining <= 0)
		return B_TIMED_OUT;

	// The wait takes milliseconds: do not turn the last fraction of one into "do not wait".
	remaining = std::max(remaining, (bigtime_t)1000);
	status_t status = read ? BSocket::WaitForReadable(remaining)
		: BSocket::WaitForWritable(remaining);
	return status == B_WOULD_BLOCK ? B_TIMED_OUT : status;
}


/*!
	\brief End the connection after a failed write to or read from the proxy.

	When the descriptor is not a socket of ours anymore, something else in the team closed it,
	and its number may belong to another file by now: it is given up without closing it, as
	BHttpSession does for a connection in use. A blocking socket that would block has waited
	for its timeout.
*/
status_t
ProxyTunnelSocket::_ExchangeFailed(status_t error)
{
	if (error == B_FILE_ERROR || error == ENOTSOCK) {
		fSocket = -1;
		fIsConnected = false;
		fIsBound = false;
		return B_FILE_ERROR;
	}

	BSocket::Disconnect();
	return error == B_WOULD_BLOCK ? B_TIMED_OUT : error;
}
