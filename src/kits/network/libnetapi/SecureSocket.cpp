/*
 * Copyright 2013-2016 Haiku, Inc.
 * Copyright 2011-2015, Axel Dörfler, axeld@pinc-software.de.
 * Copyright 2016, Rene Gollent, rene@gollent.com.
 * Copyright 2010, Clemens Zeidler <haiku@clemens-zeidler.de>
 * Distributed under the terms of the MIT License.
 */


#include <SecureSocket.h>

#ifdef OPENSSL_ENABLED
#	include <openssl/ssl.h>
#	include <openssl/ssl3.h> // for TRACE_SESSION_KEY only
#	include <openssl/err.h>
#	include <openssl/x509v3.h>
#endif

#include <arpa/inet.h>
#include <pthread.h>
#include <string.h>

#include <map>

#include <Certificate.h>
#include <FindDirectory.h>
#include <Path.h>

#include <AutoDeleter.h>
#include <AutoLocker.h>
#include <Locker.h>
#include <String.h>

#include "CertificatePrivate.h"


//#define TRACE_SOCKET
#ifdef TRACE_SOCKET
#	define TRACE(x...) printf(x)
#else
#	define TRACE(x...) ;
#endif

//#define TRACE_SESSION_KEY


#ifdef OPENSSL_ENABLED

#ifdef TRACE_SESSION_KEY

// print client random id and master key in NSS keylog format
// as session ID is not enough.
int SSL_SESSION_print_client_random(BIO *bp, const SSL *ssl)
{
	const SSL_SESSION *x = SSL_get_session(ssl);
	size_t i;

	if (x == NULL)
		goto err;
	if (x->session_id_length == 0 || x->master_key_length == 0)
		goto err;

	if (BIO_puts(bp, "CLIENT_RANDOM ") <= 0)
		goto err;

	for (i = 0; i < sizeof(ssl->s3->client_random); i++) {
		if (BIO_printf(bp, "%02X", ssl->s3->client_random[i]) <= 0)
			goto err;
	}
	if (BIO_puts(bp, " ") <= 0)
		goto err;
	for (i = 0; i < (size_t)x->master_key_length; i++) {
		if (BIO_printf(bp, "%02X", x->master_key[i]) <= 0)
			goto err;
	}
	if (BIO_puts(bp, "\n") <= 0)
		goto err;

	return (1);
err:
	return (0);
}


#endif /* TRACE_SESSION_KEY */

class BSecureSocket::Private {
public:
								Private();
								~Private();

			status_t			InitCheck();
			status_t			ErrorCode(int returnValue);
			status_t			HandshakeErrorCode(int returnValue);

	static	SSL_CTX*			Context();
	static	int					VerifyCallback(int ok, X509_STORE_CTX* ctx);

			void				ResumeSession();
			void				KeepSession();
	static	int					NewSessionCallback(SSL* ssl,
									SSL_SESSION* session);

private:
	static	void				_CreateContext();
	static	void				_StoreSession(const BString& key,
									SSL_SESSION* session);

public:
			SSL*				fSSL;
			BIO*				fBIO;
			BString				fALPNProtocols;
				// ALPN protocol list in wire format
			BString				fSessionKey;
				// "name port" of the peer, or empty if sessions are not kept
	static	int					sDataIndex;

private:
	static	SSL_CTX*			sContext;
		// FIXME When do we SSL_CTX_free it?
	static	pthread_once_t		sInitOnce;

	typedef std::map<BString, SSL_SESSION*> SessionMap;
	static	BLocker				sSessionLock;
	static	SessionMap*			sSessions;
#ifdef TRACE_SESSION_KEY
public:
	static	BIO*				sKeyLogBIO;
#endif

};


/* static */ SSL_CTX* BSecureSocket::Private::sContext = NULL;
/* static */ int BSecureSocket::Private::sDataIndex;
/* static */ pthread_once_t BSecureSocket::Private::sInitOnce
	= PTHREAD_ONCE_INIT;
/* static */ BLocker BSecureSocket::Private::sSessionLock(
	"secure socket sessions");
/* static */ BSecureSocket::Private::SessionMap*
	BSecureSocket::Private::sSessions = NULL;

// Client sessions kept for resumption. This bounds the memory used; when it
// is full, the oldest entry in key order goes, which is good enough for the
// handful of servers a process talks to.
static const size_t kMaxKeptSessions = 64;
#ifdef TRACE_SESSION_KEY
/* static */ BIO* BSecureSocket::Private::sKeyLogBIO = NULL;
#endif


