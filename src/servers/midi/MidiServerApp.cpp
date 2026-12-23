/*
 * Copyright 2002-2026, Haiku, Inc. All rights reserved.
 * Copyright 2002-2004, Matthijs Hollemans
 * Copyright 2021, Panagiotis "Ivory" Vasilopoulos <git@n0toose.net>
 * Distributed under the terms of the MIT License.
 *
 * Authors:
 *		Humdinger
 *		Matthijs Hollemans
 *		Oliver Tappe
 *		Panagiotis "Ivory" Vasilopoulos
 *		Pete Goodeve
 *		Philippe Houdoin
 */


#include "MidiServerApp.h"

#include <new>

#include <AboutWindow.h>
#include <Catalog.h>
#include <Locale.h>
#include <LocaleRoster.h>

#include <MessengerPrivate.h>
#include <system_info.h>

#include "debug.h"
#include "protocol.h"
#include "PortDrivers.h"
#include "ServerDefs.h"


using std::nothrow;


#undef B_TRANSLATION_CONTEXT
#define B_TRANSLATION_CONTEXT "midi_server"


// How often we try again to deliver the notifications that an
// application's port had no room for. (BApplication pulses come in
// multiples of 100 ms.)
static const bigtime_t kRetryInterval = 100000;

// An application that has not taken a single notification for this
// long, or has this many of them waiting, is treated like a dead one.
static const bigtime_t kStuckTimeout = 10000000;
static const int32 kMaxPendingNotifications = 4096;


MidiServerApp::MidiServerApp(status_t& error)
	:
	BServer(MIDI_SERVER_SIGNATURE, true, &error)
{
	TRACE(("Running Haiku MIDI server"))

	fNextID = 1;
	fPulsing = false;
	fDeviceWatcher = new(std::nothrow) DeviceWatcher();
	if (fDeviceWatcher != NULL)
		fDeviceWatcher->Run();
}


MidiServerApp::~MidiServerApp()
{
	if (fDeviceWatcher && fDeviceWatcher->Lock())
		fDeviceWatcher->Quit();

	for (int32 t = 0; t < _CountApps(); ++t) {
		delete _AppAt(t);
	}

	for (int32 t = 0; t < _CountEndpoints(); ++t) {
		delete _EndpointAt(t);
	}
}


void
MidiServerApp::AboutRequested()
{
	BAboutWindow* window = new BAboutWindow(B_TRANSLATE_SYSTEM_NAME(
		"Haiku MIDI Server"), MIDI_SERVER_SIGNATURE);
	window->AddDescription(B_TRANSLATE(
		"Notes disguised as bytes\n"
		"propagating to endpoints-\n"
		"An aural delight."));

	const char* extraCopyrights[] = {
		"2002-2004 Matthijs Hollemans",
		"2021 Panagiotis \"Ivory\" Vasilopoulos",
		NULL
	};

	const char* authors[] = {
		"Humdinger",
		"Matthijs Hollemans",
		"Oliver Tappe",
		"Panagiotis \"Ivory\" Vasilopoulos",
		"Pete Goodeve",
		"Philippe Houdoin",
		NULL
	};

	window->AddCopyright(2021, "Haiku, Inc.", extraCopyrights);
	window->AddAuthors(authors);

	window->Show();
}


void
MidiServerApp::MessageReceived(BMessage* msg)
{
#ifdef DEBUG
	printf("IN "); msg->PrintToStream();
#endif

	switch (msg->what) {
		case MSG_REGISTER_APP:
			_CheckApps();
			_OnRegisterApp(msg);
			break;
		case MSG_CREATE_ENDPOINT:
			_CheckApps();
			_OnCreateEndpoint(msg);
			break;
		case MSG_DELETE_ENDPOINT:
			_CheckApps();
			_OnDeleteEndpoint(msg);
			break;
		case MSG_CHANGE_ENDPOINT:
			_CheckApps();
			_OnChangeEndpoint(msg);
			break;
		case MSG_CONNECT_ENDPOINTS:
		case MSG_DISCONNECT_ENDPOINTS:
			_CheckApps();
			_OnConnectDisconnect(msg);
			break;
		case B_SYSTEM_OBJECT_UPDATE:
			_OnTeamDeleted(msg);
			break;

		default:
			super::MessageReceived(msg);
			return;
	}

	// Whatever happened may have shown that an application is gone, and
	// may have left notifications that could not be delivered yet.
	_ReapDeadApps();
	_UpdatePulse();
}


