/*
 * Copyright 2026, Errata contributors.
 * SPDX-License-Identifier: MIT
 */

/*!	What BHttpSession sends again after an HTTP/2 connection failed or a
	stream was refused, against a server in this program that counts what it
	received.

	A connection that goes away says nothing about whether the server
	processed the requests on it. BHttpSession sent every request without a
	response again, up to twice: a POST could be executed three times. And a
	request that was sent again did not rewind its body, so the second copy
	went out with what was left of the body: nothing.

	The server here speaks just enough HTTP/2 (over TLS, with a certificate
	made at start, which SSL_CERT_FILE is pointed at) to read requests and to
	answer each one, in the order they arrive, with what the test scripted:
	close the connection, RST_STREAM(REFUSED_STREAM), or a 200 response.

	HttpSessionRetryTest
*/


#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/ssl.h>
#include <openssl/x509v3.h>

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


// #pragma mark - the server


enum Action { kDrop, kRefuse, kAnswer };

static std::mutex sLock;
static std::vector<Action> sScript;
	// what to do with the first, second, ... request; the last one is repeated
static std::vector<std::string> sBodies;
	// the bodies of the requests received, in order
static SSL_CTX* sContext;
static uint16 sPort;


static void
set_script(std::vector<Action> script)
{
	std::lock_guard<std::mutex> lock(sLock);
	sScript = std::move(script);
	sBodies.clear();
}


static std::vector<std::string>
received()
{
	std::lock_guard<std::mutex> lock(sLock);
	return sBodies;
}


static bool
read_all(SSL* ssl, uint8* buffer, size_t size)
{
	while (size > 0) {
		int bytes = SSL_read(ssl, buffer, size);
		if (bytes <= 0)
			return false;
		buffer += bytes;
		size -= bytes;
	}
	return true;
}


static bool
send_frame(SSL* ssl, uint8 type, uint8 flags, uint32 stream, const uint8* payload,
	uint32 length)
{
	uint8 frame[9 + 16];
	frame[0] = length >> 16;
	frame[1] = length >> 8;
	frame[2] = length;
	frame[3] = type;
	frame[4] = flags;
	frame[5] = stream >> 24;
	frame[6] = stream >> 16;
	frame[7] = stream >> 8;
	frame[8] = stream;
	if (length > 0)
		memcpy(frame + 9, payload, length);
	return SSL_write(ssl, frame, 9 + length) == (int)(9 + length);
}


static bool
send_uint32(SSL* ssl, uint8 type, uint32 stream, uint32 value)
{
	uint8 payload[4] = {(uint8)(value >> 24), (uint8)(value >> 16), (uint8)(value >> 8),
		(uint8)value};
	return send_frame(ssl, type, 0, stream, payload, 4);
}


/*!	A request has arrived as a whole. Returns false to close the connection. */
static bool
request_complete(SSL* ssl, uint32 stream, std::string&& body)
{
	Action action;
	{
		std::lock_guard<std::mutex> lock(sLock);
		size_t index = sBodies.size();
		sBodies.push_back(std::move(body));
		action = sScript.empty() ? kAnswer
			: sScript[index < sScript.size() ? index : sScript.size() - 1];
	}
	switch (action) {
		case kDrop:
			return false;
		case kRefuse:
			return send_uint32(ssl, 3 /* RST_STREAM */, stream, 7 /* REFUSED_STREAM */);
		case kAnswer:
		default:
		{
			// ":status: 200" is entry 8 of the HPACK static table
			uint8 block = 0x88;
			return send_frame(ssl, 1 /* HEADERS */, 0x5 /* END_STREAM | END_HEADERS */,
				stream, &block, 1);
		}
	}
}