BSecureSocket::Private::Private()
	:
	fSSL(NULL),
	fBIO(BIO_new(BIO_s_socket()))
{
}


BSecureSocket::Private::~Private()
{
	// SSL_free also frees the underlying BIO.
	if (fSSL != NULL)
		SSL_free(fSSL);
	else {
		// The SSL session was never created (Connect() was not called or
		// failed). We must free the BIO we created in the constructor.
		BIO_free(fBIO);
	}
}


status_t
BSecureSocket::Private::InitCheck()
{
	if (fBIO == NULL)
		return B_NO_MEMORY;
	return B_OK;
}


status_t
BSecureSocket::Private::ErrorCode(int returnValue)
{
	int error = SSL_get_error(fSSL, returnValue);
	unsigned long queued = ERR_peek_last_error();
	ERR_clear_error();

	switch (error) {
		case SSL_ERROR_NONE:
			// Shouldn't happen...
			return B_NO_ERROR;
		case SSL_ERROR_ZERO_RETURN:
			// The peer closed the TLS connection cleanly (close_notify).
			return 0;
		case SSL_ERROR_WANT_READ:
		case SSL_ERROR_WANT_WRITE:
			// The socket blocks with a timeout; nothing arrived (or could be
			// sent) in time.
			return B_WOULD_BLOCK;
		case SSL_ERROR_SYSCALL:
			if (errno != 0)
				return errno;
			// The peer closed the socket without telling us why.
			return ECONNRESET;
		case SSL_ERROR_SSL:
#ifdef SSL_R_UNEXPECTED_EOF_WHILE_READING
			if (ERR_GET_LIB(queued) == ERR_LIB_SSL
				&& ERR_GET_REASON(queued) == SSL_R_UNEXPECTED_EOF_WHILE_READING) {
				// The peer closed the socket without close_notify; the data
				// may have been cut short. Callers that know the length (as
				// HTTP does) can tell, others must not take this for an end.
				return ECONNRESET;
			}
#endif
			TRACE("SSL error: %s\n", ERR_error_string(queued, NULL));
			return B_BAD_DATA;
		default:
			TRACE("SSL error %d\n", error);
			return B_ERROR;
	}
}


/*!	Error code for a failed SSL_connect() or SSL_accept(). A certificate
	that could not be verified gives B_NOT_ALLOWED, as before; a server that
	only speaks protocol versions or ciphers we refuse gives B_NOT_SUPPORTED.
*/
status_t
BSecureSocket::Private::HandshakeErrorCode(int returnValue)
{
	int error = SSL_get_error(fSSL, returnValue);
	if (error != SSL_ERROR_SSL)
		return ErrorCode(returnValue);

	unsigned long queued = ERR_peek_last_error();
	if (SSL_get_verify_result(fSSL) != X509_V_OK) {
		ERR_clear_error();
		return B_NOT_ALLOWED;
	}

	if (ERR_GET_LIB(queued) == ERR_LIB_SSL) {
		switch (ERR_GET_REASON(queued)) {
			case SSL_R_UNSUPPORTED_PROTOCOL:
			case SSL_R_TLSV1_ALERT_PROTOCOL_VERSION:
			case SSL_R_NO_PROTOCOLS_AVAILABLE:
			case SSL_R_WRONG_SSL_VERSION:
			case SSL_R_NO_SHARED_CIPHER:
			case SSL_R_NO_CIPHERS_AVAILABLE:
			case SSL_R_SSLV3_ALERT_HANDSHAKE_FAILURE:
			case SSL_R_TLSV1_ALERT_INSUFFICIENT_SECURITY:
				ERR_clear_error();
				return B_NOT_SUPPORTED;
		}
	}

	TRACE("TLS handshake failed: %s\n", ERR_error_string(queued, NULL));
	ERR_clear_error();
	return B_NOT_ALLOWED;
}


/* static */ SSL_CTX*
BSecureSocket::Private::Context()
{
	// We use lazy initialisation here, because reading certificates from disk
	// and parsing them is a relatively long operation and uses some memory.
	// We don't want programs that don't use SSL to waste resources with that.
	pthread_once(&sInitOnce, _CreateContext);

	return sContext;
}


