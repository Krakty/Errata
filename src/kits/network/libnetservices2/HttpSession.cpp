/*
 * Copyright 2022 Haiku Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 *
 * Authors:
 *		Niels Sascha Reedijk, niels.reedijk@gmail.com
 */

#include <algorithm>
#include <atomic>
#include <deque>
#include <list>
#include <map>
#include <optional>
#include <set>
#include <vector>

#include <AutoLocker.h>
#include <DataIO.h>
#include <ErrorsExt.h>
#include <HttpFields.h>
#include <HttpRequest.h>
#include <HttpResult.h>
#include <HttpSession.h>
#include <Locker.h>
#include <Messenger.h>
#include <NetBuffer.h>
#include <NetServicesDefs.h>
#include <NetworkAddress.h>
#include <OS.h>
#include <SecureSocket.h>
#include <Socket.h>
#include <ZlibCompressionAlgorithm.h>

#ifdef NGHTTP2_ENABLED
#	include <nghttp2/nghttp2.h>
#endif

#include "HttpBuffer.h"
#include "HttpParser.h"
#include "HttpPrivate.h"
#include "HttpResultPrivate.h"
#include "HttpSerializer.h"
#include "NetServicesPrivate.h"
#include "ProxyTunnelSocket.h"

using namespace std::literals;
using namespace BPrivate::Network;


/*!
	\brief Maximum size of the HTTP Header lines of the message.

	In the RFC there is no maximum, but we need to prevent the situation where we keep growing the
	internal buffer waiting for the end of line ('\r\n\') characters to occur.
*/
static constexpr ssize_t kMaxHeaderLineSize = 64 * 1024;


static int
port_for(const BUrl& url)
{
	if (url.HasPort())
		return url.Port();
	return url.Protocol() == "http" ? 80 : 443;
}


/*!
	\brief Whether two URLs have the same origin: scheme, host and port (RFC 6454 section 4).
*/
static bool
same_origin(const BUrl& a, const BUrl& b)
{
	return a.Protocol() == b.Protocol() && a.Host().ICompare(b.Host()) == 0
		&& port_for(a) == port_for(b);
}


struct CounterDeleter {
	void operator()(int32* counter) const noexcept { atomic_add(counter, -1); }
};


class BHttpSession::Request
{
public:
	Request(BHttpRequest&& request, BBorrow<BDataIO> target, BMessenger observer,
		std::optional<HttpProxySettings> proxy = std::nullopt);

	Request(Request& original, const Redirect& redirect);

	// States
	enum RequestState { InitialState, Connected, RequestSent, ContentReceived };
	RequestState State() const noexcept { return fRequestStatus; }

	// Result Helpers
	std::shared_ptr<HttpResultPrivate> Result() { return fResult; }
	void SetError(std::exception_ptr e);

	// Helpers for maintaining the connection count
	std::pair<BString, int> GetHost() const;
	void SetCounter(int32* counter) noexcept;

	// Operational methods
	void ResolveHostName();
	void OpenConnection();
	void TransferRequest();
	bool ReceiveResult();
	void Disconnect() noexcept;
	void AbandonSocket() noexcept;

	// HTTP/2
	bool IsSecure() const { return fRequest.Url().Protocol() == "https"; }
	bool HasProxy() const noexcept { return fProxy.has_value(); }
	bool NegotiatedHttp2() const noexcept;
	std::unique_ptr<BSocket> TakeSocket() noexcept { return std::move(fSocket); }
	std::unique_ptr<int32, CounterDeleter> TakeCounter() noexcept
	{
		return std::move(fConnectionCounter);
	}
	std::shared_ptr<Http2Connection> Connection() const noexcept { return fHttp2; }
	void SetConnection(std::shared_ptr<Http2Connection> connection) noexcept
	{
		fHttp2 = std::move(connection);
	}
	bool PrepareRetry(bool notProcessed) noexcept;
	void Http2Headers(std::vector<std::pair<BString, BString>>& headers) const;
	bool HasRequestBody() const noexcept { return fRequest.RequestBody() != nullptr; }
	ssize_t ReadRequestBody(uint8* buffer, size_t size, bool& end);
	void Http2Started();
	bool Http2Response(int status, const BString& fields);
	bool Http2Data(const uint8* data, size_t size);
	bool Http2End();

	// Object information
	int Socket() const noexcept { return fSocket->Socket(); }
	int32 Id() const noexcept { return fResult->id; }
	bool CanCancel() const noexcept { return fResult->CanCancel(); }

	// Inactivity timeout (the request's Timeout(), per read or write)
	bigtime_t Deadline() const noexcept { return fDeadline; }
	void ResetDeadline() noexcept;

	// Message helper
	void SendMessage(uint32 what, std::function<void(BMessage&)> dataFunc = nullptr) const;

private:
	BHttpRequest fRequest;

	// Request state/events
	RequestState fRequestStatus = InitialState;

	// Communication
	BMessenger fObserver;
	std::shared_ptr<HttpResultPrivate> fResult;

	// Connection
	BNetworkAddress fRemoteAddress;
	std::unique_ptr<BSocket> fSocket;

	// Sending and receiving
	HttpBuffer fBuffer;
	HttpSerializer fSerializer;
	HttpParser fParser;

	// Receive state
	BHttpStatus fStatus;
	BHttpFields fFields;
	bool fResponseStarted = false;

	// Redirection
	bool fMightRedirect = false;
	uint8 fRemainingRedirects;

	// Connection counter
	std::unique_ptr<int32, CounterDeleter> fConnectionCounter;

	// Inactivity timeout
	bigtime_t fDeadline = B_INFINITE_TIMEOUT;

	// Proxy, as the session had it set when the request was executed
	std::optional<HttpProxySettings> fProxy;

	// HTTP/2 connection the request is a stream on, if any
	std::shared_ptr<Http2Connection> fHttp2;
	int fRetries = 0;

	bool _Parse(ssize_t bytesRead, bool readEnd);
	bool _Http2Feed(const void* data, size_t size, bool readEnd);
};


class BHttpSession::Impl
{
public:
	Impl();
	~Impl() noexcept;

	BHttpResult Execute(BHttpRequest&& request, BBorrow<BDataIO> target, BMessenger observer);
	void Cancel(int32 identifier);
	void SetMaxConnectionsPerHost(size_t maxConnections);
	void SetMaxHosts(size_t maxConnections);
	void SetProxy(std::optional<HttpProxySettings> proxy);

private:
		// Thread functions
	static status_t ControlThreadEntry(void* arg);
	static status_t DataThreadEntry(void* arg);
	static status_t ControlThreadFunc(void* arg);
	static status_t DataThreadFunc(void* arg);

	// Helper functions
	std::vector<BHttpSession::Request> GetRequestsForControlThread();
	void SetFailed(BError& error);

private:
		// constants (can be accessed unlocked)
	const sem_id fControlQueueSem;
	const sem_id fDataQueueSem;
	const thread_id fControlThread;
	const thread_id fDataThread;

	// locking mechanism
	BLocker fLock;
	std::atomic<bool> fQuitting = false;

	// queues & shared data
	std::list<BHttpSession::Request> fControlQueue;
	std::deque<BHttpSession::Request> fDataQueue;
	std::vector<int32> fCancelList;
	std::exception_ptr fFailure;
		// set when one of the threads ended because of an internal error
	std::optional<HttpProxySettings> fProxy;

	// data owned by the controlThread
	using Host = std::pair<BString, int>;
	std::map<Host, int32> fConnectionCount;

	// data that can only be accessed atomically
	std::atomic<size_t> fMaxConnectionsPerHost = 2;
	std::atomic<size_t> fMaxHosts = 10;

	// data owned by the dataThread
	std::map<int, BHttpSession::Request> connectionMap;
	std::vector<object_wait_info> objectList;

	// HTTP/2 connections that new requests to a host can use (locked by fLock), and all open
	// HTTP/2 connections by socket (owned by the dataThread)
	std::map<Host, std::shared_ptr<Http2Connection>> fHttp2Hosts;
	std::map<int, std::shared_ptr<Http2Connection>> fHttp2Sockets;
	std::set<Host> fHttp1Hosts;
		// https hosts that did not choose HTTP/2 the last time (locked by fLock)
	std::deque<int32> fPendingCancels;
		// cancelled requests that the data thread has not seen yet: they were between the
		// control queue and the data queue, being connected (owned by the dataThread)

	void _ProcessHttp2(std::shared_ptr<Http2Connection> connection, bool io, bool disconnected);
	void _ForgetHttp2(const std::shared_ptr<Http2Connection>& connection);
};


struct BHttpSession::Redirect {
	BUrl url;
	bool redirectToGet;
};


#ifdef NGHTTP2_ENABLED

/*!
	\brief An HTTP/2 connection (RFC 9113) that carries requests to one host as streams.

	The framing, HPACK and flow control are done by nghttp2. The connection is created by the
	control thread once TLS negotiated "h2" through ALPN; after that it is only used by the data
	thread, so it needs no locking, except for fUsable, which the control thread reads to decide
	whether new requests to the host can go to this connection.

	Responses are handed to the request as an HTTP/1.1 status line, header fields and body, so
	the request handles redirects, content encodings, events and errors the same way for both
	protocols.
*/
class BHttpSession::Http2Connection
{
public:
	using Host = std::pair<BString, int>;

	// What happened to a request that left the connection
	enum class Outcome { Done, Failed, Redirected, Retry };
	struct Finished {
		Request request;
		Outcome outcome;
		std::exception_ptr error;
		std::optional<Redirect> redirect;
	};

	Http2Connection(std::unique_ptr<BSocket> socket, std::unique_ptr<int32, CounterDeleter> counter,
		Host host);
	~Http2Connection();

	int Socket() const noexcept { return fSocket->Socket(); }
	const Host& GetHost() const noexcept { return fHost; }
	bool IsUsable() const noexcept { return fUsable.load(); }
	bool IsDead() const noexcept { return fDead; }
	bool WantsWrite() const noexcept;
	size_t StreamCount() const noexcept { return fStreams.size(); }
	bigtime_t Deadline() const noexcept;

	void Submit(Request&& request);
	void Process(bool disconnected);
	bool Cancel(int32 identifier);
	void CancelAbandoned();
	void TimeOut(bigtime_t now);
	void Fail(std::exception_ptr error);
	void AbandonSocket() noexcept { fSocketAbandoned = true; }
	std::vector<Finished> TakeFinished() { return std::move(fFinished); }

private:
	struct Stream {
		Stream(Request&& request) : request(std::move(request)) {}
		Request request;
		int status = 0;
		BString fields;
		bool headersDone = false;
		bool sent = false;
			// the request header went out (into the output buffer at least)
		bool done = false;
		std::exception_ptr error;
		std::optional<Redirect> redirect;
	};

	void _Read();
	void _Write();
	void _Finish(int32 streamId, Outcome outcome, std::exception_ptr error = nullptr);
	template<typename Function> void _Deliver(int32 streamId, Stream& stream, Function function);