static void*
connection_thread(void* data)
{
	int fd = (int)(addr_t)data;
	SSL* ssl = SSL_new(sContext);
	SSL_set_fd(ssl, fd);

	uint8 preface[24];
	std::vector<std::pair<uint32, std::string>> streams;
	std::vector<uint8> payload;
	if (SSL_accept(ssl) == 1 && read_all(ssl, preface, sizeof(preface))
		&& send_frame(ssl, 4 /* SETTINGS */, 0, 0, NULL, 0)) {
		while (true) {
			uint8 header[9];
			if (!read_all(ssl, header, sizeof(header)))
				break;
			uint32 length = header[0] << 16 | header[1] << 8 | header[2];
			uint8 type = header[3];
			uint8 flags = header[4];
			uint32 stream = (header[5] & 0x7f) << 24 | header[6] << 16 | header[7] << 8
				| header[8];
			payload.resize(length);
			if (length > 0 && !read_all(ssl, payload.data(), length))
				break;

			bool open = true;
			if (type == 4 && (flags & 0x1) == 0) {
				open = send_frame(ssl, 4, 0x1 /* ACK */, 0, NULL, 0);
			} else if (type == 6 && (flags & 0x1) == 0) {
				open = send_frame(ssl, 6 /* PING */, 0x1, 0, payload.data(), 8);
			} else if (type == 1 || type == 0) {
				// HEADERS or DATA (the client pads neither)
				size_t index = 0;
				while (index < streams.size() && streams[index].first != stream)
					index++;
				if (index == streams.size())
					streams.push_back({stream, std::string()});
				if (type == 0) {
					streams[index].second.append((const char*)payload.data(), length);
					if (length > 0) {
						// keep the windows of the connection and the stream open
						open = send_uint32(ssl, 8 /* WINDOW_UPDATE */, 0, length);
						if (open && (flags & 0x1) == 0)
							open = send_uint32(ssl, 8, stream, length);
					}
				}
				if (open && (flags & 0x1) != 0) {
					// END_STREAM
					std::string body = std::move(streams[index].second);
					streams.erase(streams.begin() + index);
					open = request_complete(ssl, stream, std::move(body));
				}
			}
			if (!open)
				break;
		}
	}

	// without a close_notify: the connection just goes away
	SSL_free(ssl);
	close(fd);
	return NULL;
}


static void*
accept_thread(void* data)
{
	int listener = (int)(addr_t)data;
	while (true) {
		int fd = accept(listener, NULL, NULL);
		if (fd < 0) {
			if (errno == EINTR)
				continue;
			return NULL;
		}
		pthread_t thread;
		if (pthread_create(&thread, NULL, connection_thread, (void*)(addr_t)fd) == 0)
			pthread_detach(thread);
		else
			close(fd);
	}
}


static int
select_h2(SSL*, const unsigned char** out, unsigned char* outLength, const unsigned char* in,
	unsigned int inLength, void*)
{
	for (unsigned int i = 0; i + 1 <= inLength; i += in[i] + 1) {
		if (in[i] == 2 && i + 3 <= inLength && memcmp(in + i + 1, "h2", 2) == 0) {
			*out = in + i + 1;
			*outLength = 2;
			return SSL_TLSEXT_ERR_OK;
		}
	}
	return SSL_TLSEXT_ERR_ALERT_FATAL;
}