/*!	This is called each time a certificate verification occurs. It allows us to
	catch failures and report them.
*/
/* static */ int
BSecureSocket::Private::VerifyCallback(int ok, X509_STORE_CTX* ctx)
{
	// OpenSSL already checked the certificate again the certificate store for
	// us, and tells the result of that in the ok parameter.

	// If the verification succeeded, no need for any further checks. Let's
	// proceed with the connection.
	if (ok)
		return ok;

	// The certificate verification failed. Signal this to the BSecureSocket.

	// First of all, get the affected BSecureSocket
	SSL* ssl = (SSL*)X509_STORE_CTX_get_ex_data(ctx,
		SSL_get_ex_data_X509_STORE_CTX_idx());
	BSecureSocket* socket = (BSecureSocket*)SSL_get_ex_data(ssl, sDataIndex);

	// Get the certificate that we could not validate (this may not be the one
	// we got from the server, but something higher up in the certificate
	// chain)
	X509* x509 = X509_STORE_CTX_get_current_cert(ctx);
	BCertificate::Private* certificate
		= new(std::nothrow) BCertificate::Private(x509);

	if (certificate == NULL)
		return 0;

	int error = X509_STORE_CTX_get_error(ctx);
	const char* message = X509_verify_cert_error_string(error);

	// Let the BSecureSocket (or subclass) decide if we should continue anyway.
	BCertificate failedCertificate(certificate);
	return socket->CertificateVerificationFailed(failedCertificate, message);
}


#if TRACE_SSL
static void apps_ssl_info_callback(const SSL *s, int where, int ret)
{
	const char *str;
	int w;

	w=where& ~SSL_ST_MASK;

	if (w & SSL_ST_CONNECT)
		str="SSL_connect";
	else if (w & SSL_ST_ACCEPT)
		str="SSL_accept";
	else
		str="undefined";

	if (where & SSL_CB_LOOP) {
		fprintf(stderr, "%s:%s\n", str, SSL_state_string_long(s));
	} else if (where & SSL_CB_ALERT) {
		str = (where & SSL_CB_READ) ? "read" : "write";
		fprintf(stderr, "SSL3 alert %s:%s:%s\n",
				str,
				SSL_alert_type_string_long(ret),
				SSL_alert_desc_string_long(ret));
	} else if (where & SSL_CB_EXIT) {
		if (ret == 0)
			fprintf(stderr, "%s:failed in %s\n",
					str, SSL_state_string_long(s));
		else if (ret < 0) {
			fprintf(stderr, "%s:error in %s\n",
					str, SSL_state_string_long(s));
		}
	}
}


#endif