	static ssize_t _SendCallback(nghttp2_session*, const uint8_t*, size_t, int, void*);
	static int _HeaderCallback(nghttp2_session*, const nghttp2_frame* frame, const uint8_t* name,
		size_t nameLength, const uint8_t* value, size_t valueLength, uint8_t, void* data);
	static int _FrameReceivedCallback(nghttp2_session*, const nghttp2_frame* frame, void* data);
	static int _FrameSentCallback(nghttp2_session*, const nghttp2_frame* frame, void* data);
	static int _DataChunkCallback(nghttp2_session*, uint8_t flags, int32_t streamId,
		const uint8_t* data, size_t length, void* userData);
	static int _StreamCloseCallback(nghttp2_session*, int32_t streamId, uint32_t errorCode,
		void* data);
	static ssize_t _ReadBodyCallback(nghttp2_session*, int32_t streamId, uint8_t* buffer,
		size_t length, uint32_t* flags, nghttp2_data_source*, void* data);

private:
	std::unique_ptr<BSocket> fSocket;
	std::unique_ptr<int32, CounterDeleter> fCounter;
	Host fHost;
	nghttp2_session* fSession = nullptr;
	std::atomic<bool> fUsable = true;
	bool fDead = false;
	bool fSocketAbandoned = false;

	std::map<int32, Stream> fStreams;
	std::vector<Finished> fFinished;

	// Bytes nghttp2 produced that the socket did not take yet. While there are any, they are
	// written again unchanged, as TLS requires.
	std::vector<uint8> fOutput;
	size_t fOutputOffset = 0;
};


static constexpr int32 kHttp2StreamWindow = 1024 * 1024;
static constexpr int32 kHttp2ConnectionWindow = 16 * 1024 * 1024;


BHttpSession::Http2Connection::Http2Connection(std::unique_ptr<BSocket> socket,
	std::unique_ptr<int32, CounterDeleter> counter, Host host)
	:
	fSocket(std::move(socket)),
	fCounter(std::move(counter)),
	fHost(std::move(host))
{
	nghttp2_session_callbacks* callbacks;
	if (nghttp2_session_callbacks_new(&callbacks) != 0)
		throw std::bad_alloc();
	nghttp2_session_callbacks_set_send_callback(callbacks, _SendCallback);
	nghttp2_session_callbacks_set_on_header_callback(callbacks, _HeaderCallback);
	nghttp2_session_callbacks_set_on_frame_recv_callback(callbacks, _FrameReceivedCallback);
	nghttp2_session_callbacks_set_on_frame_send_callback(callbacks, _FrameSentCallback);
	nghttp2_session_callbacks_set_on_data_chunk_recv_callback(callbacks, _DataChunkCallback);
	nghttp2_session_callbacks_set_on_stream_close_callback(callbacks, _StreamCloseCallback);
	int result = nghttp2_session_client_new(&fSession, callbacks, this);
	nghttp2_session_callbacks_del(callbacks);
	if (result != 0)
		throw std::bad_alloc();

	// No server push; bigger windows than the 64 KiB default, so that one stream can use the
	// bandwidth of a link with some latency.
	nghttp2_settings_entry settings[] = {
		{NGHTTP2_SETTINGS_ENABLE_PUSH, 0},
		{NGHTTP2_SETTINGS_INITIAL_WINDOW_SIZE, kHttp2StreamWindow},
	};
	if (nghttp2_submit_settings(fSession, NGHTTP2_FLAG_NONE, settings, std::size(settings)) != 0
		|| nghttp2_session_set_local_window_size(fSession, NGHTTP2_FLAG_NONE, 0,
			kHttp2ConnectionWindow) != 0) {
		nghttp2_session_del(fSession);
		throw BRuntimeError(__PRETTY_FUNCTION__, "Cannot set up the HTTP/2 session");
	}
}


BHttpSession::Http2Connection::~Http2Connection()
{
	nghttp2_session_del(fSession);
	if (fSocketAbandoned) {
		// Something else closed the socket, and the descriptor number may belong to another
		// file by now. The destructor of BSocket would close that one, so the object is
		// leaked on purpose, see Request::AbandonSocket().
		fSocket.release();
	} else if (fSocket)
		fSocket->Disconnect();
}


bool
BHttpSession::Http2Connection::WantsWrite() const noexcept
{
	return fOutputOffset < fOutput.size() || nghttp2_session_want_write(fSession);
}


/*!
	\brief Start \a request as a new stream. Called by the data thread.
*/
void
BHttpSession::Http2Connection::Submit(Request&& request)
{
	if (fDead || !nghttp2_session_check_request_allowed(fSession)) {
		// The server is going away; the request goes to a new connection.
		fUsable.store(false);
		fFinished.push_back(Finished{std::move(request), Outcome::Retry, nullptr, std::nullopt});
		return;
	}

	std::vector<std::pair<BString, BString>> headers;
	try {
		request.Http2Headers(headers);
	} catch (...) {
		fFinished.push_back(
			Finished{std::move(request), Outcome::Failed, std::current_exception(), std::nullopt});
		return;
	}

	std::vector<nghttp2_nv> nva;
	nva.reserve(headers.size());
	for (auto& [name, value]: headers) {
		nva.push_back(nghttp2_nv{
			reinterpret_cast<uint8_t*>(const_cast<char*>(name.String())),
			reinterpret_cast<uint8_t*>(const_cast<char*>(value.String())),
			static_cast<size_t>(name.Length()), static_cast<size_t>(value.Length()),
			NGHTTP2_NV_FLAG_NONE});
	}

	nghttp2_data_provider body;
	body.source.ptr = nullptr;
	body.read_callback = _ReadBodyCallback;
	bool hasBody = request.HasRequestBody();

	int32 streamId = nghttp2_submit_request(fSession, nullptr, nva.data(), nva.size(),
		hasBody ? &body : nullptr, nullptr);
	if (streamId < 0) {
		// Most likely out of stream identifiers: this connection is used up.
		fUsable.store(false);
		fFinished.push_back(Finished{std::move(request), Outcome::Retry, nullptr, std::nullopt});
		return;
	}

	auto [it, inserted] = fStreams.emplace(streamId, Stream(std::move(request)));
	it->second.request.Http2Started();
}


/*!
	\brief Read and write what the socket allows. Called by the data thread when the socket is
		readable or writable, or got disconnected.
*/
void
BHttpSession::Http2Connection::Process(bool disconnected)
{
	if (fDead)
		return;

	try {
		_Read();
		if (disconnected && !fDead)
			throw BNetworkRequestError(__PRETTY_FUNCTION__, BNetworkRequestError::NetworkError);
		if (!fDead)
			_Write();
	} catch (...) {
		Fail(std::current_exception());
		return;
	}

	if (!nghttp2_session_want_read(fSession) && !WantsWrite()) {
		// The session has ended: both sides sent GOAWAY, or nghttp2 ended it because of a
		// protocol error by the server. Streams that are still open will not complete.
		fUsable.store(false);
		if (fStreams.empty())
			fDead = true;
		else {
			try {
				throw BNetworkRequestError(__PRETTY_FUNCTION__,
					BNetworkRequestError::ProtocolError, "The HTTP/2 connection was ended");
			} catch (...) {
				Fail(std::current_exception());
			}
		}
	}
}


void
BHttpSession::Http2Connection::_Read()
{
	uint8 buffer[16 * 1024];
	while (true) {
		ssize_t bytesRead = fSocket->Read(buffer, sizeof(buffer));
		if (bytesRead == B_WOULD_BLOCK || bytesRead == B_INTERRUPTED)
			return;
		if (bytesRead == 0) {
			// The server closed the connection. Streams that are still open have failed.
			fUsable.store(false);
			if (!fStreams.empty()) {
				throw BNetworkRequestError(__PRETTY_FUNCTION__,
					BNetworkRequestError::NetworkError, "Connection closed by the server");
			}
			fDead = true;
			return;
		}
		if (bytesRead < 0) {
			throw BNetworkRequestError(
				__PRETTY_FUNCTION__, BNetworkRequestError::NetworkError, bytesRead);
		}

		ssize_t processed = nghttp2_session_mem_recv(fSession, buffer, bytesRead);
		if (processed < 0) {
			throw BNetworkRequestError(__PRETTY_FUNCTION__, BNetworkRequestError::ProtocolError,
				nghttp2_strerror(processed));
		}
	}
}


void
BHttpSession::Http2Connection::_Write()
{
	while (true) {
		if (fOutputOffset == fOutput.size()) {
			fOutput.clear();
			fOutputOffset = 0;
			int result = nghttp2_session_send(fSession);
				// collects the frames through _SendCallback()
			if (result != 0) {
				throw BNetworkRequestError(__PRETTY_FUNCTION__,
					BNetworkRequestError::ProtocolError, nghttp2_strerror(result));
			}
			if (fOutput.empty())
				return;
		}

		ssize_t written = fSocket->Write(fOutput.data() + fOutputOffset,
			fOutput.size() - fOutputOffset);
		if (written == B_WOULD_BLOCK || written == B_INTERRUPTED)
			return;
		if (written <= 0) {
			throw BNetworkRequestError(__PRETTY_FUNCTION__, BNetworkRequestError::NetworkError,
				written == 0 ? B_IO_ERROR : written);
		}
		fOutputOffset += written;
	}
}


/*!
	\brief Cancel the request with \a identifier if it is a stream on this connection.
*/
bool
BHttpSession::Http2Connection::Cancel(int32 identifier)
{
	for (auto& [streamId, stream]: fStreams) {
		if (stream.request.Id() != identifier || stream.done)
			continue;
		nghttp2_submit_rst_stream(fSession, NGHTTP2_FLAG_NONE, streamId, NGHTTP2_CANCEL);
		try {
			throw BNetworkRequestError(__PRETTY_FUNCTION__, BNetworkRequestError::Canceled);
		} catch (...) {
			_Finish(streamId, Outcome::Failed, std::current_exception());
		}
		return true;
	}
	return false;
}


/*!
	\brief The earliest inactivity deadline of the requests on this connection.
*/
bigtime_t
BHttpSession::Http2Connection::Deadline() const noexcept
{
	bigtime_t deadline = B_INFINITE_TIMEOUT;
	for (const auto& [streamId, stream]: fStreams) {
		if (!stream.done)
			deadline = std::min(deadline, stream.request.Deadline());
	}
	return deadline;
}


/*!
	\brief Fail the requests that are past their inactivity deadline at \a now: nothing was
		sent or received on their stream for the request's Timeout().
*/
void
BHttpSession::Http2Connection::TimeOut(bigtime_t now)
{
	std::vector<int32> expired;
	for (auto& [streamId, stream]: fStreams) {
		if (!stream.done && stream.request.Deadline() <= now)
			expired.push_back(streamId);
	}
	for (auto streamId: expired) {
		nghttp2_submit_rst_stream(fSession, NGHTTP2_FLAG_NONE, streamId, NGHTTP2_CANCEL);
		try {
			throw BNetworkRequestError(__PRETTY_FUNCTION__,
				BNetworkRequestError::NetworkError, B_TIMED_OUT);
		} catch (...) {
			_Finish(streamId, Outcome::Failed, std::current_exception());
		}
	}
}


/*!
	\brief Reset the streams of requests whose result nobody waits for anymore.
*/
void
BHttpSession::Http2Connection::CancelAbandoned()
{
	std::vector<int32> abandoned;
	for (auto& [streamId, stream]: fStreams) {
		if (!stream.done && stream.request.CanCancel())
			abandoned.push_back(streamId);
	}
	for (auto streamId: abandoned) {
		nghttp2_submit_rst_stream(fSession, NGHTTP2_FLAG_NONE, streamId, NGHTTP2_CANCEL);
		_Finish(streamId, Outcome::Done);
	}
}