/*!	Tries again to deliver the notifications that are waiting. We only
	get pulses while there are any.
*/
void
MidiServerApp::Pulse()
{
	for (int32 t = 0; t < _CountApps(); ++t)
		_FlushPending(_AppAt(t));

	_ReapDeadApps();
	_UpdatePulse();
}


void
MidiServerApp::_OnRegisterApp(BMessage* msg)
{
	TRACE(("MidiServerApp::_OnRegisterApp"))

	// We only send the "app registered" message upon success,
	// so if anything goes wrong here, we do not let the app
	// know about it, and we consider it unregistered. (Most
	// likely, the app is dead. If not, it freezes forever
	// in anticipation of a message that will never arrive.)

	// The messenger must lead to the team that sent the request:
	// that team is how we recognize the app's later requests.
	BMessenger messenger;
	if (msg->FindMessenger("midi:messenger", &messenger) != B_OK
		|| !messenger.IsValid()
		|| messenger.Team() != msg->ReturnAddress().Team()) {
		return;
	}

	// A team has one roster only. If we know this team already, that
	// is a roster it has given up, or an earlier team with the same
	// ID whose end we have not noticed yet.
	for (int32 t = 0; t < _CountApps(); ++t) {
		app_t* other = _AppAt(t);
		if (other->team == messenger.Team())
			other->dead = true;
	}
	_ReapDeadApps();

	app_t* app = new app_t;
	app->messenger = messenger;
	app->team = messenger.Team();
	if (!fApps.AddItem(app)) {
		delete app;
		return;
	}

	_WatchTeam(app->team, true);

	// If something cannot be delivered, the app is marked as
	// dead, and removed again when we are done with the request.
	_SendAllEndpoints(app);
	_SendAllConnections(app);

	BMessage reply;
	reply.what = MSG_APP_REGISTERED;
	_SendNotification(app, &reply);

#ifdef DEBUG
	_DumpApps();
#endif
}


void
MidiServerApp::_OnCreateEndpoint(BMessage* msg)
{
	TRACE(("MidiServerApp::_OnCreateEndpoint"))

	status_t status;
	endpoint_t* endpoint = new endpoint_t;

	endpoint->app = _WhichApp(msg);
	if (endpoint->app == NULL) {
		status = B_ERROR;
	} else {
		status = B_BAD_VALUE;

		if (msg->FindBool("midi:consumer", &endpoint->consumer) == B_OK
			&& msg->FindBool("midi:registered", &endpoint->registered) == B_OK
			&& msg->FindString("midi:name", &endpoint->name) == B_OK
			&& msg->FindMessage("midi:properties", &endpoint->properties)
					== B_OK) {
			if (endpoint->consumer) {
				if (msg->FindInt32("midi:port", &endpoint->port) == B_OK
					&& msg->FindInt64("midi:latency", &endpoint->latency)
							== B_OK)
					status = B_OK;
			} else
				status = B_OK;
		}
	}

	BMessage reply;

	if (status == B_OK) {
		endpoint->id = fNextID++;
		reply.AddInt32("midi:id", endpoint->id);
	}

	reply.AddInt32("midi:result", status);

	if (_SendReply(msg, &reply) && status == B_OK)
		_AddEndpoint(msg, endpoint);
	else
		delete endpoint;
}


void
MidiServerApp::_OnDeleteEndpoint(BMessage* msg)
{
	TRACE(("MidiServerApp::_OnDeleteEndpoint"))

	// Clients send the "delete endpoint" message from
	// the BMidiEndpoint destructor, so there is no point
	// sending a reply, because the endpoint object will
	// be destroyed no matter what.

	app_t* app = _WhichApp(msg);
	if (app != NULL) {
		endpoint_t* endpoint = _WhichEndpoint(msg, app);
		if (endpoint != NULL)
			_RemoveEndpoint(app, endpoint);
	}
}