/* static */ void
BSecureSocket::Private::_CreateContext()
{
	X509_VERIFY_PARAM* verifyParam = NULL;
#ifdef TRACE_SESSION_KEY
	FILE *keylog = NULL;
	const char *logpath = NULL;
#endif

	// Use TLS-only version negotiation and require at least TLS 1.2. TLS 1.0
	// and 1.1 are obsolete and must not be enabled merely because the runtime
	// OpenSSL defaults still allow them.
	sContext = SSL_CTX_new(TLS_method());
	if (sContext == NULL)
		return;

	if (SSL_CTX_set_min_proto_version(sContext, TLS1_2_VERSION) != 1)
		goto fail;

#if TRACE_SSL
	// For debugging purposes: get all SSL messages to the standard error.
	SSL_CTX_set_info_callback(sContext, apps_ssl_info_callback);
#endif

	// Disable legacy protocols. They have known vulnerabilities.
	SSL_CTX_set_options(sContext, SSL_OP_NO_SSLv2 | SSL_OP_NO_SSLv3);

	// Disable SSL/TLS compression to prevent the CRIME attack.
	SSL_CTX_set_options(sContext, SSL_OP_NO_COMPRESSION);

	// Don't bother us with ERROR_WANT_READ.
	SSL_CTX_set_mode(sContext, SSL_MODE_AUTO_RETRY);

	// Keep client sessions ourselves (keyed by host name and port, see
	// ResumeSession()), so that the next connection to the same server can
	// skip the full handshake. OpenSSL's internal cache is for servers.
	SSL_CTX_set_session_cache_mode(sContext,
		SSL_SESS_CACHE_CLIENT | SSL_SESS_CACHE_NO_INTERNAL_STORE);
	SSL_CTX_sess_set_new_cb(sContext, NewSessionCallback);

	// Setup cipher suites.
	// Only accept reasonably secure ones ("HIGH") and disable some known
	// broken stuff (https://wiki.openssl.org/index.php/SSL/TLS_Client)
	if (SSL_CTX_set_cipher_list(sContext, "HIGH:!aNULL:!PSK:!SRP:!MD5:!RC4") != 1)
		goto fail;

	// Setup certificate verification
	if (SSL_CTX_set_default_verify_paths(sContext) != 1)
		goto fail;

	// Setup certificate callback
	// OpenSSL defaults to SSL_VERIFY_NONE, which will trust any certificate
	// regardless of the callback result. SSL_VERIFY_PEER respects the callback
	// result.
	SSL_CTX_set_verify(sContext, SSL_VERIFY_PEER, VerifyCallback);

	// OpenSSL 1.0.2 and later: use the alternate "trusted first" algorithm to
	// validate certificate chains. This makes the validation stop as soon as a
	// recognized certificate is found in the chain, instead of validating the
	// whole chain, then seeing if the root certificate is known.
#ifdef X509_V_FLAG_TRUSTED_FIRST
	verifyParam = SSL_CTX_get0_param(sContext);
	if (verifyParam == NULL
		|| X509_VERIFY_PARAM_set_flags(verifyParam, X509_V_FLAG_TRUSTED_FIRST) != 1) {
		goto fail;
	}
#endif

	// Get an unique index number for storing application data in SSL
	// structs. We will store a pointer to the BSecureSocket class there.
	sDataIndex = SSL_get_ex_new_index(0, NULL, NULL, NULL, NULL);
	if (sDataIndex < 0)
		goto fail;

#ifdef TRACE_SESSION_KEY
	logpath = getenv("SSLKEYLOGFILE");
	if (logpath)
		keylog = fopen(logpath, "w+");
	if (keylog) {
		fprintf(keylog, "# Key Log File generated by Haiku Network Kit\n");
		sKeyLogBIO = BIO_new_fp(keylog, BIO_NOCLOSE);
	}
#endif
	return;

fail:
	SSL_CTX_free(sContext);
	sContext = NULL;
}


/*!	Called by OpenSSL when the server hands out a session (for TLS 1.3 a
	ticket, possibly well after the handshake). Only sessions to a peer whose
	certificate verified are kept: a session resumed later is not verified
	again, so one accepted through CertificateVerificationFailed() must not
	skip the next check.
*/
/* static */ int
BSecureSocket::Private::NewSessionCallback(SSL* ssl, SSL_SESSION* session)
{
	BSecureSocket* socket = (BSecureSocket*)SSL_get_ex_data(ssl, sDataIndex);
	TRACE("new session for \"%s\", verify result %ld\n",
		socket != NULL ? socket->fPrivate->fSessionKey.String() : "?",
		SSL_get_verify_result(ssl));
	if (socket == NULL || socket->fPrivate == NULL
		|| socket->fPrivate->fSessionKey.IsEmpty()
		|| SSL_get_verify_result(ssl) != X509_V_OK) {
		return 0;
	}

	_StoreSession(socket->fPrivate->fSessionKey, session);
	return 1;
		// We took the reference OpenSSL passed us.
}


/* static */ void
BSecureSocket::Private::_StoreSession(const BString& key,
	SSL_SESSION* session)
{
	AutoLocker<BLocker> locker(sSessionLock);
	if (sSessions == NULL) {
		sSessions = new(std::nothrow) SessionMap;
		if (sSessions == NULL) {
			SSL_SESSION_free(session);
			return;
		}
	}

	SessionMap::iterator found = sSessions->find(key);
	if (found != sSessions->end()) {
		SSL_SESSION_free(found->second);
		found->second = session;
		return;
	}

	if (sSessions->size() >= kMaxKeptSessions) {
		SSL_SESSION_free(sSessions->begin()->second);
		sSessions->erase(sSessions->begin());
	}

	try {
		sSessions->insert(std::make_pair(key, session));
	} catch (...) {
		SSL_SESSION_free(session);
	}
}