/*!
	\brief The connection failed: fail all of its requests with \a error.
*/
void
BHttpSession::Http2Connection::Fail(std::exception_ptr error)
{
	fUsable.store(false);
	fDead = true;
	std::vector<int32> streams;
	for (auto& [streamId, stream]: fStreams)
		streams.push_back(streamId);
	for (auto streamId: streams) {
		auto& stream = fStreams.find(streamId)->second;
		if (stream.done)
			_Finish(streamId, Outcome::Done);
		else if (stream.status == 0 && stream.request.PrepareRetry(!stream.sent)) {
			// Nothing came back for this one. That does not say that the server did not
			// process it (RFC 9113, section 8.7), so it goes on a new connection only if
			// doing it twice is the same as doing it once (RFC 9110, section 9.2.2), or
			// if it never left.
			_Finish(streamId, Outcome::Retry);
		} else
			_Finish(streamId, Outcome::Failed, error);
	}
}


void
BHttpSession::Http2Connection::_Finish(int32 streamId, Outcome outcome, std::exception_ptr error)
{
	auto it = fStreams.find(streamId);
	if (it == fStreams.end())
		return;
	auto& stream = it->second;
	if (outcome == Outcome::Done && stream.redirect)
		outcome = Outcome::Redirected;
	else if (outcome == Outcome::Done && stream.error) {
		outcome = Outcome::Failed;
		error = stream.error;
	}
	fFinished.push_back(
		Finished{std::move(stream.request), outcome, error, std::move(stream.redirect)});
	fStreams.erase(it);
}


/*!
	\brief Hand something to the request of a stream, and catch what the request throws, as it
		cannot go through nghttp2. The stream is reset when the request is done before the
		server finished it.
*/
template<typename Function>
void
BHttpSession::Http2Connection::_Deliver(int32 streamId, Stream& stream, Function function)
{
	if (stream.done)
		return;
	try {
		stream.done = function();
	} catch (const Redirect& redirect) {
		stream.redirect = redirect;
		stream.done = true;
	} catch (...) {
		stream.error = std::current_exception();
		stream.done = true;
	}
	if (stream.done && nghttp2_session_get_stream_remote_close(fSession, streamId) == 0)
		nghttp2_submit_rst_stream(fSession, NGHTTP2_FLAG_NONE, streamId, NGHTTP2_CANCEL);
}


/*static*/ ssize_t
BHttpSession::Http2Connection::_SendCallback(nghttp2_session*, const uint8_t* data,
	size_t length, int, void* userData)
{
	auto connection = static_cast<Http2Connection*>(userData);
	if (connection->fOutput.size() >= 64 * 1024)
		return NGHTTP2_ERR_WOULDBLOCK;
	connection->fOutput.insert(connection->fOutput.end(), data, data + length);
	return length;
}


/*static*/ int
BHttpSession::Http2Connection::_HeaderCallback(nghttp2_session*, const nghttp2_frame* frame,
	const uint8_t* name, size_t nameLength, const uint8_t* value, size_t valueLength, uint8_t,
	void* data)
{
	auto connection = static_cast<Http2Connection*>(data);
	if (frame->hd.type != NGHTTP2_HEADERS)
		return 0;
	auto it = connection->fStreams.find(frame->hd.stream_id);
	if (it == connection->fStreams.end() || it->second.headersDone)
		return 0;
		// trailers are ignored

	auto& stream = it->second;
	std::string_view nameView(reinterpret_cast<const char*>(name), nameLength);
	if (nameView == ":status") {
		if (valueLength != 3)
			return NGHTTP2_ERR_TEMPORAL_CALLBACK_FAILURE;
		stream.status = 0;
		for (size_t i = 0; i < 3; i++) {
			if (value[i] < '0' || value[i] > '9')
				return NGHTTP2_ERR_TEMPORAL_CALLBACK_FAILURE;
			stream.status = stream.status * 10 + value[i] - '0';
		}
		return 0;
	}
	if (nameLength > 0 && name[0] == ':')
		return 0;

	// nghttp2 has checked the field (RFC 9113, section 8.2.1): no CR, LF or NUL.
	stream.fields.Append(reinterpret_cast<const char*>(name), nameLength);
	stream.fields.Append(": ");
	stream.fields.Append(reinterpret_cast<const char*>(value), valueLength);
	stream.fields.Append("\r\n");
	return 0;
}


/*static*/ int
BHttpSession::Http2Connection::_FrameReceivedCallback(nghttp2_session*,
	const nghttp2_frame* frame, void* data)
{
	auto connection = static_cast<Http2Connection*>(data);

	if (frame->hd.type == NGHTTP2_GOAWAY) {
		// No new streams; streams above the last one the server will handle are closed by
		// nghttp2 with REFUSED_STREAM and retried elsewhere.
		connection->fUsable.store(false);
		return 0;
	}

	auto it = connection->fStreams.find(frame->hd.stream_id);
	if (it == connection->fStreams.end())
		return 0;
	auto& stream = it->second;
	int32 streamId = frame->hd.stream_id;

	if (frame->hd.type == NGHTTP2_HEADERS && !stream.headersDone) {
		if (stream.status >= 100 && stream.status < 200) {
			// informational response; the final one follows
			stream.status = 0;
			stream.fields = "";
			return 0;
		}
		stream.headersDone = true;
		connection->_Deliver(streamId, stream, [&stream]() {
			return stream.request.Http2Response(stream.status, stream.fields);
		});
	}

	if ((frame->hd.type == NGHTTP2_HEADERS || frame->hd.type == NGHTTP2_DATA)
		&& (frame->hd.flags & NGHTTP2_FLAG_END_STREAM) != 0) {
		connection->_Deliver(streamId, stream, [&stream]() { return stream.request.Http2End(); });
	}
	return 0;
}


/*static*/ int
BHttpSession::Http2Connection::_FrameSentCallback(nghttp2_session*, const nghttp2_frame* frame,
	void* data)
{
	if (frame->hd.type != NGHTTP2_HEADERS)
		return 0;
	auto connection = static_cast<Http2Connection*>(data);
	auto it = connection->fStreams.find(frame->hd.stream_id);
	if (it != connection->fStreams.end())
		it->second.sent = true;
	return 0;
}


/*static*/ int
BHttpSession::Http2Connection::_DataChunkCallback(nghttp2_session*, uint8_t, int32_t streamId,
	const uint8_t* data, size_t length, void* userData)
{
	auto connection = static_cast<Http2Connection*>(userData);
	auto it = connection->fStreams.find(streamId);
	if (it == connection->fStreams.end())
		return 0;
	auto& stream = it->second;
	connection->_Deliver(streamId, stream,
		[&stream, data, length]() { return stream.request.Http2Data(data, length); });
	return 0;
}


/*static*/ int
BHttpSession::Http2Connection::_StreamCloseCallback(nghttp2_session*, int32_t streamId,
	uint32_t errorCode, void* data)
{
	auto connection = static_cast<Http2Connection*>(data);
	auto it = connection->fStreams.find(streamId);
	if (it == connection->fStreams.end())
		return 0;
	auto& stream = it->second;

	if (stream.done) {
		connection->_Finish(streamId, Outcome::Done);
	} else if (errorCode == NGHTTP2_REFUSED_STREAM && stream.status == 0
		&& stream.request.PrepareRetry(true)) {
		// The server did not process the request (RFC 9113, section 8.7)
		connection->_Finish(streamId, Outcome::Retry);
	} else if (errorCode != NGHTTP2_NO_ERROR) {
		try {
			BString message;
			message.SetToFormat("Stream reset by the server: %s",
				nghttp2_http2_strerror(errorCode));
			throw BNetworkRequestError(__PRETTY_FUNCTION__, BNetworkRequestError::ProtocolError,
				message);
		} catch (...) {
			connection->_Finish(streamId, Outcome::Failed, std::current_exception());
		}
	} else {
		// Closed without END_STREAM having completed the response
		connection->_Deliver(streamId, stream, [&stream]() { return stream.request.Http2End(); });
		if (!stream.done) {
			try {
				throw BNetworkRequestError(__PRETTY_FUNCTION__,
					BNetworkRequestError::ProtocolError, "Incomplete HTTP/2 response");
			} catch (...) {
				stream.error = std::current_exception();
			}
		}
		connection->_Finish(streamId, Outcome::Done);
	}
	return 0;
}


/*static*/ ssize_t
BHttpSession::Http2Connection::_ReadBodyCallback(nghttp2_session*, int32_t streamId,
	uint8_t* buffer, size_t length, uint32_t* flags, nghttp2_data_source*, void* data)
{
	auto connection = static_cast<Http2Connection*>(data);
	auto it = connection->fStreams.find(streamId);
	if (it == connection->fStreams.end())
		return NGHTTP2_ERR_TEMPORAL_CALLBACK_FAILURE;

	bool end = false;
	ssize_t bytesRead;
	try {
		bytesRead = it->second.request.ReadRequestBody(buffer, length, end);
	} catch (...) {
		it->second.error = std::current_exception();
		it->second.done = true;
		return NGHTTP2_ERR_TEMPORAL_CALLBACK_FAILURE;
	}
	if (end)
		*flags |= NGHTTP2_DATA_FLAG_EOF;
	return bytesRead;
}

#endif // NGHTTP2_ENABLED


// #pragma mark -- BHttpSession::Impl


BHttpSession::Impl::Impl()
	:
	fControlQueueSem(create_sem(0, "http:control")),
	fDataQueueSem(create_sem(0, "http:data")),
	fControlThread(spawn_thread(ControlThreadEntry, "http:control", B_NORMAL_PRIORITY, this)),
	fDataThread(spawn_thread(DataThreadEntry, "http:data", B_NORMAL_PRIORITY, this))
{
	// check initialization of semaphores
	if (fControlQueueSem < 0)
		throw BRuntimeError(__PRETTY_FUNCTION__, "Cannot create control queue semaphore");
	if (fDataQueueSem < 0)
		throw BRuntimeError(__PRETTY_FUNCTION__, "Cannot create data queue semaphore");

	// set up internal threads
	if (fControlThread < 0)
		throw BRuntimeError(__PRETTY_FUNCTION__, "Cannot create control thread");
	if (resume_thread(fControlThread) != B_OK)
		throw BRuntimeError(__PRETTY_FUNCTION__, "Cannot resume control thread");

	if (fDataThread < 0)
		throw BRuntimeError(__PRETTY_FUNCTION__, "Cannot create data thread");
	if (resume_thread(fDataThread) != B_OK)
		throw BRuntimeError(__PRETTY_FUNCTION__, "Cannot resume data thread");
}


BHttpSession::Impl::~Impl() noexcept
{
	fQuitting.store(true);
	delete_sem(fControlQueueSem);
	delete_sem(fDataQueueSem);
	status_t threadResult;
	while (wait_for_thread(fControlThread, &threadResult) == B_INTERRUPTED)
		;
		// The control thread waits for the data thread
}


BHttpResult
BHttpSession::Impl::Execute(BHttpRequest&& request, BBorrow<BDataIO> target, BMessenger observer)
{
	auto lock = AutoLocker<BLocker>(fLock);
	auto wRequest = Request(std::move(request), std::move(target), observer, fProxy);

	auto retval = BHttpResult(wRequest.Result());
	if (fFailure) {
		wRequest.SetError(fFailure);
		return retval;
	}
	fControlQueue.push_back(std::move(wRequest));
	release_sem(fControlQueueSem);
	return retval;
}