void
MidiServerApp::_OnChangeEndpoint(BMessage* msg)
{
	TRACE(("MidiServerApp::_OnChangeEndpoint"))

	endpoint_t* endpoint = NULL;
	status_t status;

	app_t* app = _WhichApp(msg);
	if (app == NULL)
		status = B_ERROR;
	else {
		endpoint = _WhichEndpoint(msg, app);
		if (endpoint == NULL)
			status = B_BAD_VALUE;
		else
			status = B_OK;
	}

	BMessage reply;
	reply.AddInt32("midi:result", status);

	if (_SendReply(msg, &reply) && status == B_OK) {
		TRACE(("Endpoint %" B_PRId32 " (%p) changed", endpoint->id, endpoint))

		BMessage notify;
		notify.what = MSG_ENDPOINT_CHANGED;
		notify.AddInt32("midi:id", endpoint->id);

		bool registered;
		if (msg->FindBool("midi:registered", &registered) == B_OK) {
			notify.AddBool("midi:registered", registered);
			endpoint->registered = registered;
		}

		BString name;
		if (msg->FindString("midi:name", &name) == B_OK) {
			notify.AddString("midi:name", name);
			endpoint->name = name;
		}

		BMessage properties;
		if (msg->FindMessage("midi:properties", &properties) == B_OK) {
			notify.AddMessage("midi:properties", &properties);
			endpoint->properties = properties;
		}

		bigtime_t latency;
		if (msg->FindInt64("midi:latency", &latency) == B_OK) {
			notify.AddInt64("midi:latency", latency);
			endpoint->latency = latency;
		}

		_NotifyAll(&notify, app);

#ifdef DEBUG
		_DumpEndpoints();
#endif
	}
}


void
MidiServerApp::_OnConnectDisconnect(BMessage* msg)
{
	TRACE(("MidiServerApp::_OnConnectDisconnect"))

	bool mustConnect = msg->what == MSG_CONNECT_ENDPOINTS;

	status_t status;
	endpoint_t* producer = NULL;
	endpoint_t* consumer = NULL;

	app_t* app = _WhichApp(msg);
	if (app == NULL)
		status = B_ERROR;
	else {
		status = B_BAD_VALUE;

		int32 producerID;
		int32 consumerID;
		if (msg->FindInt32("midi:producer", &producerID) == B_OK
			&& msg->FindInt32("midi:consumer", &consumerID) == B_OK) {
			producer = _FindEndpoint(producerID);
			consumer = _FindEndpoint(consumerID);

			if (producer != NULL && !producer->consumer) {
				if (consumer != NULL && consumer->consumer) {
					// It is an error to connect two endpoints that
					// are already connected, or to disconnect two
					// endpoints that are not connected at all.

					if (mustConnect == producer->connections.HasItem(consumer))
						status = B_ERROR;
					else
						status = B_OK;
				}
			}
		}
	}

	BMessage reply;
	reply.AddInt32("midi:result", status);

	if (_SendReply(msg, &reply) && status == B_OK) {
		if (mustConnect) {
			TRACE(("Connection made: %" B_PRId32 " ---> %" B_PRId32,
				producer->id, consumer->id))

			producer->connections.AddItem(consumer);
		} else {
			TRACE(("Connection broken: %" B_PRId32 " -X-> %" B_PRId32,
				producer->id, consumer->id))

			producer->connections.RemoveItem(consumer);
		}

		BMessage notify;
		_MakeConnectedNotification(&notify, producer, consumer, mustConnect);
		_NotifyAll(&notify, app);

#ifdef DEBUG
		_DumpEndpoints();
#endif
	}
}


/*!	Called when the kernel tells us that a team we watch, the team
	of a registered app, is gone. This is how the endpoints of an app
	that crashed, was killed or just did not delete them leave the
	roster.
*/
void
MidiServerApp::_OnTeamDeleted(BMessage* msg)
{
	TRACE(("MidiServerApp::_OnTeamDeleted"))

	team_id team = (team_id)msg->GetInt32("team", -1);
	if (msg->GetInt32("opcode", 0) != B_TEAM_DELETED || team < 0)
		return;

	// Anybody can send us such a message, so see for ourselves.
	team_info info;
	if (get_team_info(team, &info) == B_OK)
		return;

	for (int32 t = 0; t < _CountApps(); ++t) {
		app_t* app = _AppAt(t);
		if (app->team == team)
			app->dead = true;
	}
}