/*!	Offers the session kept for this peer, if any, to the server. The session
	is taken out of the cache: TLS 1.3 tickets should be used only once
	(RFC 8446, appendix C.4), and the server sends new ones.
*/
void
BSecureSocket::Private::ResumeSession()
{
	if (fSessionKey.IsEmpty())
		return;

	SSL_SESSION* session = NULL;
	{
		AutoLocker<BLocker> locker(sSessionLock);
		if (sSessions == NULL)
			return;
		SessionMap::iterator found = sSessions->find(fSessionKey);
		if (found == sSessions->end())
			return;
		session = found->second;
		sSessions->erase(found);
	}

	TRACE("offering session for \"%s\", resumable %d\n",
		fSessionKey.String(), SSL_SESSION_is_resumable(session));
	if (SSL_SESSION_is_resumable(session))
		SSL_set_session(fSSL, session);
	SSL_SESSION_free(session);
}


/*!	After a handshake: a resumed TLS 1.2 session gets no new session from the
	server, so put the one we used back for the next connection.
*/
void
BSecureSocket::Private::KeepSession()
{
	if (fSessionKey.IsEmpty() || !SSL_session_reused(fSSL)
		|| SSL_version(fSSL) >= TLS1_3_VERSION
		|| SSL_get_verify_result(fSSL) != X509_V_OK) {
		return;
	}

	SSL_SESSION* session = SSL_get1_session(fSSL);
	if (session != NULL)
		_StoreSession(fSessionKey, session);
}


/*!	Whether \a host is an IPv4 or IPv6 address literal (IPv6 possibly in
	brackets). The bare address is put into \a address.
*/
static bool
is_address_literal(const char* host, BString& address)
{
	address = host;
	if (address.StartsWith("[") && address.EndsWith("]"))
		address.Remove(0, 1).Truncate(address.Length() - 1);

	unsigned char buffer[sizeof(struct in6_addr)];
	return inet_pton(AF_INET, address.String(), buffer) == 1
		|| inet_pton(AF_INET6, address.String(), buffer) == 1;
}


// # pragma mark - BSecureSocket


BSecureSocket::BSecureSocket()
	:
	fPrivate(new(std::nothrow) BSecureSocket::Private())
{
	fInitStatus = fPrivate != NULL ? fPrivate->InitCheck() : B_NO_MEMORY;
}


BSecureSocket::BSecureSocket(const BNetworkAddress& peer, bigtime_t timeout)
	:
	fPrivate(new(std::nothrow) BSecureSocket::Private())
{
	fInitStatus = fPrivate != NULL ? fPrivate->InitCheck() : B_NO_MEMORY;
	Connect(peer, timeout);
}


BSecureSocket::BSecureSocket(const BSecureSocket& other)
	:
	BSocket(other),
	fPrivate(new(std::nothrow) BSecureSocket::Private())
{
	// A TLS session cannot be shared or duplicated, so the copy gets its
	// own SSL state and starts out disconnected; Connect() it to use it.
	BSocket::Disconnect();
	fInitStatus = fPrivate != NULL ? fPrivate->InitCheck() : B_NO_MEMORY;
}


BSecureSocket::~BSecureSocket()
{
	// Close the TLS session properly: OpenSSL does not resume sessions of
	// connections that were dropped without close_notify, and the base class
	// destructor can no longer reach our Disconnect().
	Disconnect();
	delete fPrivate;
}


status_t
BSecureSocket::Accept(BAbstractSocket*& _socket)
{
	int fd = -1;
	BNetworkAddress peer;
	status_t error = AcceptNext(fd, peer);
	if (error != B_OK)
		return error;
	BSecureSocket* socket = new(std::nothrow) BSecureSocket();
	ObjectDeleter<BSecureSocket> socketDeleter(socket);
	if (socket == NULL || socket->InitCheck() != B_OK) {
		close(fd);
		return B_NO_MEMORY;
	}

	socket->_SetTo(fd, fLocal, peer);
	error = socket->_SetupAccept();
	if (error != B_OK)
		return error;

	_socket = socket;
	socketDeleter.Detach();

	return B_OK;
}


status_t
BSecureSocket::Connect(const BNetworkAddress& peer, bigtime_t timeout)
{
	status_t status = InitCheck();
	if (status != B_OK)
		return status;

	status = BSocket::Connect(peer, timeout);
	if (status != B_OK)
		return status;

	return _SetupConnect(peer.HostName().String());
}


void
BSecureSocket::Disconnect()
{
	if (IsConnected()) {
		if (fPrivate->fSSL != NULL)
			SSL_shutdown(fPrivate->fSSL);

		BSocket::Disconnect();
	}
}