void
BHttpSession::Impl::Cancel(int32 identifier)
{
	auto lock = AutoLocker<BLocker>(fLock);
	// Check if the item is on the control queue
	fControlQueue.remove_if([&identifier](auto& request) {
		if (request.Id() == identifier) {
			try {
				throw BNetworkRequestError(__PRETTY_FUNCTION__, BNetworkRequestError::Canceled);
			} catch (...) {
				request.SetError(std::current_exception());
			}
			return true;
		}
		return false;
	});

	// Get it on the list for deletion in the data queue
	fCancelList.push_back(identifier);
	release_sem(fDataQueueSem);
}


void
BHttpSession::Impl::SetMaxConnectionsPerHost(size_t maxConnections)
{
	if (maxConnections <= 0 || maxConnections >= INT32_MAX) {
		throw BRuntimeError(
			__PRETTY_FUNCTION__, "MaxConnectionsPerHost must be between 1 and INT32_MAX");
	}
	fMaxConnectionsPerHost.store(maxConnections, std::memory_order_relaxed);
}


void
BHttpSession::Impl::SetProxy(std::optional<HttpProxySettings> proxy)
{
	auto lock = AutoLocker<BLocker>(fLock);
	fProxy = std::move(proxy);
}


void
BHttpSession::Impl::SetMaxHosts(size_t maxConnections)
{
	if (maxConnections <= 0)
		throw BRuntimeError(__PRETTY_FUNCTION__, "MaxHosts must be 1 or more");
	fMaxHosts.store(maxConnections, std::memory_order_relaxed);
}


/*!
	\brief Put the session in the failed state, after an internal error ended one of its threads.

	The requests in the queues get the error, and so do all later ones.
*/
void
BHttpSession::Impl::SetFailed(BError& error)
{
	status_t status = B_ERROR;
	if (auto systemError = dynamic_cast<BSystemError*>(&error))
		status = systemError->Error();

	auto lock = AutoLocker<BLocker>(fLock);
	if (!fFailure) {
		fFailure = std::make_exception_ptr(BNetworkRequestError(__PRETTY_FUNCTION__,
			BNetworkRequestError::SystemError, status, error.DebugMessage()));
	}

	for (auto& request: fControlQueue)
		request.SetError(fFailure);
	fControlQueue.clear();
	for (auto& request: fDataQueue)
		request.SetError(fFailure);
	fDataQueue.clear();
}


/*static*/ status_t
BHttpSession::Impl::ControlThreadEntry(void* arg)
{
	BHttpSession::Impl* impl = static_cast<BHttpSession::Impl*>(arg);
	try {
		return ControlThreadFunc(arg);
	} catch (BError& error) {
		impl->SetFailed(error);
	}

	// The data thread finishes the requests that are already connected. The
	// destructor only waits for this thread, so it must not end first.
	status_t threadResult;
	while (wait_for_thread(impl->fDataThread, &threadResult) == B_INTERRUPTED)
		;
	return B_ERROR;
}


/*static*/ status_t
BHttpSession::Impl::DataThreadEntry(void* arg)
{
	BHttpSession::Impl* impl = static_cast<BHttpSession::Impl*>(arg);
	try {
		return DataThreadFunc(arg);
	} catch (BError& error) {
		impl->SetFailed(error);
	}

	// fFailure does not change once it is set
	for (auto& entry: impl->connectionMap)
		entry.second.SetError(impl->fFailure);
	impl->connectionMap.clear();
#ifdef NGHTTP2_ENABLED
	// The streams on the HTTP/2 connections will not be served anymore either
	for (auto& [socket, connection]: impl->fHttp2Sockets) {
		connection->Fail(impl->fFailure);
		for (auto& finished: connection->TakeFinished()) {
			if (finished.outcome != Http2Connection::Outcome::Done)
				finished.request.SetError(impl->fFailure);
		}
	}
	impl->fHttp2Sockets.clear();
	auto lock = AutoLocker<BLocker>(impl->fLock);
	impl->fHttp2Hosts.clear();
#endif
	return B_ERROR;
}


/*static*/ status_t
BHttpSession::Impl::ControlThreadFunc(void* arg)
{
	BHttpSession::Impl* impl = static_cast<BHttpSession::Impl*>(arg);

	// Outer loop to use the fControlQueueSem when new items have entered the queue
	while (true) {
		if (auto status = acquire_sem(impl->fControlQueueSem); status == B_INTERRUPTED)
			continue;
		else if (status != B_OK) {
			// Most likely B_BAD_SEM_ID indicating that the sem was deleted; go to cleanup
			break;
		}

		// Check if we have woken up because we are quitting
		if (impl->fQuitting.load())
			break;

		// Get items to process (locking done by the helper)
		auto requests = impl->GetRequestsForControlThread();
		if (requests.size() == 0)
			continue;

		for (auto& request: requests) {
			bool hasError = false;
			try {
#ifdef NGHTTP2_ENABLED
				if (!request.Connection()) {
#endif
				request.ResolveHostName();
				request.OpenConnection();
#ifdef NGHTTP2_ENABLED
					bool learned = false;
					if (request.NegotiatedHttp2()) {
						// The server speaks HTTP/2: the connection becomes one that carries
						// this and later requests to the host as streams.
						auto host = request.GetHost();
						auto connection = std::make_shared<Http2Connection>(
							request.TakeSocket(), request.TakeCounter(), host);
						request.SetConnection(connection);
						auto lock = AutoLocker<BLocker>(impl->fLock);
						impl->fHttp2Hosts[host] = connection;
						impl->fHttp1Hosts.erase(host);
						learned = true;
					} else if (request.IsSecure() && !request.HasProxy()) {
						auto lock = AutoLocker<BLocker>(impl->fLock);
						learned = impl->fHttp1Hosts.insert(request.GetHost()).second;
					}
					if (learned) {
						// Requests that waited for what this connection negotiated can go now
						release_sem(impl->fControlQueueSem);
					}
				}
#endif
			} catch (...) {
				request.SetError(std::current_exception());
				hasError = true;
			}

			if (hasError) {
				// Do not add the request back to the queue; release the sem to do another round
				// in case there is another item waiting because the limits of concurrent requests
				// were reached
				release_sem(impl->fControlQueueSem);
				continue;
			}

			impl->fLock.Lock();
			if (impl->fFailure) {
				// The data thread is gone
				request.SetError(impl->fFailure);
			} else
				impl->fDataQueue.push_back(std::move(request));
			impl->fLock.Unlock();
			release_sem(impl->fDataQueueSem);
		}
	}

	// Clean up and make sure we are quitting
	if (impl->fQuitting.load()) {
		// First wait for the data thread to complete. The destructor can
		// interrupt this, as its wait_for_thread() also resumes this thread.
		status_t threadResult;
		while (wait_for_thread(impl->fDataThread, &threadResult) == B_INTERRUPTED)
			;
		// Cancel all requests, including those that were connected after the
		// data thread stopped reading its queue
		try {
			throw BNetworkRequestError(__PRETTY_FUNCTION__, BNetworkRequestError::Canceled);
		} catch (...) {
			for (auto& request: impl->fControlQueue)
				request.SetError(std::current_exception());
			for (auto& request: impl->fDataQueue)
				request.SetError(std::current_exception());
		}
		// The requests in the data queue still count as connections in
		// fConnectionCount, which is destroyed before the queue.
		impl->fDataQueue.clear();
	} else {
		throw BRuntimeError(
			__PRETTY_FUNCTION__, "Unknown reason that the controlQueueSem is deleted");
	}

	// Cleanup: wait for data thread
	return B_OK;
}


static constexpr uint16 EVENT_TIMED_OUT = 0x2000;


