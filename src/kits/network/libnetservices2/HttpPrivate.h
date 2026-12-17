/*
 * Copyright 2022 Haiku Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 */

#ifndef _B_HTTP_PRIVATE_H_
#define _B_HTTP_PRIVATE_H_

#include <string_view>

#include <HttpRequest.h>
#include <Url.h>


namespace BPrivate {

namespace Network {

/*!
	\brief Validate whether the string conforms to a HTTP token value

	RFC 7230 section 3.2.6 determines that valid tokens for the header name are:
	!#$%&'*+=.^_`|~, any digits or alpha.

	\returns \c true if the string is valid, or \c false if it is not.
*/
static inline bool
validate_http_token_string(const std::string_view& string)
{
	for (auto it = string.cbegin(); it < string.cend(); it++) {
		if (*it <= 31 || *it == 127 || *it == '(' || *it == ')' || *it == '<' || *it == '>'
			|| *it == '@' || *it == ',' || *it == ';' || *it == '\\' || *it == '"' || *it == '/'
			|| *it == '[' || *it == ']' || *it == '?' || *it == '=' || *it == '{' || *it == '}'
			|| *it == ' ')
			return false;
	}
	return true;
}


/*!
	\brief The HTTP proxy a BHttpSession sends its requests through (see BHttpSession::SetProxy()).

	\a authorization is the complete Proxy-Authorization field value ("Basic ..."), or empty to
	send none.
*/
struct HttpProxySettings {
	BString host;
	uint16 port = 0;
	BString authorization;
};


/*!
	\brief Two behaviours of the old BHttpRequest (libnetservices) that BHttpSession does not copy.

	For https through a proxy, the old kit resolved the origin's name itself, although only the
	proxy needs it, and sent the request inside the CONNECT tunnel in absolute form. BHttpSession
	gives the name to the proxy in the CONNECT request, so it never reaches the local resolver,
	and sends the origin form to the origin (RFC 9112, section 3.2.1). Set these to \c true for
	the old behaviour.
*/
static constexpr bool kProxyResolveOriginLocally = false;
static constexpr bool kProxyAbsoluteFormInTunnel = false;


BString build_basic_http_header(const BString& username, const BString& password);


} // namespace Network

} // namespace BPrivate

#endif // _B_HTTP_PRIVATE_H_
