/*
 * Copyright 2022 Haiku Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 */

#ifndef _B_HTTP_SESSION_H_
#define _B_HTTP_SESSION_H_

#include <memory>

#include <ExclusiveBorrow.h>
#include <Messenger.h>

class BString;
class BUrl;


namespace BPrivate {

namespace Network {

class BHttpRequest;
class BHttpResult;


class BHttpSession
{
public:
	// Constructors & Destructor
								BHttpSession();
								BHttpSession(const BHttpSession&) noexcept;
								BHttpSession(BHttpSession&&) noexcept = delete;
								~BHttpSession() noexcept;

	// Assignment operators
			BHttpSession&		operator=(const BHttpSession&) noexcept;
			BHttpSession&		operator=(BHttpSession&&) noexcept = delete;

	// Requests
	// When a target is supplied, decompressed bodies are streamed to it without
	// the in-memory decompressed-body limit. If the target is memory-backed,
	// the caller must enforce an appropriate size limit.
			BHttpResult			Execute(BHttpRequest&& request, BBorrow<BDataIO> target = nullptr,
									BMessenger observer = BMessenger());
			void				Cancel(int32 identifier);
			void				Cancel(const BHttpResult& request);

	// Concurrency limits
			void				SetMaxConnectionsPerHost(size_t maxConnections);
			void				SetMaxHosts(size_t maxConnections);

	// Proxy for the requests executed from now on
			void				SetProxy(const BString& host, uint16 port);
			void				SetProxy(const BString& host, uint16 port,
									const BString& username, const BString& password);
			void				ClearProxy();

private:
	struct Redirect;
	class Request;
	class Impl;
	class Http2Connection;
			std::shared_ptr<Impl> fImpl;
};


namespace UrlEvent {
enum { HttpStatus = '_HST', HttpFields = '_HHF', CertificateError = '_CER', HttpRedirect = '_HRE' };
}


namespace UrlEventData {
extern const char* HttpStatusCode;
extern const char* SSLCertificate;
extern const char* SSLMessage;
extern const char* HttpRedirectUrl;
} // namespace UrlEventData

} // namespace Network

} // namespace BPrivate

#endif // _B_HTTP_SESSION_H_