status_t
BSecureSocket::WaitForReadable(bigtime_t timeout) const
{
	if (fInitStatus != B_OK)
		return fInitStatus;
	if (!IsConnected())
		return B_ERROR;

	if (SSL_pending(fPrivate->fSSL) > 0)
		return B_OK;

	return BSocket::WaitForReadable(timeout);
}


status_t
BSecureSocket::InitCheck()
{
	if (fPrivate == NULL)
		return B_NO_MEMORY;

	status_t state = fPrivate->InitCheck();
	return state;
}


bool
BSecureSocket::CertificateVerificationFailed(BCertificate&, const char*)
{
	return false;
}


/*!	Sets the protocols offered through ALPN (RFC 7301), in order of
	preference. Takes effect on the next Connect(). A \a count of 0 offers
	none.
*/
status_t
BSecureSocket::SetALPNProtocols(const char* const* protocols, int32 count)
{
	if (fPrivate == NULL)
		return B_NO_MEMORY;
	if (count < 0 || (count > 0 && protocols == NULL))
		return B_BAD_VALUE;

	BString wire;
	for (int32 i = 0; i < count; i++) {
		size_t length = protocols[i] != NULL ? strlen(protocols[i]) : 0;
		if (length == 0 || length > 255)
			return B_BAD_VALUE;
		wire.Append((char)length, 1);
		wire.Append(protocols[i], length);
	}
	if (wire.Length() > 65535)
		return B_BAD_VALUE;

	fPrivate->fALPNProtocols = wire;
	return B_OK;
}


/*!	The protocol the server selected through ALPN, or an empty string if it
	selected none (or did not support ALPN).
*/
BString
BSecureSocket::ALPNProtocol() const
{
	if (fPrivate == NULL || fPrivate->fSSL == NULL || !IsConnected())
		return BString();

	const unsigned char* data = NULL;
	unsigned int length = 0;
	SSL_get0_alpn_selected(fPrivate->fSSL, &data, &length);
	return BString((const char*)data, length);
}


/*!	The negotiated protocol version, for example "TLSv1.3". */
BString
BSecureSocket::ProtocolVersion() const
{
	if (fPrivate == NULL || fPrivate->fSSL == NULL || !IsConnected())
		return BString();

	return BString(SSL_get_version(fPrivate->fSSL));
}


/*!	Whether the connection resumed an earlier TLS session. */
bool
BSecureSocket::IsSessionResumed() const
{
	if (fPrivate == NULL || fPrivate->fSSL == NULL || !IsConnected())
		return false;

	return SSL_session_reused(fPrivate->fSSL) == 1;
}


//	#pragma mark - BDataIO implementation


ssize_t
BSecureSocket::Read(void* buffer, size_t size)
{
	if (!IsConnected())
		return B_ERROR;

	int bytesRead;
	int retry;
	do {
		ERR_clear_error();
		bytesRead = SSL_read(fPrivate->fSSL, buffer, size);
		if (bytesRead > 0)
			return bytesRead;

		if (errno != EINTR) {
			// Don't retry in cases of "no data available" for non-blocking
			// sockets.
			int error = SSL_get_error(fPrivate->fSSL, bytesRead);
			if (error == SSL_ERROR_WANT_READ || error == SSL_ERROR_WANT_WRITE)
				return B_WOULD_BLOCK;
		}

		// See if the error was retryable. We may have been interrupted by
		// a signal, in which case we will retry. But it is also possible that
		// another error has occurred which is not retryable. openssl will
		// decide for us here.
		retry = BIO_should_retry(SSL_get_rbio(fPrivate->fSSL));
	} while (retry != 0);

	return fPrivate->ErrorCode(bytesRead);
}


ssize_t
BSecureSocket::Write(const void* buffer, size_t size)
{
	if (!IsConnected())
		return B_ERROR;

	if (size == 0)
		return 0;

	int bytesWritten;
	int retry;
	do {
		ERR_clear_error();
		bytesWritten = SSL_write(fPrivate->fSSL, buffer, size);
		if (bytesWritten > 0)
			return bytesWritten;

		if (errno != EINTR) {
			// Don't retry in cases of "no buffer space available" for
			// non-blocking sockets.
			int error = SSL_get_error(fPrivate->fSSL, bytesWritten);
			if (error == SSL_ERROR_WANT_READ || error == SSL_ERROR_WANT_WRITE)
				return B_WOULD_BLOCK;
		}

		// See if the error was retryable. We may have been interrupted by
		// a signal, in which case we will retry. But it is also possible that
		// another error has occurred which is not retryable. openssl will
		// decide for us here.
		retry = BIO_should_retry(SSL_get_wbio(fPrivate->fSSL));
	} while (retry != 0);

	return fPrivate->ErrorCode(bytesWritten);
}


