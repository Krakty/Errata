/*
 * Copyright 2001-2009, Haiku.
 * Distributed under the terms of the MIT License.
 *
 * Authors:
 *		Pahtz <pahtz@yahoo.com.au>
 *		Axel Dörfler, axeld@pinc-software.de
 */


/*!	Class for low-overhead port-based messaging */


#include <ServerLink.h>

#include <stdlib.h>
#include <string.h>
#include <new>

#include <Application.h>
#include <OS.h>

#include <ApplicationPrivate.h>
#include <PortLink.h>

#include <ServerProtocol.h>


namespace BPrivate {


ServerLink::ServerLink()
{
}


ServerLink::~ServerLink()
{
}


void
ServerLink::SetTo(port_id sender, port_id receiver)
{
	fSender->SetPort(sender);
	fReceiver->SetPort(receiver);
}


/*!	Whether the team that should answer on \a port still exists. A port
	of a team that died is deleted with it, except for the port of the
	app_server's ServerApp: the app_server hands that one over to the
	application, so its owner is our own team. For that one, check the
	app_server team of the application's link instead.
*/
static bool
_PeerIsAlive(port_id port)
{
	port_info portInfo;
	if (get_port_info(port, &portInfo) != B_OK)
		return false;

	thread_info threadInfo;
	get_thread_info(find_thread(NULL), &threadInfo);
	if (portInfo.team != threadInfo.team)
		return true;

	if (be_app == NULL)
		return true;
	team_id serverTeam = BApplication::Private::ServerLink()->TargetTeam();
	if (serverTeam < 0 || serverTeam == threadInfo.team)
		return true;

	team_info teamInfo;
	return get_team_info(serverTeam, &teamInfo) == B_OK;
}


status_t
ServerLink::FlushWithReply(int32& code)
{
	// A request to an app_server that is gone has to fail right away. The
	// port it would be written to can still be there (see _PeerIsAlive()):
	// the request would be queued in it, the reply waited for in vain for a
	// second, and once the port is full the write would block for good,
	// with the connection locked. An application that asks the app_server
	// many things after it died (to lay out its views, for example) would
	// take a second for each, and then never get to reconnect.
	if (!_PeerIsAlive(SenderPort())) {
		CancelMessage();
		return B_BAD_PORT_ID;
	}

	status_t status = Flush(B_INFINITE_TIMEOUT, true);
	if (status < B_OK)
		return status;

	// Don't wait forever: if the other side dies before it replies (the
	// app_server crashing, for example), the reply never comes. Check once
	// a second that it is still there.
	port_id senderPort = SenderPort();
	while (true) {
		status = GetNextMessage(code, 1000000);
		if (status != B_TIMED_OUT && status != B_WOULD_BLOCK)
			return status;

		if (!_PeerIsAlive(senderPort))
			return B_BAD_PORT_ID;
	}
}


}	// namespace BPrivate