/*!	Makes a key and a certificate for "localhost", starts the server on a
	port of 127.0.0.1, and makes the certificate the one this program trusts.
*/
static bool
start_server()
{
	EVP_PKEY* key = EVP_RSA_gen(2048);
	X509* certificate = X509_new();
	if (key == NULL || certificate == NULL)
		return false;
	X509_set_version(certificate, 2);
	ASN1_INTEGER_set(X509_get_serialNumber(certificate), 1);
	X509_gmtime_adj(X509_getm_notBefore(certificate), -24 * 3600);
	X509_gmtime_adj(X509_getm_notAfter(certificate), 24 * 3600);
	X509_set_pubkey(certificate, key);
	X509_NAME* name = X509_get_subject_name(certificate);
	X509_NAME_add_entry_by_txt(name, "CN", MBSTRING_ASC, (const unsigned char*)"localhost", -1,
		-1, 0);
	X509_set_issuer_name(certificate, name);
	X509V3_CTX extensionContext;
	X509V3_set_ctx_nodb(&extensionContext);
	X509V3_set_ctx(&extensionContext, certificate, certificate, NULL, NULL, 0);
	const struct { int nid; const char* value; } extensions[] = {
		{NID_subject_alt_name, "DNS:localhost,IP:127.0.0.1"},
		{NID_basic_constraints, "critical,CA:TRUE"}
	};
	for (const auto& extension: extensions) {
		X509_EXTENSION* object = X509V3_EXT_conf_nid(NULL, &extensionContext, extension.nid,
			extension.value);
		if (object == NULL)
			return false;
		X509_add_ext(certificate, object, -1);
		X509_EXTENSION_free(object);
	}
	if (X509_sign(certificate, key, EVP_sha256()) == 0)
		return false;

	char path[64];
	snprintf(path, sizeof(path), "/tmp/HttpSessionRetryTest-%d.pem", (int)getpid());
	FILE* file = fopen(path, "w");
	if (file == NULL || PEM_write_X509(file, certificate) != 1)
		return false;
	fclose(file);
	setenv("SSL_CERT_FILE", path, 1);

	sContext = SSL_CTX_new(TLS_server_method());
	if (sContext == NULL || SSL_CTX_use_certificate(sContext, certificate) != 1
		|| SSL_CTX_use_PrivateKey(sContext, key) != 1) {
		return false;
	}
	SSL_CTX_set_alpn_select_cb(sContext, select_h2, NULL);

	int listener = socket(AF_INET, SOCK_STREAM, 0);
	sockaddr_in address = {};
	address.sin_len = sizeof(address);
	address.sin_family = AF_INET;
	address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	socklen_t length = sizeof(address);
	if (listener < 0 || bind(listener, (sockaddr*)&address, sizeof(address)) != 0
		|| listen(listener, 16) != 0
		|| getsockname(listener, (sockaddr*)&address, &length) != 0) {
		return false;
	}
	sPort = ntohs(address.sin_port);

	pthread_t thread;
	return pthread_create(&thread, NULL, accept_thread, (void*)(addr_t)listener) == 0;
}


// #pragma mark - the tests


//!	A request body that can be read once.
class OnceIO : public BDataIO {
public:
	OnceIO(const std::string& data) : fData(data), fOffset(0) {}

	virtual ssize_t Read(void* buffer, size_t size)
	{
		if (size > fData.size() - fOffset)
			size = fData.size() - fOffset;
		memcpy(buffer, fData.data() + fOffset, size);
		fOffset += size;
		return size;
	}

	virtual ssize_t Write(const void*, size_t) { return B_NOT_SUPPORTED; }

private:
	std::string fData;
	size_t fOffset;
};


struct Outcome {
	int status = 0;
	std::string error;
};


static Outcome
run(const BHttpMethod& method, const std::string* body, bool seekable)
{
	Outcome outcome;
	try {
		BHttpSession session;
		char url[64];
		snprintf(url, sizeof(url), "https://127.0.0.1:%d/", (int)sPort);
		BHttpRequest request(BUrl(url, true));
		request.SetMethod(method);
		request.SetTimeout(20000000);
		if (body != NULL) {
			std::unique_ptr<BDataIO> input;
			if (seekable) {
				auto io = std::make_unique<BMallocIO>();
				io->Write(body->data(), body->size());
				io->Seek(0, SEEK_SET);
				input = std::move(io);
			} else
				input = std::make_unique<OnceIO>(*body);
			request.SetRequestBody(std::move(input), "application/octet-stream",
				(off_t)body->size());
		}
		auto target = make_exclusive_borrow<BMallocIO>();
		BHttpResult result = session.Execute(std::move(request), BBorrow<BDataIO>(target));
		try {
			result.Body();
			outcome.status = result.Status().code;
		} catch (const BError& error) {
			outcome.error = error.DebugMessage().String();
			if (outcome.error.empty())
				outcome.error = "error";
		}
	} catch (const BError& error) {
		outcome.error = error.DebugMessage().String();
	}
	return outcome;
}