status_t
BSecureSocket::_SetupCommon(const char* host)
{
	// Do this only after BSocket::Connect has checked wether we're already
	// connected. We don't want to kill an existing SSL session, as that would
	// likely crash the protocol loop for it.
	if (fPrivate->fSSL != NULL) {
		// SSL_free() also frees the BIO given to SSL_set_bio(): a new
		// connection needs a new one.
		SSL_free(fPrivate->fSSL);
		fPrivate->fSSL = NULL;
		fPrivate->fBIO = NULL;
	}
	if (fPrivate->fBIO == NULL) {
		fPrivate->fBIO = BIO_new(BIO_s_socket());
		if (fPrivate->fBIO == NULL) {
			BSocket::Disconnect();
			return B_NO_MEMORY;
		}
	}

	SSL_CTX* context = BSecureSocket::Private::Context();
	if (context == NULL) {
		BSocket::Disconnect();
		return B_NO_MEMORY;
	}

	fPrivate->fSSL = SSL_new(context);
	if (fPrivate->fSSL == NULL) {
		BSocket::Disconnect();
		return B_NO_MEMORY;
	}

	BIO_set_fd(fPrivate->fBIO, fSocket, BIO_NOCLOSE);
	SSL_set_bio(fPrivate->fSSL, fPrivate->fBIO, fPrivate->fBIO);
	BIO_set_nbio(fPrivate->fBIO, 0);

	SSL_set_ex_data(fPrivate->fSSL, Private::sDataIndex, this);
	fPrivate->fSessionKey = "";

	if (host != NULL && host[0] != '\0') {
		// Check the certificate against the name we connected to. An address
		// literal is checked against the certificate's IP addresses, and is
		// not sent as server name (RFC 6066, section 3).
		X509_VERIFY_PARAM* param = SSL_get0_param(fPrivate->fSSL);
		BString address;
		bool ok;
		if (is_address_literal(host, address))
			ok = X509_VERIFY_PARAM_set1_ip_asc(param, address.String()) == 1;
		else {
			X509_VERIFY_PARAM_set_hostflags(param,
				X509_CHECK_FLAG_NO_PARTIAL_WILDCARDS);
			ok = SSL_set_tlsext_host_name(fPrivate->fSSL, host) == 1
				&& X509_VERIFY_PARAM_set1_host(param, host, 0) == 1;
		}

		if (ok && !fPrivate->fALPNProtocols.IsEmpty()) {
			ok = SSL_set_alpn_protos(fPrivate->fSSL,
				(const unsigned char*)fPrivate->fALPNProtocols.String(),
				fPrivate->fALPNProtocols.Length()) == 0;
		}

		if (!ok) {
			SSL_free(fPrivate->fSSL);
			fPrivate->fSSL = NULL;
			// SSL_free() also released the BIO passed to SSL_set_bio(). Clear
			// our pointer so the destructor does not free it a second time.
			fPrivate->fBIO = NULL;
			BSocket::Disconnect();
			return B_ERROR;
		}
	}

	return B_OK;
}