/*!	Sends an app MSG_ENDPOINT_CREATED notifications for
	all current endpoints. Used when the app registers.
*/
void
MidiServerApp::_SendAllEndpoints(app_t* app)
{
	ASSERT(app != NULL)

	BMessage notify;

	for (int32 t = 0; t < _CountEndpoints(); ++t) {
		endpoint_t* endpoint = _EndpointAt(t);

		_MakeCreatedNotification(&notify, endpoint);

		if (!_SendNotification(app, &notify))
			return;
	}
}


/*!	Sends an app MSG_ENDPOINTS_CONNECTED notifications for
	all current connections. Used when the app registers.
*/
void
MidiServerApp::_SendAllConnections(app_t* app)
{
	ASSERT(app != NULL)

	BMessage notify;

	for (int32 t = 0; t < _CountEndpoints(); ++t) {
		endpoint_t* producer = _EndpointAt(t);
		if (!producer->consumer) {
			for (int32 k = 0; k < _CountConnections(producer); ++k) {
				endpoint_t* consumer = _ConnectionAt(producer, k);

				_MakeConnectedNotification(&notify, producer, consumer, true);

				if (!_SendNotification(app, &notify))
					return;
			}
		}
	}
}


/*!	Adds the specified endpoint to the roster, and notifies
	all other applications about this event.
*/
void
MidiServerApp::_AddEndpoint(BMessage* msg, endpoint_t* endpoint)
{
	ASSERT(msg != NULL)
	ASSERT(endpoint != NULL)
	ASSERT(!fEndpoints.HasItem(endpoint))

	TRACE(("Endpoint %" B_PRId32 " (%p) added", endpoint->id, endpoint))

	fEndpoints.AddItem(endpoint);

	BMessage notify;
	_MakeCreatedNotification(&notify, endpoint);
	_NotifyAll(&notify, endpoint->app);

#ifdef DEBUG
	_DumpEndpoints();
#endif
}


/*!	Removes an endpoint from the roster, and notifies all
	other apps about this event. "app" is the application
	that the endpoint belongs to.
*/
void
MidiServerApp::_RemoveEndpoint(app_t* app, endpoint_t* endpoint)
{
	ASSERT(endpoint != NULL)
	ASSERT(fEndpoints.HasItem(endpoint))

	TRACE(("Endpoint %" B_PRId32 " (%p) removed", endpoint->id, endpoint))

	fEndpoints.RemoveItem(endpoint);

	if (endpoint->consumer)
		_DisconnectDeadConsumer(endpoint);

	BMessage notify;
	notify.what = MSG_ENDPOINT_DELETED;
	notify.AddInt32("midi:id", endpoint->id);
	_NotifyAll(&notify, app);

	delete endpoint;

#ifdef DEBUG
	_DumpEndpoints();
#endif
}


/*!	Removes a consumer from the list of connections of
	all the producers it is connected to, just before
	we remove it from the roster.
*/
void
MidiServerApp::_DisconnectDeadConsumer(endpoint_t* consumer)
{
	ASSERT(consumer != NULL)
	ASSERT(consumer->consumer)

	for (int32 t = 0; t < _CountEndpoints(); ++t) {
		endpoint_t* producer = _EndpointAt(t);
		if (!producer->consumer)
			producer->connections.RemoveItem(consumer);
	}
}


//! Fills up a MSG_ENDPOINT_CREATED message.
void
MidiServerApp::_MakeCreatedNotification(BMessage* msg, endpoint_t* endpoint)
{
	ASSERT(msg != NULL)
	ASSERT(endpoint != NULL)

	msg->MakeEmpty();
	msg->what = MSG_ENDPOINT_CREATED;
	msg->AddInt32("midi:id", endpoint->id);
	msg->AddBool("midi:consumer", endpoint->consumer);
	msg->AddBool("midi:registered", endpoint->registered);
	msg->AddString("midi:name", endpoint->name);
	msg->AddMessage("midi:properties", &endpoint->properties);

	if (endpoint->consumer) {
		msg->AddInt32("midi:port", endpoint->port);
		msg->AddInt64("midi:latency", endpoint->latency);
	}
}