/*static*/ status_t
BHttpSession::Impl::DataThreadFunc(void* arg)
{
	BHttpSession::Impl* data = static_cast<BHttpSession::Impl*>(arg);

	// initial initialization of wait list
	data->objectList.push_back(
		object_wait_info{data->fDataQueueSem, B_OBJECT_TYPE_SEMAPHORE, B_EVENT_ACQUIRE_SEMAPHORE});

	while (true) {
		// Wake up for the earliest inactivity deadline, if there is one
		bigtime_t deadline = B_INFINITE_TIMEOUT;
		for (const auto& entry: data->connectionMap)
			deadline = std::min(deadline, entry.second.Deadline());
#ifdef NGHTTP2_ENABLED
		for (const auto& entry: data->fHttp2Sockets)
			deadline = std::min(deadline, entry.second->Deadline());
#endif

		ssize_t status;
		if (deadline == B_INFINITE_TIMEOUT) {
			status = wait_for_objects(data->objectList.data(),
				data->objectList.size());
		} else {
			status = wait_for_objects_etc(data->objectList.data(),
				data->objectList.size(), B_ABSOLUTE_TIMEOUT, deadline);
		}
		if (status == B_INTERRUPTED)
			continue;
		else if (status == B_TIMED_OUT || status == B_WOULD_BLOCK) {
			// Nothing happened; the expired requests are handled below
			for (auto& item: data->objectList)
				item.events = 0;
		} else if (status < 0) {
			// Something went inexplicably wrong
			throw BSystemError("wait_for_objects()", status);
		}

		// First check if the change is in acquiring the sem, meaning that
		// there are new requests to be scheduled
		if (data->objectList[0].events == B_EVENT_ACQUIRE_SEMAPHORE) {
			if (auto status = acquire_sem(data->fDataQueueSem); status == B_INTERRUPTED)
				continue;
			else if (status != B_OK) {
				// Most likely B_BAD_SEM_ID indicating that the sem was deleted
				break;
			}

			// Process the cancelList and dataQueue. Note that there might
			// be a situation where a request is cancelled and added in the
			// same iteration, but that is taken care by this algorithm.
			data->fLock.Lock();
			while (!data->fDataQueue.empty()) {
				auto request = std::move(data->fDataQueue.front());
				data->fDataQueue.pop_front();

				auto pending = std::find(data->fPendingCancels.begin(),
					data->fPendingCancels.end(), request.Id());
				if (pending != data->fPendingCancels.end()) {
					// Cancelled while the control thread connected it
					data->fPendingCancels.erase(pending);
#ifdef NGHTTP2_ENABLED
					if (auto connection = request.Connection()) {
						// The HTTP/2 connection it opened can serve others
						data->fHttp2Sockets.emplace(connection->Socket(), connection);
					}
#endif
					request.Disconnect();
					try {
						throw BNetworkRequestError(
							__PRETTY_FUNCTION__, BNetworkRequestError::Canceled);
					} catch (...) {
						request.SetError(std::current_exception());
					}
					release_sem(data->fControlQueueSem);
					continue;
				}

#ifdef NGHTTP2_ENABLED
				if (auto connection = request.Connection()) {
					// A stream on an HTTP/2 connection
					data->fHttp2Sockets.emplace(connection->Socket(), connection);
					request.SetConnection(nullptr);
					connection->Submit(std::move(request));
					continue;
				}
#endif

				auto socket = request.Socket();
				request.ResetDeadline();

				data->connectionMap.insert(std::make_pair(socket, std::move(request)));
			}

			for (auto id: data->fCancelList) {
				bool found = false;
				for (auto it = data->connectionMap.begin(); it != data->connectionMap.end();
					it++) {
					if (it->second.Id() != id)
						continue;
					auto& request = it->second;
					request.Disconnect();
					try {
						throw BNetworkRequestError(
							__PRETTY_FUNCTION__, BNetworkRequestError::Canceled);
					} catch (...) {
						request.SetError(std::current_exception());
					}
					data->connectionMap.erase(it);
					release_sem(data->fControlQueueSem);
						// wake up control thread; there may queued requests unblocked.
					found = true;
					break;
				}
#ifdef NGHTTP2_ENABLED
				for (auto it = data->fHttp2Sockets.begin();
					!found && it != data->fHttp2Sockets.end(); it++) {
					found = it->second->Cancel(id);
				}
#endif
				if (!found) {
					// Either it is still being connected, or it has finished already. Keep a
					// bounded number of these.
					data->fPendingCancels.push_back(id);
					if (data->fPendingCancels.size() > 256)
						data->fPendingCancels.pop_front();
				}
			}
			data->fCancelList.clear();
			data->fLock.Unlock();
		} else if ((data->objectList[0].events & B_EVENT_INVALID) == B_EVENT_INVALID) {
			// The semaphore has been deleted. Start the cleanup
			break;
		}

		// Requests with nothing to do past their deadline have timed out
		bigtime_t now = system_time();
		for (auto& item: data->objectList) {
			if (item.type != B_OBJECT_TYPE_FD || item.events != 0)
				continue;
			auto it = data->connectionMap.find(item.object);
			if (it != data->connectionMap.end() && it->second.Deadline() <= now)
				item.events = EVENT_TIMED_OUT;
		}

		// Process all objects that are ready
		for (auto& item: data->objectList) {
			if (item.type != B_OBJECT_TYPE_FD || item.events == 0)
				continue;

#ifdef NGHTTP2_ENABLED
			if (auto connection = data->fHttp2Sockets.find(item.object);
				connection != data->fHttp2Sockets.end()) {
				if ((item.events & B_EVENT_INVALID) != 0) {
					// Something else in the team closed the socket. The descriptor number
					// may be in use again, so it must be neither used nor closed here; only
					// the requests on this connection fail (or go to a new one).
					auto http2 = connection->second;
					http2->AbandonSocket();
					try {
						throw BNetworkRequestError(__PRETTY_FUNCTION__,
							BNetworkRequestError::SystemError, B_FILE_ERROR,
							"Socket was deleted at an unexpected time");
					} catch (...) {
						http2->Fail(std::current_exception());
					}
					data->_ProcessHttp2(http2, false, false);
					continue;
				}
				data->_ProcessHttp2(connection->second, true,
					(item.events & B_EVENT_DISCONNECTED) != 0);
				continue;
			}
#endif

			auto found = data->connectionMap.find(item.object);
			if (found == data->connectionMap.end()) {
				// The request has ended (it was cancelled, for example) since the list was made
				continue;
			}
			auto& request = found->second;

			if ((item.events & B_EVENT_WRITE) == B_EVENT_WRITE) {
				auto error = false;
				try {
					request.TransferRequest();
				} catch (...) {
					request.SetError(std::current_exception());
					error = true;
				}

				if (!error)
					request.ResetDeadline();

				// End failed writes
				if (error) {
					request.Disconnect();
					data->connectionMap.erase(found);
					release_sem(data->fControlQueueSem);
						// wake up control thread; there may queued requests unblocked.
				}
			} else if ((item.events & B_EVENT_READ) == B_EVENT_READ) {
				auto finished = false;
				try {
					if (request.CanCancel())
						finished = true;
					else
						finished = request.ReceiveResult();
				} catch (const Redirect& r) {
					// Request is redirected, send back to the controlThread
					// Move existing request into a new request and hand over to the control queue
					try {
						auto lock = AutoLocker<BLocker>(data->fLock);
						if (data->fFailure)
							std::rethrow_exception(data->fFailure);
						data->fControlQueue.emplace_back(request, r);
						release_sem(data->fControlQueueSem);
					} catch (...) {
						// The new URL cannot be used (SetUrl() threw, for
						// example for an ftp: URL). The sibling handler below
						// does not catch what is thrown in this one.
						request.SetError(std::current_exception());
					}

					finished = true;
				} catch (...) {
					request.SetError(std::current_exception());
					finished = true;
				}

				if (!finished)
					request.ResetDeadline();

				if (finished) {
					// Clean up finished requests; including redirected requests
					request.Disconnect();
					data->connectionMap.erase(found);
					release_sem(data->fControlQueueSem);
						// wake up control thread; there may queued requests unblocked.
				}
			} else if ((item.events & B_EVENT_DISCONNECTED) == B_EVENT_DISCONNECTED) {
				try {
					throw BNetworkRequestError(
						__PRETTY_FUNCTION__, BNetworkRequestError::NetworkError);
				} catch (...) {
					request.SetError(std::current_exception());
				}
				data->connectionMap.erase(found);
				release_sem(data->fControlQueueSem);
					// wake up control thread; there may queued requests unblocked.
			} else if ((item.events & EVENT_TIMED_OUT) == EVENT_TIMED_OUT) {
				request.Disconnect();
				try {
					throw BNetworkRequestError(__PRETTY_FUNCTION__,
						BNetworkRequestError::NetworkError, B_TIMED_OUT);
				} catch (...) {
					request.SetError(std::current_exception());
				}
				data->connectionMap.erase(found);
				release_sem(data->fControlQueueSem);
					// wake up control thread; there may queued requests unblocked.
			} else {
				// Likely to be B_EVENT_INVALID: something else in the team
				// closed the socket. Only this request fails. The descriptor
				// number may be in use again, so it must not be closed here.
				request.AbandonSocket();
				try {
					throw BNetworkRequestError(__PRETTY_FUNCTION__,
						BNetworkRequestError::SystemError, B_FILE_ERROR,
						"Socket was deleted at an unexpected time");
				} catch (...) {
					request.SetError(std::current_exception());
				}
				data->connectionMap.erase(found);
				release_sem(data->fControlQueueSem);
					// wake up control thread; there may be queued requests unblocked.
			}
		}

#ifdef NGHTTP2_ENABLED
		// Hand back what new, cancelled, timed out or abandoned streams left behind. The streams
		// that made progress above have a new deadline by now.
		std::vector<std::shared_ptr<Http2Connection>> connections;
		for (auto& [socket, connection]: data->fHttp2Sockets)
			connections.push_back(connection);
		for (auto& connection: connections) {
			connection->TimeOut(system_time());
			data->_ProcessHttp2(connection, false, false);
		}
#endif

		// Rebuild the objectList
		data->objectList[0].events = B_EVENT_ACQUIRE_SEMAPHORE;
		data->objectList.resize(
			data->connectionMap.size() + data->fHttp2Sockets.size() + 1);

		auto i = 1;
		for (auto it = data->connectionMap.cbegin(); it != data->connectionMap.cend(); it++) {
			data->objectList[i].object = it->first;
			data->objectList[i].type = B_OBJECT_TYPE_FD;
			if (it->second.State() == Request::InitialState)
				throw BRuntimeError(__PRETTY_FUNCTION__, "Invalid state of request");
			else if (it->second.State() == Request::Connected)
				data->objectList[i].events = B_EVENT_WRITE | B_EVENT_DISCONNECTED;
			else
				data->objectList[i].events = B_EVENT_READ | B_EVENT_DISCONNECTED;
			i++;
		}
		for (auto& [socket, connection]: data->fHttp2Sockets) {
			data->objectList[i].object = socket;
			data->objectList[i].type = B_OBJECT_TYPE_FD;
			data->objectList[i].events = B_EVENT_READ | B_EVENT_DISCONNECTED;
#ifdef NGHTTP2_ENABLED
			if (connection->WantsWrite())
				data->objectList[i].events |= B_EVENT_WRITE;
#endif
			i++;
		}
	}
	// Clean up and make sure we are quitting
	if (data->fQuitting.load()) {
		// Cancel all requests
		for (auto it = data->connectionMap.begin(); it != data->connectionMap.end(); it++) {
			try {
				throw BNetworkRequestError(__PRETTY_FUNCTION__, BNetworkRequestError::Canceled);
			} catch (...) {
				it->second.SetError(std::current_exception());
			}
		}
#ifdef NGHTTP2_ENABLED
		for (auto& [socket, connection]: data->fHttp2Sockets) {
			try {
				throw BNetworkRequestError(__PRETTY_FUNCTION__, BNetworkRequestError::Canceled);
			} catch (...) {
				connection->Fail(std::current_exception());
			}
			for (auto& finished: connection->TakeFinished()) {
				if (finished.outcome != Http2Connection::Outcome::Done) {
					try {
						throw BNetworkRequestError(
							__PRETTY_FUNCTION__, BNetworkRequestError::Canceled);
					} catch (...) {
						finished.request.SetError(std::current_exception());
					}
				}
			}
		}
		data->fHttp2Sockets.clear();
		auto lock = AutoLocker<BLocker>(data->fLock);
		data->fHttp2Hosts.clear();
#endif
	} else {
		throw BRuntimeError(__PRETTY_FUNCTION__, "Unknown reason that the dataQueueSem is deleted");
	}

	return B_OK;
}


#ifdef NGHTTP2_ENABLED

/*!
	\brief Let \a connection read and write (if \a io), then deal with the requests that left
		it. Runs on the data thread.
*/
void
BHttpSession::Impl::_ProcessHttp2(std::shared_ptr<Http2Connection> connection, bool io,
	bool disconnected)
{
	if (io)
		connection->Process(disconnected);
	connection->CancelAbandoned();

	auto finishedRequests = connection->TakeFinished();
	for (auto& finished: finishedRequests) {
		switch (finished.outcome) {
			case Http2Connection::Outcome::Done:
				break;
			case Http2Connection::Outcome::Failed:
				finished.request.SetError(finished.error);
				break;
			case Http2Connection::Outcome::Redirected:
			{
				try {
					auto lock = AutoLocker<BLocker>(fLock);
					if (fFailure)
						std::rethrow_exception(fFailure);
					fControlQueue.emplace_back(finished.request, *finished.redirect);
				} catch (...) {
					// The new URL cannot be used (SetUrl() threw, for example for an ftp:
					// URL), or the control thread is gone.
					finished.request.SetError(std::current_exception());
				}
				break;
			}
			case Http2Connection::Outcome::Retry:
			{
				// The server did not process it; send it again, on another connection
				finished.request.SendMessage(UrlEvent::DebugMessage, [](BMessage& msg) {
					msg.AddUInt32(UrlEventData::DebugType, UrlEventData::DebugWarning);
					msg.AddString(UrlEventData::DebugMessage,
						"HTTP/2 stream refused; the request is sent again");
				});
				auto lock = AutoLocker<BLocker>(fLock);
				if (fFailure) {
					// The control thread is gone
					finished.request.SetError(fFailure);
				} else
					fControlQueue.push_back(std::move(finished.request));
				break;
			}
		}
	}
	if (!finishedRequests.empty())
		release_sem(fControlQueueSem);

	if (!connection->IsUsable())
		_ForgetHttp2(connection);
	if (connection->IsDead()) {
		fHttp2Sockets.erase(connection->Socket());
		release_sem(fControlQueueSem);
			// the connection counted against the host's connection limit
	}
}