status_t
BSecureSocket::_SetupConnect(const char* host)
{
	// Without a host name (an address made from a sockaddr, for example),
	// the certificate must match the address we are connected to. Not
	// checking it at all would accept any trusted certificate.
	BString peerAddress;
	if (host == NULL || host[0] == '\0') {
		peerAddress = fPeer.ToString(false);
		if (peerAddress.IsEmpty()) {
			BSocket::Disconnect();
			return B_BAD_VALUE;
		}
		host = peerAddress.String();
	}

	status_t error = _SetupCommon(host);
	if (error != B_OK)
		return error;

	fPrivate->fSessionKey.SetToFormat("%s %u", host, fPeer.Port());
	fPrivate->ResumeSession();

	int result;
	while (true) {
		ERR_clear_error();
		result = SSL_connect(fPrivate->fSSL);
		if (result > 0)
			break;

		// The socket blocks, with the timeout set with SetTimeout() (or
		// passed to Connect()). SSL wants to read or write again when the
		// timeout passed without the server sending (or taking) anything, or
		// when a signal interrupted the wait. Only the latter is worth
		// another try: retrying a timeout would wait for a stalled server
		// forever.
		int sslError = SSL_get_error(fPrivate->fSSL, result);
		if ((sslError == SSL_ERROR_WANT_READ || sslError == SSL_ERROR_WANT_WRITE
				|| sslError == SSL_ERROR_SYSCALL)
			&& errno == EINTR) {
			continue;
		}

		if (sslError == SSL_ERROR_WANT_READ
			|| sslError == SSL_ERROR_WANT_WRITE) {
			TRACE("SSLConnection timed out while connecting\n");
			BSocket::Disconnect();
			return B_TIMED_OUT;
		}
		break;
	}

	if (result <= 0) {
		TRACE("SSLConnection can't connect\n");
		status_t status = fPrivate->HandshakeErrorCode(result);
		BSocket::Disconnect();
		return status;
	}

	fPrivate->KeepSession();

#ifdef TRACE_SESSION_KEY
	fprintf(stderr, "SSL SESSION INFO:\n");
	//SSL_SESSION_print_fp(stderr, SSL_get_session(fPrivate->fSSL));
	SSL_SESSION_print_keylog(fPrivate->sKeyLogBIO, SSL_get_session(fPrivate->fSSL));
	SSL_SESSION_print_client_random(fPrivate->sKeyLogBIO, fPrivate->fSSL);
	fprintf(stderr, "\n");
#endif

	return B_OK;
}


status_t
BSecureSocket::_SetupAccept()
{
	status_t error = _SetupCommon();
	if (error != B_OK)
		return error;

	ERR_clear_error();
	int returnValue = SSL_accept(fPrivate->fSSL);
	if (returnValue <= 0) {
		TRACE("SSLConnection can't accept\n");
		status_t status = fPrivate->HandshakeErrorCode(returnValue);
		BSocket::Disconnect();
		return status;
	}

	return B_OK;
}


#else	// OPENSSL_ENABLED


// #pragma mark - No-SSL stubs


BSecureSocket::BSecureSocket()
{
}


BSecureSocket::BSecureSocket(const BNetworkAddress& peer, bigtime_t timeout)
{
	fInitStatus = B_UNSUPPORTED;
}


BSecureSocket::BSecureSocket(const BSecureSocket& other)
	:
	BSocket(other)
{
}


BSecureSocket::~BSecureSocket()
{
}


bool
BSecureSocket::CertificateVerificationFailed(BCertificate& certificate, const char*)
{
	(void)certificate;
	return false;
}


status_t
BSecureSocket::SetALPNProtocols(const char* const* protocols, int32 count)
{
	return B_UNSUPPORTED;
}


BString
BSecureSocket::ALPNProtocol() const
{
	return BString();
}


BString
BSecureSocket::ProtocolVersion() const
{
	return BString();
}


bool
BSecureSocket::IsSessionResumed() const
{
	return false;
}


status_t
BSecureSocket::Accept(BAbstractSocket*& _socket)
{
	return B_UNSUPPORTED;
}


status_t
BSecureSocket::Connect(const BNetworkAddress& peer, bigtime_t timeout)
{
	return fInitStatus = B_UNSUPPORTED;
}


void
BSecureSocket::Disconnect()
{
}


status_t
BSecureSocket::WaitForReadable(bigtime_t timeout) const
{
	return B_UNSUPPORTED;
}


//	#pragma mark - BDataIO implementation


ssize_t
BSecureSocket::Read(void* buffer, size_t size)
{
	return B_UNSUPPORTED;
}


ssize_t
BSecureSocket::Write(const void* buffer, size_t size)
{
	return B_UNSUPPORTED;
}


status_t
BSecureSocket::InitCheck()
{
	return B_UNSUPPORTED;
}


status_t
BSecureSocket::_SetupCommon(const char* host)
{
	return B_UNSUPPORTED;
}


status_t
BSecureSocket::_SetupConnect(const char* host)
{
	return B_UNSUPPORTED;
}


status_t
BSecureSocket::_SetupAccept()
{
	return B_UNSUPPORTED;
}


#endif	// !OPENSSL_ENABLED