//! Fills up a MSG_ENDPOINTS_(DIS)CONNECTED message.
void
MidiServerApp::_MakeConnectedNotification(BMessage* msg, endpoint_t* producer,
	endpoint_t* consumer, bool mustConnect)
{
	ASSERT(msg != NULL)
	ASSERT(producer != NULL)
	ASSERT(consumer != NULL)
	ASSERT(!producer->consumer)
	ASSERT(consumer->consumer)

	msg->MakeEmpty();

	if (mustConnect)
		msg->what = MSG_ENDPOINTS_CONNECTED;
	else
		msg->what = MSG_ENDPOINTS_DISCONNECTED;

	msg->AddInt32("midi:producer", producer->id);
	msg->AddInt32("midi:consumer", consumer->id);
}


/*!	Figures out which application a message came from.
	Returns NULL if the application is not registered.
*/
app_t*
MidiServerApp::_WhichApp(BMessage* msg)
{
	ASSERT(msg != NULL)

	BMessenger retadr = msg->ReturnAddress();

	for (int32 t = 0; t < _CountApps(); ++t) {
		app_t* app = _AppAt(t);
		if (!app->dead && app->team == retadr.Team())
			return app;
	}

	TRACE(("Application %" B_PRId32 " is not registered", retadr.Team()))

	return NULL;
}


/*!	Looks at the "midi:id" field from a message, and returns
	the endpoint object that corresponds to that ID. It also
	checks whether the application specified by "app" really
	owns the endpoint. Returns NULL on error.
*/
endpoint_t*
MidiServerApp::_WhichEndpoint(BMessage* msg, app_t* app)
{
	ASSERT(msg != NULL)
	ASSERT(app != NULL)

	int32 id;
	if (msg->FindInt32("midi:id", &id) == B_OK) {
		endpoint_t* endpoint = _FindEndpoint(id);
		if (endpoint != NULL && endpoint->app == app)
			return endpoint;
	}

	TRACE(("Endpoint not found or wrong app"))
	return NULL;
}


/*!	Returns the endpoint with the specified ID, or
	\c NULL if no such endpoint exists on the roster.
*/
endpoint_t*
MidiServerApp::_FindEndpoint(int32 id)
{
	if (id > 0) {
		for (int32 t = 0; t < _CountEndpoints(); ++t) {
			endpoint_t* endpoint = _EndpointAt(t);
			if (endpoint->id == id)
				return endpoint;
		}
	}

	TRACE(("Endpoint %" B_PRId32 " not found", id))
	return NULL;
}


/*!	Sends notification messages to all registered apps,
	except to the application that triggered the event.
	The "except" app is allowed to be NULL.
*/
void
MidiServerApp::_NotifyAll(BMessage* msg, app_t* except)
{
	ASSERT(msg != NULL)

	for (int32 t = 0; t < _CountApps(); ++t) {
		app_t* app = _AppAt(t);
		if (app != except)
			_SendNotification(app, msg);
	}
}


/*!	Sends a notification message to an application. Applications
	never reply to such notification messages.

	This never waits for the application: we are the only thread
	that serves all of them. If the application's port has no room
	right now, the message is kept and sent later, in order, from
	Pulse(). If the port is gone, or the application does not take
	its messages at all, it is marked as dead and \c false is returned;
	_ReapDeadApps() then removes it and its endpoints. That cannot be
	done here, because it sends notifications itself, and we may be
	in the middle of sending some.
*/
bool
MidiServerApp::_SendNotification(app_t* app, BMessage* msg)
{
	ASSERT(app != NULL)
	ASSERT(msg != NULL)

	if (app->dead)
		return false;

	// Nothing may overtake what is waiting already.
	if (!_FlushPending(app))
		return false;

	if (app->pending.IsEmpty()) {
		status_t status = app->messenger.SendMessage(msg, (BHandler*) NULL,
			0);
		if (status == B_OK)
			return true;

		if (status != B_WOULD_BLOCK && status != B_TIMED_OUT) {
			TRACE(("Delivery error; app (%p) is dead", app))
			app->dead = true;
			return false;
		}

		app->blockedSince = system_time();
	}

	BMessage* copy = NULL;
	if (app->pending.CountItems() < kMaxPendingNotifications)
		copy = new(nothrow) BMessage(*msg);

	if (copy == NULL || !app->pending.AddItem(copy)) {
		delete copy;
		TRACE(("Too many pending notifications; app (%p) is dead", app))
		app->dead = true;
		return false;
	}

	return true;
}


