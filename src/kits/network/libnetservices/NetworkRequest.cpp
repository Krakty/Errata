/*
 * Copyright 2010-2014 Haiku Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 *
 * Authors:
 *		Christophe Huriaux, c.huriaux@gmail.com
 *		Niels Sascha Reedijk, niels.reedijk@gmail.com
 *		Adrien Destugues, pulkomandy@pulkomandy.tk
 */


#include <NetworkRequest.h>

#include <AbstractSocket.h>
#include <OS.h>

#include <new>
#include <string.h>

using namespace BPrivate::Network;


namespace {

/*!	A host name lookup, which runs in a thread of its own so that the request
	can be stopped meanwhile. The resolver can't be interrupted: it waits
	out its timeouts (and restarts its waits when a signal arrives), which
	took up to a minute without a route to the name servers (#16314). The
	request's thread and the lookup's thread each hold a reference; the last
	one to let go deletes it.
*/
struct HostNameLookup {
	HostNameLookup(const BString& host, uint16_t port)
		:
		host(host),
		port(port),
		status(B_NO_INIT),
		done(create_sem(0, "host name lookup")),
		references(2)
	{
	}

	~HostNameLookup()
	{
		delete_sem(done);
	}

	void Release()
	{
		if (atomic_add(&references, -1) == 1)
			delete this;
	}

	static status_t Run(void* data)
	{
		HostNameLookup* lookup = (HostNameLookup*)data;
		lookup->status = lookup->address.SetTo(lookup->host.String(),
			lookup->port);
		release_sem(lookup->done);
		lookup->Release();
		return B_OK;
	}

	BString			host;
	uint16_t		port;
	BNetworkAddress	address;
	status_t		status;
	sem_id			done;
	int32			references;
};

}	// namespace


BNetworkRequest::BNetworkRequest(const BUrl& url, BDataIO* output,
	BUrlProtocolListener* listener, BUrlContext* context,
	const char* threadName, const char* protocolName)
	:
	BUrlRequest(url, output, listener, context, threadName, protocolName),
	fSocket(NULL),
	fTimeout(B_INFINITE_TIMEOUT)
{
}


status_t
BNetworkRequest::Stop()
{
	status_t threadStatus = BUrlRequest::Stop();

	if (threadStatus != B_OK)
		return threadStatus;

	send_signal(fThreadId, SIGUSR1); // unblock blocking syscalls.
	wait_for_thread(fThreadId, &threadStatus);
	return threadStatus;
}


void
BNetworkRequest::SetTimeout(bigtime_t timeout)
{
	// Usually called before Run(), when there is no socket yet: keep it
	// for the socket _MakeRequest() connects.
	fTimeout = timeout;
	if (fSocket != NULL)
		fSocket->SetTimeout(timeout);
}


bool
BNetworkRequest::_ResolveHostName(BString host, uint16_t port)
{
	_EmitDebug(B_URL_PROTOCOL_DEBUG_TEXT, "Resolving %s",
		fUrl.UrlString().String());

	HostNameLookup* lookup = new(std::nothrow) HostNameLookup(host, port);
	thread_id thread = -1;
	if (lookup != NULL && lookup->done >= 0) {
		thread = spawn_thread(&HostNameLookup::Run, "host name lookup",
			B_NORMAL_PRIORITY, lookup);
	}
	if (thread < 0 || resume_thread(thread) != B_OK) {
		if (thread >= 0)
			kill_thread(thread);
		delete lookup;

		// look the name up here, then
		fRemoteAddr = BNetworkAddress(host, port);
		return fRemoteAddr.InitCheck() == B_OK;
	}

	// Wait for the lookup, until the request is stopped or times out.
	const bigtime_t deadline = fTimeout == B_INFINITE_TIMEOUT
		? B_INFINITE_TIMEOUT : system_time() + fTimeout;
	status_t status;
	while (true) {
		status = acquire_sem_etc(lookup->done, 1, B_RELATIVE_TIMEOUT,
			100000);
		if (status == B_OK) {
			status = lookup->status;
			break;
		}
		if (fQuit) {
			status = B_CANCELED;
			break;
		}
		if (deadline != B_INFINITE_TIMEOUT && system_time() >= deadline) {
			status = B_TIMED_OUT;
			break;
		}
	}

	if (status == B_OK)
		fRemoteAddr = lookup->address;
	lookup->Release();
		// the lookup thread lets go of it when it is done, if it isn't yet

	if (status != B_OK) {
		_EmitDebug(B_URL_PROTOCOL_DEBUG_ERROR, "Resolving %s failed: %s",
			host.String(), strerror(status));
		return false;
	}

	//! ProtocolHook:HostnameResolved
	if (fListener != NULL)
		fListener->HostnameResolved(this, fRemoteAddr.ToString().String());

	_EmitDebug(B_URL_PROTOCOL_DEBUG_TEXT, "Hostname resolved to: %s",
		fRemoteAddr.ToString().String());

	return true;
}


static void
empty(int)
{
}


void
BNetworkRequest::_ProtocolSetup()
{
	// Setup an (empty) signal handler so we can be stopped by a signal,
	// without the whole process being killed.
	// TODO make connect() properly unlock when close() is called on the
	// socket, and remove this.
	struct sigaction action;
	action.sa_handler = empty;
	action.sa_mask = 0;
	action.sa_flags = 0;
	sigaction(SIGUSR1, &action, NULL);
}


status_t
BNetworkRequest::_GetLine(BString& destString)
{
	// Find a complete line in inputBuffer
	uint32 characterIndex = 0;

	while ((characterIndex < fInputBuffer.Size())
		&& ((fInputBuffer.Data())[characterIndex] != '\n'))
		characterIndex++;

	if (characterIndex == fInputBuffer.Size())
		return B_ERROR;

	char* temporaryBuffer = new(std::nothrow) char[characterIndex + 1];
	if (temporaryBuffer == NULL)
		return B_NO_MEMORY;

	fInputBuffer.RemoveData(temporaryBuffer, characterIndex + 1);

	// Strip end-of-line character(s)
	if (characterIndex != 0 && temporaryBuffer[characterIndex - 1] == '\r')
		destString.SetTo(temporaryBuffer, characterIndex - 1);
	else
		destString.SetTo(temporaryBuffer, characterIndex);

	delete[] temporaryBuffer;
	return B_OK;
}