static std::string
describe(const Outcome& outcome, const std::vector<std::string>& bodies)
{
	std::string text = "status " + std::to_string(outcome.status);
	if (!outcome.error.empty())
		text += " (" + outcome.error + ")";
	text += ", the server received " + std::to_string(bodies.size()) + " request(s)";
	if (!bodies.empty()) {
		text += " with";
		for (const auto& body: bodies)
			text += " " + std::to_string(body.size());
		text += " bytes of body";
	}
	return text;
}


int
main()
{
	setvbuf(stdout, NULL, _IONBF, 0);
	if (!start_server()) {
		ERR_print_errors_fp(stdout);
		printf("FAIL: could not start the server: %s\n", strerror(errno));
		return 1;
	}

	std::string data;
	for (int i = 0; i < 40000; i++)
		data += (char)('a' + i % 23);

	// The connection goes away after the request was read
	set_script({kDrop});
	Outcome outcome = run(BHttpMethod::Post, NULL, false);
	auto bodies = received();
	check(bodies.size() == 1 && outcome.status == 0,
		"POST, connection closed: sent once, fails", describe(outcome, bodies));

	set_script({kDrop});
	outcome = run(BHttpMethod::Post, &data, true);
	bodies = received();
	check(bodies.size() == 1 && outcome.status == 0,
		"POST with a body, connection closed: sent once, fails", describe(outcome, bodies));

	set_script({kDrop, kAnswer});
	outcome = run(BHttpMethod::Get, NULL, false);
	bodies = received();
	check(bodies.size() == 2 && outcome.status == 200,
		"GET, connection closed once: sent again", describe(outcome, bodies));

	set_script({kDrop, kAnswer});
	outcome = run(BHttpMethod::Delete, NULL, false);
	bodies = received();
	check(bodies.size() == 2 && outcome.status == 200,
		"DELETE (idempotent), connection closed once: sent again",
		describe(outcome, bodies));

	set_script({kDrop, kAnswer});
	outcome = run(BHttpMethod::Put, &data, true);
	bodies = received();
	check(bodies.size() == 2 && outcome.status == 200 && bodies[0] == data
			&& bodies[1] == data,
		"PUT with a body, connection closed once: sent again with the whole body",
		describe(outcome, bodies));

	set_script({kDrop, kAnswer});
	outcome = run(BHttpMethod::Put, &data, false);
	bodies = received();
	check(bodies.size() == 1 && outcome.status == 0,
		"PUT with a body that can't be rewound, connection closed: fails",
		describe(outcome, bodies));

	set_script({kDrop});
	outcome = run(BHttpMethod::Get, NULL, false);
	bodies = received();
	check(bodies.size() == 3 && outcome.status == 0,
		"GET, connection closed every time: sent three times, fails",
		describe(outcome, bodies));

	// The server says that it did not process the request
	set_script({kRefuse, kAnswer});
	outcome = run(BHttpMethod::Post, NULL, false);
	bodies = received();
	check(bodies.size() == 2 && outcome.status == 200, "POST, stream refused once: sent again",
		describe(outcome, bodies));

	set_script({kRefuse, kAnswer});
	outcome = run(BHttpMethod::Post, &data, true);
	bodies = received();
	check(bodies.size() == 2 && outcome.status == 200 && bodies[0] == data
			&& bodies[1] == data,
		"POST with a body, stream refused once: sent again with the whole body",
		describe(outcome, bodies));

	set_script({kRefuse, kAnswer});
	outcome = run(BHttpMethod::Post, &data, false);
	bodies = received();
	check(bodies.size() == 1 && outcome.status == 0,
		"POST with a body that can't be rewound, stream refused: fails",
		describe(outcome, bodies));

	set_script({kAnswer});
	outcome = run(BHttpMethod::Post, &data, true);
	bodies = received();
	check(bodies.size() == 1 && outcome.status == 200 && bodies[0] == data,
		"POST with a body, answered: sent once", describe(outcome, bodies));

	char path[64];
	snprintf(path, sizeof(path), "/tmp/HttpSessionRetryTest-%d.pem", (int)getpid());
	unlink(path);

	printf(sFailures == 0 ? "PASS\n" : "FAIL: %d checks failed\n", sFailures);
	return sFailures == 0 ? 0 : 1;
}
