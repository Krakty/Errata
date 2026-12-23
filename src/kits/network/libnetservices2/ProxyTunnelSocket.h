/*
 * Copyright 2026, RenkuOS contributors.
 * SPDX-License-Identifier: MIT
 */
#ifndef _B_PROXY_TUNNEL_SOCKET_H_
#define _B_PROXY_TUNNEL_SOCKET_H_


#include <SecureSocket.h>
#include <String.h>


namespace BPrivate {

namespace Network {


/*!
	\brief A TLS connection to an origin server through an HTTP proxy's CONNECT tunnel.

	Like BProxySecureSocket, but the origin is given by name, so that the proxy resolves it, and
	the CONNECT request can carry a Proxy-Authorization field. The certificate is checked
	against the origin, never the proxy.
*/
class ProxyTunnelSocket : public BSecureSocket
{
public:
								ProxyTunnelSocket();

			status_t			ConnectThrough(const BNetworkAddress& proxy, const BString& host,
									uint16 port, const BString& authorization,
									bigtime_t timeout = B_INFINITE_TIMEOUT);

	static	BString				ConnectRequest(const BString& host, uint16 port,
									const BString& authorization);
	static	status_t			ParseConnectReply(const char* reply, size_t length,
									int* httpStatus = nullptr);

private:
			status_t			_WaitForExchange(bool read, bigtime_t deadline);
			status_t			_ExchangeFailed(status_t error);
};


} // namespace Network

} // namespace BPrivate

#endif // _B_PROXY_TUNNEL_SOCKET_H_