/*!
	\brief New requests no longer go to \a connection.
*/
void
BHttpSession::Impl::_ForgetHttp2(const std::shared_ptr<Http2Connection>& connection)
{
	auto lock = AutoLocker<BLocker>(fLock);
	auto it = fHttp2Hosts.find(connection->GetHost());
	if (it != fHttp2Hosts.end() && it->second == connection)
		fHttp2Hosts.erase(it);
}

#endif // NGHTTP2_ENABLED


/*!
	\brief Internal helper that filters the lists of requests to guard against the concurrent
		requests limit.

	This method will do the locking of the internal structure.
*/
std::vector<BHttpSession::Request>
BHttpSession::Impl::GetRequestsForControlThread()
{
	std::vector<BHttpSession::Request> requests;

	// Clean up connection list if it is at the max number of hosts
	if (fConnectionCount.size() >= fMaxHosts.load()) {
		for (auto it = fConnectionCount.begin(); it != fConnectionCount.end();) {
			if (atomic_get(std::addressof(it->second)) == 0) {
				it = fConnectionCount.erase(it);
			} else {
				it++;
			}
		}
	}

	// Process the list of pending requests and review if they can be started.
	auto lock = AutoLocker<BLocker>(fLock);
	std::set<Host> opening;
	fControlQueue.remove_if([this, &requests, &opening](auto& request) {
		auto host = request.GetHost();
#ifdef NGHTTP2_ENABLED
		if (request.IsSecure() && !request.HasProxy()) {
			// Requests to a host with an HTTP/2 connection go there as another stream; they do not
			// count against the connection limit.
			auto connection = fHttp2Hosts.find(host);
			if (connection != fHttp2Hosts.end() && connection->second->IsUsable()) {
				request.SetConnection(connection->second);
				requests.emplace_back(std::move(request));
				return true;
			}

			// Unless the host is known to choose HTTP/1.1, open one connection and see what it
			// negotiates before opening more (RFC 9113, section 9.1).
			if (fHttp1Hosts.find(host) == fHttp1Hosts.end()) {
				if (opening.find(host) != opening.end())
					return false;
				opening.insert(host);
			}
		}
#endif
		auto it = fConnectionCount.find(host);
		if (it != fConnectionCount.end()) {
			if (static_cast<size_t>(atomic_get(std::addressof(it->second)))
				>= fMaxConnectionsPerHost.load(std::memory_order_relaxed)) {
				request.SendMessage(UrlEvent::DebugMessage, [](BMessage& msg) {
					msg.AddUInt32(UrlEventData::DebugType, UrlEventData::DebugWarning);
					msg.AddString(UrlEventData::DebugMessage,
						"Request is queued: too many active connections for host");
				});
				return false;
			} else {
				atomic_add(std::addressof(it->second), 1);
				request.SetCounter(std::addressof(it->second));
			}
		} else {
			if (fConnectionCount.size() == fMaxHosts.load()) {
				request.SendMessage(UrlEvent::DebugMessage, [](BMessage& msg) {
					msg.AddUInt32(UrlEventData::DebugType, UrlEventData::DebugWarning);
					msg.AddString(UrlEventData::DebugMessage,
						"Request is queued: maximum number of concurrent hosts");
				});
				return false;
			}
			auto [newIt, success] = fConnectionCount.insert({host, 1});
			if (!success) {
				// Cannot happen, the host was not found above
				request.SetError(std::make_exception_ptr(BNetworkRequestError(
					__PRETTY_FUNCTION__, BNetworkRequestError::SystemError, B_ERROR,
					"Cannot insert into fConnectionCount")));
				return true;
			}
			request.SetCounter(std::addressof(newIt->second));
		}
		requests.emplace_back(std::move(request));
		return true;
	});
	return requests;
}


// #pragma mark -- BHttpSession (public interface)


BHttpSession::BHttpSession()
{
	fImpl = std::make_shared<BHttpSession::Impl>();
}


BHttpSession::~BHttpSession() = default;


BHttpSession::BHttpSession(const BHttpSession&) noexcept = default;


BHttpSession& BHttpSession::operator=(const BHttpSession&) noexcept = default;


BHttpResult
BHttpSession::Execute(BHttpRequest&& request, BBorrow<BDataIO> target, BMessenger observer)
{
	return fImpl->Execute(std::move(request), std::move(target), observer);
}


void
BHttpSession::Cancel(int32 identifier)
{
	fImpl->Cancel(identifier);
}


void
BHttpSession::Cancel(const BHttpResult& request)
{
	fImpl->Cancel(request.Identity());
}


void
BHttpSession::SetMaxConnectionsPerHost(size_t maxConnections)
{
	fImpl->SetMaxConnectionsPerHost(maxConnections);
}


void
BHttpSession::SetMaxHosts(size_t maxConnections)
{
	fImpl->SetMaxHosts(maxConnections);
}


/*!
	\brief Send the requests executed from now on through the HTTP proxy at \a host:\a port.

	This is the proxy of BUrlContext::SetProxy() in the old BHttpRequest: an http request goes
	to the proxy in absolute form, an https request through a CONNECT tunnel, and the
	certificate is checked against the origin server. The proxy resolves the origin's name.
*/
void
BHttpSession::SetProxy(const BString& host, uint16 port)
{
	HttpProxySettings proxy;
	proxy.host = host;
	proxy.port = port;
	fImpl->SetProxy(proxy);
}


/*!
	\brief Like SetProxy(host, port), with Basic credentials for the proxy (RFC 9110, section
		11.7.2). They go in a Proxy-Authorization field to the proxy only: in the CONNECT
		request for https, and in the request itself for http.
*/
void
BHttpSession::SetProxy(const BString& host, uint16 port, const BString& username,
	const BString& password)
{
	HttpProxySettings proxy;
	proxy.host = host;
	proxy.port = port;
	proxy.authorization = build_basic_http_header(username, password);
	fImpl->SetProxy(proxy);
}


/*!
	\brief Connect directly to the servers for the requests executed from now on.
*/
void
BHttpSession::ClearProxy()
{
	fImpl->SetProxy(std::nullopt);
}


// #pragma mark -- BHttpSession::Request (helpers)
BHttpSession::Request::Request(BHttpRequest&& request, BBorrow<BDataIO> target, BMessenger observer,
	std::optional<HttpProxySettings> proxy)
	:
	fRequest(std::move(request)),
	fObserver(observer),
	fProxy(std::move(proxy))
{
	auto identifier = get_netservices_request_identifier();

	// interpret the remaining redirects
	fRemainingRedirects = fRequest.MaxRedirections();

	// create shared data
	fResult = std::make_shared<HttpResultPrivate>(identifier);

	// check if there is a target
	if (target.HasValue())
		fResult->bodyTarget = std::move(target);
	fParser.SetLimitDecompressedBody(!fResult->bodyTarget.HasValue());

	// inform the parser when we do a HEAD request, so not to expect content
	if (fRequest.Method() == BHttpMethod::Head)
		fParser.SetNoContent();
}


BHttpSession::Request::Request(Request& original, const BHttpSession::Redirect& redirect)
	:
	fRequest(std::move(original.fRequest)),
	fObserver(original.fObserver),
	fResult(original.fResult),
	fProxy(original.fProxy)
{
	// The credentials and cookies set for the original URL are not for another origin.
	if (!same_origin(fRequest.Url(), redirect.url)) {
		fRequest.ClearAuthentication();
		BHttpFields fields = fRequest.Fields();
		fields.RemoveField("Authorization"sv);
		fields.RemoveField("Cookie"sv);
		fRequest.SetFields(fields);
	}

	// update the original request with the new location
	fRequest.SetUrl(redirect.url);

	if (redirect.redirectToGet
		&& (fRequest.Method() != BHttpMethod::Head && fRequest.Method() != BHttpMethod::Get)) {
		fRequest.SetMethod(BHttpMethod::Get);
		fRequest.ClearRequestBody();
	}

	fRemainingRedirects = original.fRemainingRedirects - 1;
	fParser.SetLimitDecompressedBody(!fResult->bodyTarget.HasValue());

	// inform the parser when we do a HEAD request, so not to expect content
	if (fRequest.Method() == BHttpMethod::Head)
		fParser.SetNoContent();
}


/*!
	\brief Helper that sets the error in the result to \a e and notifies the listeners.
*/
void
BHttpSession::Request::SetError(std::exception_ptr e)
{
	fResult->SetError(e);
	SendMessage(UrlEvent::DebugMessage, [&e](BMessage& msg) {
		msg.AddUInt32(UrlEventData::DebugType, UrlEventData::DebugError);
		try {
			std::rethrow_exception(e);
		} catch (BError& error) {
			msg.AddString(UrlEventData::DebugMessage, error.DebugMessage());
		} catch (std::exception& error) {
			msg.AddString(UrlEventData::DebugMessage, error.what());
		} catch (...) {
			msg.AddString(UrlEventData::DebugMessage, "Unknown exception");
		}
	});
	SendMessage(UrlEvent::RequestCompleted,
		[](BMessage& msg) { msg.AddBool(UrlEventData::Success, false); });
}


std::pair<BString, int>
BHttpSession::Request::GetHost() const
{
	return {fRequest.Url().Host(), fRequest.Url().Port()};
}


void
BHttpSession::Request::SetCounter(int32* counter) noexcept
{
	fConnectionCounter = std::unique_ptr<int32, CounterDeleter>(counter);
}


/*!
	\brief Resolve the hostname for a request
*/
void
BHttpSession::Request::ResolveHostName()
{
	int port;
	if (fRequest.Url().HasPort())
		port = fRequest.Url().Port();
	else if (fRequest.Url().Protocol() == "https")
		port = 443;
	else
		port = 80;

	if (fProxy) {
		// Only the proxy's name is resolved: for https the proxy gets the origin's name in the
		// CONNECT request, for http in the request line.
		if (kProxyResolveOriginLocally && fRequest.Url().Protocol() == "https") {
			BNetworkAddress origin;
			if (auto status = origin.SetTo(fRequest.Url().Host(), port); status != B_OK) {
				throw BNetworkRequestError(
					"BNetworkAddress::SetTo()", BNetworkRequestError::HostnameError, status);
			}
		}
		if (auto status = fRemoteAddress.SetTo(fProxy->host, fProxy->port); status != B_OK) {
			throw BNetworkRequestError(
				"BNetworkAddress::SetTo()", BNetworkRequestError::HostnameError, status);
		}
	} else if (auto status = fRemoteAddress.SetTo(fRequest.Url().Host(), port); status != B_OK) {
		throw BNetworkRequestError(
			"BNetworkAddress::SetTo()", BNetworkRequestError::HostnameError, status);
	}

	SendMessage(UrlEvent::HostNameResolved,
		[this](BMessage& msg) { msg.AddString(UrlEventData::HostName, fRequest.Url().Host()); });
}