/*!	Sends as many of the waiting notifications of an application as
	its port takes without waiting. Returns \c false if the app is,
	or now has to be considered, dead.
*/
bool
MidiServerApp::_FlushPending(app_t* app)
{
	ASSERT(app != NULL)

	if (app->dead)
		return false;

	while (!app->pending.IsEmpty()) {
		BMessage* msg = (BMessage*) app->pending.FirstItem();

		status_t status = app->messenger.SendMessage(msg, (BHandler*) NULL,
			0);
		if (status == B_OK) {
			app->pending.RemoveItem((int32) 0);
			delete msg;
			app->blockedSince = system_time();
			continue;
		}

		if ((status == B_WOULD_BLOCK || status == B_TIMED_OUT)
			&& system_time() - app->blockedSince < kStuckTimeout) {
			return true;
		}

		TRACE(("Delivery error or stuck; app (%p) is dead", app))
		app->dead = true;
		return false;
	}

	return true;
}


/*!	Sends a reply to a request made by an application.

	A requester waits for the reply at a port of its own that it made
	for this one message, so there is room; if it gave up waiting, the
	port is gone and this fails at once. A requester that wants the
	reply somewhere else has to have room there: we do not wait.

	A reply that cannot be delivered says nothing about the application
	(it may just have been too impatient), so the application stays;
	the caller must not carry out the request, though, because the
	requester takes it as failed.
*/
bool
MidiServerApp::_SendReply(BMessage* msg, BMessage* reply)
{
	ASSERT(msg != NULL)
	ASSERT(reply != NULL)

	return msg->SendReply(reply, (BHandler*) NULL, 0) == B_OK;
}


/*!	Marks the applications whose messenger does not lead anywhere any
	more as dead, and removes them. Done before every request, so that
	no request is ever answered from a roster with endpoints of
	applications that are known to be gone, even if the kernel's
	message about the end of a team was lost or is still on its way.
*/
void
MidiServerApp::_CheckApps()
{
	for (int32 t = 0; t < _CountApps(); ++t) {
		app_t* app = _AppAt(t);
		if (!app->dead && !app->messenger.IsValid()) {
			TRACE(("App (%p) is gone", app))
			app->dead = true;
		}
	}

	_ReapDeadApps();
}


/*!	Removes the applications that are marked as dead from the roster,
	together with all of their endpoints, and tells the other apps.

	This is the only place where an app_t is deleted, and it is deleted
	only after its endpoints: an endpoint never points to an app that
	does not exist any more.
*/
void
MidiServerApp::_ReapDeadApps()
{
	// Removing an endpoint sends notifications, which may show that
	// another application is dead as well: start over until none is.
	while (true) {
		app_t* app = NULL;
		for (int32 t = 0; t < _CountApps(); ++t) {
			if (_AppAt(t)->dead) {
				app = _AppAt(t);
				break;
			}
		}

		if (app == NULL)
			break;

		TRACE(("Unregistering app (%p)", app))

		fApps.RemoveItem(app);
		_WatchTeam(app->team, false);

		for (int32 t = _CountEndpoints() - 1; t >= 0; --t) {
			endpoint_t* endpoint = _EndpointAt(t);
			if (endpoint->app == app)
				_RemoveEndpoint(app, endpoint);
		}

		delete app;

#ifdef DEBUG
		_DumpApps();
#endif
	}
}


/*!	Starts or stops watching for the end of a team. The kernel then
	sends us a B_SYSTEM_OBJECT_UPDATE message with B_TEAM_DELETED.
*/
void
MidiServerApp::_WatchTeam(team_id team, bool watch)
{
	BMessenger target(this);
	BMessenger::Private messengerPrivate(target);
	port_id port = messengerPrivate.Port();
	int32 token = messengerPrivate.Token();

	if (watch) {
		__start_watching_system(team, B_WATCH_SYSTEM_TEAM_DELETION, port,
			token);
	} else {
		__stop_watching_system(team, B_WATCH_SYSTEM_TEAM_DELETION, port,
			token);
	}
}


/*!	Makes sure that we get pulses as long as, and only as long as, there
	are notifications waiting for an application to take them.
*/
void
MidiServerApp::_UpdatePulse()
{
	bool pending = false;
	for (int32 t = 0; t < _CountApps(); ++t) {
		if (!_AppAt(t)->pending.IsEmpty()) {
			pending = true;
			break;
		}
	}

	if (pending != fPulsing) {
		SetPulseRate(pending ? kRetryInterval : 0);
		fPulsing = pending;
	}
}


int32
MidiServerApp::_CountApps()
{
	return fApps.CountItems();
}


app_t*
MidiServerApp::_AppAt(int32 index)
{
	ASSERT(index >= 0 && index < _CountApps())

	return (app_t*)fApps.ItemAt(index);
}


int32
MidiServerApp::_CountEndpoints()
{
	return fEndpoints.CountItems();
}


endpoint_t*
MidiServerApp::_EndpointAt(int32 index)
{
	ASSERT(index >= 0 && index < _CountEndpoints())

	return (endpoint_t*)fEndpoints.ItemAt(index);
}


int32
MidiServerApp::_CountConnections(endpoint_t* producer)
{
	ASSERT(producer != NULL)
	ASSERT(!producer->consumer)

	return producer->connections.CountItems();
}


endpoint_t*
MidiServerApp::_ConnectionAt(endpoint_t* producer, int32 index)
{
	ASSERT(producer != NULL)
	ASSERT(!producer->consumer)
	ASSERT(index >= 0 && index < _CountConnections(producer))

	return (endpoint_t*)producer->connections.ItemAt(index);
}


#ifdef DEBUG
void
MidiServerApp::_DumpApps()
{
	printf("*** START DumpApps\n");

	for (int32 t = 0; t < _CountApps(); ++t) {
		app_t* app = _AppAt(t);

		printf("\tapp %" B_PRId32 " (%p): team %" B_PRId32 "\n", t, app,
			app->messenger.Team());
	}

	printf("*** END DumpApps\n");
}


void
MidiServerApp::_DumpEndpoints()
{
	printf("*** START DumpEndpoints\n");

	for (int32 t = 0; t < _CountEndpoints(); ++t) {
		endpoint_t* endpoint = _EndpointAt(t);

		printf("\tendpoint %" B_PRId32 " (%p):\n", t, endpoint);
		printf("\t\tid %" B_PRId32 ", name '%s', %s, %s, app %p\n",
			endpoint->id, endpoint->name.String(),
			endpoint->consumer ? "consumer" : "producer",
			endpoint->registered ? "registered" : "unregistered",
			endpoint->app);
		printf("\t\tproperties: "); endpoint->properties.PrintToStream();

		if (endpoint->consumer)
			printf("\t\tport %" B_PRId32 ", latency %" B_PRIdBIGTIME "\n",
				endpoint->port, endpoint->latency);
		else {
			printf("\t\tconnections:\n");
			for (int32 k = 0; k < _CountConnections(endpoint); ++k) {
				endpoint_t* consumer = _ConnectionAt(endpoint, k);
				printf("\t\t\tid %" B_PRId32 " (%p)\n", consumer->id, consumer);
			}
		}
	}

	printf("*** END DumpEndpoints\n");
}
#endif	// DEBUG


//	#pragma mark -


int
main()
{
	status_t status;
	MidiServerApp app(status);

	if (status == B_OK)
		app.Run();

	return status == B_OK ? EXIT_SUCCESS : EXIT_FAILURE;
}