/*!
	\brief Open the connection and make the socket non-blocking after opening it
*/
void
BHttpSession::Request::OpenConnection()
{
	// Set up the socket
	if (fRequest.Url().Protocol() == "https" && fProxy) {
		// A TLS connection to the origin through the proxy's CONNECT tunnel
		// The request's timeout holds for every step of it. When something else in the team
		// closes the socket meanwhile, the tunnel gives the descriptor up without closing it,
		// and only this request fails.
		auto tunnel = std::make_unique<ProxyTunnelSocket>();
		int port = fRequest.Url().HasPort() ? fRequest.Url().Port() : 443;
		if (auto status = tunnel->ConnectThrough(fRemoteAddress, fRequest.Url().Host(), port,
				fProxy->authorization, fRequest.Timeout());
			status != B_OK) {
			if (status == B_FILE_ERROR) {
				throw BNetworkRequestError("ProxyTunnelSocket::ConnectThrough()",
					BNetworkRequestError::SystemError, status,
					"Socket was deleted at an unexpected time");
			}
			throw BNetworkRequestError("ProxyTunnelSocket::ConnectThrough()",
				BNetworkRequestError::NetworkError, status);
		}
		fSocket = std::move(tunnel);
	} else {
		if (fRequest.Url().Protocol() == "https") {
			// To do: secure socket with callbacks to check certificates
			auto secureSocket = std::make_unique<BSecureSocket>();
#ifdef NGHTTP2_ENABLED
			// Offer HTTP/2 (RFC 9113, section 3.2); the server may choose either. Not through
			// a proxy's tunnel: there the request stays HTTP/1.1.
			static const char* const kProtocols[] = {"h2", "http/1.1"};
			secureSocket->SetALPNProtocols(kProtocols, 2);
#endif
			fSocket = std::move(secureSocket);
		} else {
			fSocket = std::make_unique<BSocket>();
		}

		// Open connection (to the proxy for http with a proxy). The request's timeout holds
		// while connecting and for every read and write of the TLS handshake. It must be given
		// to Connect(): that opens the socket and sets its timeout, so there is no socket to
		// set one on before, and one set before would be replaced.
		if (auto status = fSocket->Connect(fRemoteAddress, fRequest.Timeout());
			status != B_OK) {
			// The socket blocks: when connect() "would block", it has waited for the timeout
			if (status == B_WOULD_BLOCK)
				status = B_TIMED_OUT;
			// TODO: inform listeners that the connection failed
			throw BNetworkRequestError(
				"BSocket::Connect()", BNetworkRequestError::NetworkError, status);
		}
	}

	// Make the rest of the interaction non-blocking
	auto flags = fcntl(fSocket->Socket(), F_GETFL, 0);
	if (flags == -1)
		throw BRuntimeError("fcntl()", "Error getting socket flags");
	if (fcntl(fSocket->Socket(), F_SETFL, flags | O_NONBLOCK) != 0)
		throw BRuntimeError("fcntl()", "Error setting non-blocking flag on socket");

	SendMessage(UrlEvent::ConnectionOpened);

	fRequestStatus = Connected;
}


/*!
	\brief Transfer data from the request to the socket.

	\returns \c true if the request is complete, or false if there is more.
*/
void
BHttpSession::Request::TransferRequest()
{
	// Assert that we are in the right state
	if (fRequestStatus != Connected)
		throw BRuntimeError(
			__PRETTY_FUNCTION__, "Write request for object that is not in the Connected state");

	if (!fSerializer.IsInitialized())
		fSerializer.SetTo(fBuffer, fRequest, fProxy ? &*fProxy : nullptr);

	auto currentBytesWritten = fSerializer.Serialize(fBuffer, fSocket.get());

	if (currentBytesWritten > 0) {
		SendMessage(UrlEvent::UploadProgress, [this](BMessage& msg) {
			msg.AddInt64(UrlEventData::NumBytes, fSerializer.BodyBytesTransferred());
			if (auto totalSize = fSerializer.BodyBytesTotal())
				msg.AddInt64(UrlEventData::TotalBytes, totalSize.value());
		});
	}

	if (fSerializer.Complete())
		fRequestStatus = RequestSent;
}


/*!
	\brief Transfer data from the socket and parse the result.

	\returns \c true if the request is complete, or false if there is more.
*/
bool
BHttpSession::Request::ReceiveResult()
{
	// A status or field line can only be parsed once it is all in the buffer.
	// If the buffer is full without a complete line, make room for a longer
	// one, up to kMaxHeaderLineSize.
	if (fParser.State() == HttpInputStreamState::StatusLine
		|| fParser.State() == HttpInputStreamState::Fields) {
		fBuffer.Flush();
		if (fBuffer.RemainingBytes() == fBuffer.Capacity()) {
			if (fBuffer.Capacity() >= static_cast<size_t>(kMaxHeaderLineSize)) {
				throw BNetworkRequestError(__PRETTY_FUNCTION__,
					BNetworkRequestError::ProtocolError,
					"A status or header line is too long");
			}
			fBuffer.Reserve(std::min(fBuffer.Capacity() * 2,
				static_cast<size_t>(kMaxHeaderLineSize)));
		}
	}

	// First: stream data from the socket
	auto bytesRead = fBuffer.ReadFrom(fSocket.get());

	if (bytesRead == B_WOULD_BLOCK || bytesRead == B_INTERRUPTED)
		return false;

	return _Parse(bytesRead, bytesRead == 0);
}


/*!
	\brief Parse the response in fBuffer, after \a bytesRead more bytes arrived. \a readEnd
		means that no more will come.

	\returns \c true if the request is complete, or false if there is more.
*/
bool
BHttpSession::Request::_Parse(ssize_t bytesRead, bool readEnd)
{
	// Parse the content in the buffer
parseResponse:
	switch (fParser.State()) {
		case HttpInputStreamState::StatusLine:
		{
			if (!fResponseStarted && fBuffer.RemainingBytes() > 0) {
				// The first bytes of the response have arrived. Not again for
				// the final response after an interim (1xx) one.
				fResponseStarted = true;
				SendMessage(UrlEvent::ResponseStarted);
			}

			if (fParser.ParseStatus(fBuffer, fStatus)) {
				// the status headers are now received, decide what to do next

				// Determine if we can handle redirects; else notify of receiving status
				if (fRemainingRedirects > 0) {
					switch (fStatus.StatusCode()) {
						case BHttpStatusCode::MovedPermanently:
						case BHttpStatusCode::TemporaryRedirect:
						case BHttpStatusCode::PermanentRedirect:
							// These redirects require the request body to be sent again. It this is
							// possible, BHttpRequest::RewindBody() will return true in which case
							// we can handle the redirect.
							if (!fRequest.RewindBody())
								break;
							[[fallthrough]];
						case BHttpStatusCode::Found:
						case BHttpStatusCode::SeeOther:
							// These redirects redirect to GET, so we don't care if we can rewind
							// the body; in this case redirect
							fMightRedirect = true;
							break;
						default:
							break;
					}
				}

				if ((fStatus.StatusClass() == BHttpStatusClass::ClientError
						|| fStatus.StatusClass() == BHttpStatusClass::ServerError)
					&& fRequest.StopOnError()) {
					fRequestStatus = ContentReceived;
					fResult->SetStatus(std::move(fStatus));
					fResult->SetFields(BHttpFields());
					fResult->SetBody();
					SendMessage(UrlEvent::RequestCompleted,
						[](BMessage& msg) { msg.AddBool(UrlEventData::Success, true); });
					return true;
				}

				const bool interim
					= fStatus.StatusClass() == BHttpStatusClass::Informational;
				if (!fMightRedirect && !interim) {
					// we are not redirecting and there is no error, so inform listeners
					SendMessage(UrlEvent::HttpStatus, [this](BMessage& msg) {
						msg.AddInt16(UrlEventData::HttpStatusCode, fStatus.code);
					});
					fResult->SetStatus(BHttpStatus{fStatus.code, std::move(fStatus.text)});
				}
			} else {
				// We do not have enough data for the status line yet
				if (readEnd) {
					throw BNetworkRequestError(__PRETTY_FUNCTION__,
						BNetworkRequestError::ProtocolError,
						"Response did not include a complete status line");
				}
				return false;
			}
			[[fallthrough]];
		}
		case HttpInputStreamState::Fields:
		{
			if (!fParser.ParseFields(fBuffer, fFields)) {
				// there may be more headers to receive, throw an error if there will be no more
				if (readEnd) {
					throw BNetworkRequestError(__PRETTY_FUNCTION__,
						BNetworkRequestError::ProtocolError,
						"Response did not include a complete header section");
				}
				break;
			}

			if (fParser.State() == HttpInputStreamState::StatusLine) {
				// That was an interim (1xx) response: drop its fields and parse
				// the final response, which may already be in the buffer, so do
				// not wait for the socket.
				fFields.MakeEmpty();
				goto parseResponse;
			}

			// The headers have been received, now set up the rest of the response handling

			// Handle redirects
			if (fMightRedirect) {
				auto redirectToGet = false;
				switch (fStatus.StatusCode()) {
					case BHttpStatusCode::Found:
					case BHttpStatusCode::SeeOther:
						// 302 and 303 redirections convert all requests to GET request, except for
						// HEAD
						redirectToGet = true;
						[[fallthrough]];
					case BHttpStatusCode::MovedPermanently:
					case BHttpStatusCode::TemporaryRedirect:
					case BHttpStatusCode::PermanentRedirect:
					{
						auto locationField = fFields.FindField("Location");
						if (locationField == fFields.end()) {
							throw BNetworkRequestError(__PRETTY_FUNCTION__,
								BNetworkRequestError::ProtocolError,
								"Redirect; the Location field must be present and cannot be found");
						}
						auto locationString = BString(
							(*locationField).Value().data(), (*locationField).Value().size());
						auto redirect = BHttpSession::Redirect{
							BUrl(fRequest.Url(), locationString), redirectToGet};
						if (!redirect.url.IsValid()) {
							throw BNetworkRequestError(__PRETTY_FUNCTION__,
								BNetworkRequestError::ProtocolError,
								"Redirect; invalid URL in the Location field");
						}

						// Notify of redirect
						SendMessage(UrlEvent::HttpRedirect, [&locationString](BMessage& msg) {
							msg.AddString(UrlEventData::HttpRedirectUrl, locationString);
						});
						throw redirect;
					}
					default:
						// ignore other status codes and continue regular processing
						SendMessage(UrlEvent::HttpStatus, [this](BMessage& msg) {
							msg.AddInt16(UrlEventData::HttpStatusCode, fStatus.code);
						});
						fResult->SetStatus(BHttpStatus{fStatus.code, std::move(fStatus.text)});
						break;
				}
			}

			// TODO: Parse received cookies

			// Move headers to the result and inform listener
			fResult->SetFields(std::move(fFields));
			SendMessage(UrlEvent::HttpFields);

			if (!fParser.HasContent()) {
				// Any requests with not content are finished
				fResult->SetBody();
				SendMessage(UrlEvent::RequestCompleted,
					[](BMessage& msg) { msg.AddBool(UrlEventData::Success, true); });
				fRequestStatus = ContentReceived;
				return true;
			}
			[[fallthrough]];
		}
		case HttpInputStreamState::Body:
		{
			size_t bytesWrittenToBody = 0;
				// The bytesWrittenToBody may differ from the bytes parsed from the buffer when
				// there is compression on the incoming stream.
			bytesRead = fParser.ParseBody(
				fBuffer,
				[this, &bytesWrittenToBody](const std::byte* buffer, size_t size) {
					size_t bytesWritten = fResult->WriteToBody(buffer, size);
					bytesWrittenToBody += bytesWritten;
					return bytesWritten;
				},
				readEnd);

			SendMessage(UrlEvent::DownloadProgress, [this, bytesRead](BMessage& msg) {
				msg.AddInt64(UrlEventData::NumBytes, bytesRead);
				if (fParser.BodyBytesTotal())
					msg.AddInt64(UrlEventData::TotalBytes, fParser.BodyBytesTotal().value());
			});

			if (bytesWrittenToBody > 0) {
				SendMessage(UrlEvent::BytesWritten, [bytesWrittenToBody](BMessage& msg) {
					msg.AddInt64(UrlEventData::NumBytes, bytesWrittenToBody);
				});
			}

			if (fParser.Complete()) {
				fResult->SetBody();
				SendMessage(UrlEvent::RequestCompleted,
					[](BMessage& msg) { msg.AddBool(UrlEventData::Success, true); });
				fRequestStatus = ContentReceived;
				return true;
			} else if (readEnd) {
				// the parsing of the body is not complete but we are at the end of the data
				throw BNetworkRequestError(__PRETTY_FUNCTION__, BNetworkRequestError::ProtocolError,
					"Unexpected end of data: more data was expected");
			}

			break;
		}
		default:
			throw BRuntimeError(__PRETTY_FUNCTION__, "Not reachable");
	}

	// There is more to receive
	return false;
}


/*!
	\brief Disconnect the socket. Does not validate if it actually succeeded.
*/
void
BHttpSession::Request::Disconnect() noexcept
{
	if (fSocket)
		fSocket->Disconnect();
}


// #pragma mark -- BHttpSession::Request (HTTP/2)


/*!
	\brief Whether TLS negotiated HTTP/2 through ALPN for the connection.
*/
bool
BHttpSession::Request::NegotiatedHttp2() const noexcept
{
#ifdef NGHTTP2_ENABLED
	auto secureSocket = dynamic_cast<BSecureSocket*>(fSocket.get());
	return secureSocket != nullptr && secureSocket->ALPNProtocol() == "h2";
#else
	return false;
#endif
}


/*!
	\brief The request header for HTTP/2: the pseudo-header fields (RFC 9113, section 8.3.1)
		and the fields of the HTTP/1.1 request, without the ones that are specific to an
		HTTP/1.1 connection (section 8.2.2), with lower case names.
*/
void
BHttpSession::Request::Http2Headers(std::vector<std::pair<BString, BString>>& headers) const
{
	BString header = fRequest.HeaderToString();
	int32 lineEnd = header.FindFirst("\r\n");
	if (lineEnd < 0)
		throw BRuntimeError(__PRETTY_FUNCTION__, "Invalid request header");

	// "METHOD target HTTP/1.1"
	BString requestLine;
	header.CopyInto(requestLine, 0, lineEnd);
	int32 firstSpace = requestLine.FindFirst(' ');
	int32 lastSpace = requestLine.FindLast(' ');
	if (firstSpace <= 0 || lastSpace <= firstSpace)
		throw BRuntimeError(__PRETTY_FUNCTION__, "Invalid request line");
	BString method, path;
	requestLine.CopyInto(method, 0, firstSpace);
	requestLine.CopyInto(path, firstSpace + 1, lastSpace - firstSpace - 1);

	std::vector<std::pair<BString, BString>> fields;
	BString authority;
	int32 position = lineEnd + 2;
	while (true) {
		lineEnd = header.FindFirst("\r\n", position);
		if (lineEnd < 0 || lineEnd == position)
			break;
		BString line;
		header.CopyInto(line, position, lineEnd - position);
		position = lineEnd + 2;

		int32 colon = line.FindFirst(':');
		if (colon <= 0)
			continue;
		BString name, value;
		line.CopyInto(name, 0, colon);
		line.CopyInto(value, colon + 1, line.Length() - colon - 1);
		name.ToLower();
		value.Trim();

		if (name == "host") {
			authority = value;
			continue;
		}
		if (name == "connection" || name == "keep-alive" || name == "proxy-connection"
			|| name == "transfer-encoding" || name == "upgrade"
			|| (name == "te" && value.ICompare("trailers") != 0)) {
			continue;
		}
		fields.emplace_back(name, value);
	}

	headers.clear();
	headers.emplace_back(":method", method);
	headers.emplace_back(":scheme", fRequest.Url().Protocol());
	headers.emplace_back(":authority", authority);
	headers.emplace_back(":path", path);
	headers.insert(headers.end(), fields.begin(), fields.end());
}


/*!
	\brief Read up to \a size bytes of the request body into \a buffer for a DATA frame.
		\a end is set when the whole body has been read.
*/
ssize_t
BHttpSession::Request::ReadRequestBody(uint8* buffer, size_t size, bool& end)
{
	auto body = fRequest.RequestBody();
	end = false;
	if (body == nullptr || body->input == nullptr) {
		end = true;
		return 0;
	}

	if (body->size) {
		off_t remaining = *body->size - fSerializer.BodyBytesTransferred();
		if (remaining <= 0) {
			end = true;
			return 0;
		}
		if ((off_t)size > remaining)
			size = remaining;
	}

	ssize_t bytesRead = body->input->Read(buffer, size);
	if (bytesRead < 0) {
		throw BNetworkRequestError(
			__PRETTY_FUNCTION__, BNetworkRequestError::SystemError, bytesRead);
	}
	if (bytesRead == 0) {
		if (body->size) {
			throw BNetworkRequestError(__PRETTY_FUNCTION__,
				BNetworkRequestError::SystemError, "The request body is shorter than its size");
		}
		end = true;
		return 0;
	}

	fSerializer.AddBodyBytesTransferred(bytesRead);
	ResetDeadline();
	SendMessage(UrlEvent::UploadProgress, [this](BMessage& msg) {
		msg.AddInt64(UrlEventData::NumBytes, fSerializer.BodyBytesTransferred());
		if (auto totalSize = fSerializer.BodyBytesTotal())
			msg.AddInt64(UrlEventData::TotalBytes, totalSize.value());
	});
	if (body->size && fSerializer.BodyBytesTransferred() == *body->size)
		end = true;
	return bytesRead;
}


/*!
	\brief Whether the request may be sent again on another connection, after it got no
		response on this one. If so, it is set up for that.

	\param notProcessed The server did not process the request: it said so (REFUSED_STREAM,
		or a GOAWAY that leaves the stream out), or the request was never sent. Otherwise
		only a request with an idempotent method is sent again.

	A request whose body was read, in part or as a whole, needs that body again from its
	start. If the body cannot be rewound, the request is not sent again.
*/
bool
BHttpSession::Request::PrepareRetry(bool notProcessed) noexcept
{
	if (!notProcessed) {
		const BHttpMethod& method = fRequest.Method();
		if (method != BHttpMethod::Get && method != BHttpMethod::Head
			&& method != BHttpMethod::Options && method != BHttpMethod::Trace
			&& method != BHttpMethod::Put && method != BHttpMethod::Delete) {
			return false;
		}
	}
	if (fRetries >= 2)
		return false;

	auto body = fRequest.RequestBody();
	if (body != nullptr && fSerializer.BodyBytesTransferred() > 0) {
		// (BHttpRequest::RewindBody() is true for a body that has no position)
		if (!body->startPosition || !fRequest.RewindBody())
			return false;
	}

	fRetries++;
	fSerializer = HttpSerializer();
	return true;
}


/*!
	\brief The request was sent as a stream on an HTTP/2 connection.
*/
void
BHttpSession::Request::Http2Started()
{
	if (fRequestStatus == InitialState)
		SendMessage(UrlEvent::ConnectionOpened);
		// For a request that opened the connection, OpenConnection() said so already
	if (auto body = fRequest.RequestBody())
		fSerializer.SetBodySize(body->size);
	fRequestStatus = RequestSent;
	ResetDeadline();
}


/*!
	\brief The response header arrived on the HTTP/2 stream.
*/
bool
BHttpSession::Request::Http2Response(int status, const BString& fields)
{
	if (status < 200 || status > 999) {
		throw BNetworkRequestError(__PRETTY_FUNCTION__, BNetworkRequestError::ProtocolError,
			"Invalid :status in the HTTP/2 response");
	}
	BString header;
	header.SetToFormat("HTTP/1.1 %03d \r\n", status);
	header << fields << "\r\n";
	return _Http2Feed(header.String(), header.Length(), false);
}


bool
BHttpSession::Request::Http2Data(const uint8* data, size_t size)
{
	return _Http2Feed(data, size, false);
}


/*!
	\brief The server ended the HTTP/2 stream.
*/
bool
BHttpSession::Request::Http2End()
{
	return _Http2Feed(nullptr, 0, true);
}


bool
BHttpSession::Request::_Http2Feed(const void* data, size_t size, bool readEnd)
{
	// The stream made progress
	ResetDeadline();

	auto bytes = static_cast<const uint8*>(data);
	size_t offset = 0;
	do {
		size_t appended = fBuffer.Append(bytes + offset, size - offset);
		offset += appended;
		bool end = readEnd && offset == size;
		if (_Parse(appended, end))
			return true;
		if (appended == 0 && offset < size) {
			// The parser could not use anything from a full buffer. A status or field line can
			// only be parsed once it is all in the buffer: make room for a longer one, up to
			// kMaxHeaderLineSize, as ReceiveResult() does.
			if ((fParser.State() == HttpInputStreamState::StatusLine
					|| fParser.State() == HttpInputStreamState::Fields)
				&& fBuffer.Capacity() < static_cast<size_t>(kMaxHeaderLineSize)) {
				fBuffer.Reserve(std::min(fBuffer.Capacity() * 2,
					static_cast<size_t>(kMaxHeaderLineSize)));
				continue;
			}
			throw BNetworkRequestError(__PRETTY_FUNCTION__, BNetworkRequestError::ProtocolError,
				"Response header too large");
		}
		if (end)
			break;
	} while (offset < size);
	return false;
}


/*!
	\brief Give up the socket without closing it, because something else closed it already.

	The descriptor number may belong to another file by now. The destructor of BSocket would
	close that one, so the object is leaked on purpose.
*/
void
BHttpSession::Request::AbandonSocket() noexcept
{
	fSocket.release();
}


/*!
	\brief Start the inactivity timeout again from now.

	The request's Timeout() is the longest it may go without being able to
	send or receive anything. An infinite or non-positive timeout means no
	limit.
*/
void
BHttpSession::Request::ResetDeadline() noexcept
{
	bigtime_t timeout = fRequest.Timeout();
	bigtime_t now = system_time();
	if (timeout <= 0 || timeout >= B_INFINITE_TIMEOUT - now)
		fDeadline = B_INFINITE_TIMEOUT;
	else
		fDeadline = now + timeout;
}


/*!
	\brief Send a message to the observer, if one is present

	\param what The code of the message to be sent
	\param dataFunc Optional function that adds additional data to the message.
*/
void
BHttpSession::Request::SendMessage(uint32 what, std::function<void(BMessage&)> dataFunc) const
{
	if (fObserver.IsValid()) {
		BMessage msg(what);
		msg.AddInt32(UrlEventData::Id, fResult->id);
		if (dataFunc)
			dataFunc(msg);
		fObserver.SendMessage(&msg);
	}
}


// #pragma mark -- Message constants


namespace BPrivate::Network::UrlEventData {
const char* HttpStatusCode = "url:httpstatuscode";
const char* SSLCertificate = "url:sslcertificate";
const char* SSLMessage = "url:sslmessage";
const char* HttpRedirectUrl = "url:httpredirecturl";
} // namespace BPrivate::Network::UrlEventData
