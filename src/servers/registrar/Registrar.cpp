/*
 * Copyright 2001-2015, Haiku, Inc. All Rights Reserved.
 * Distributed under the terms of the MIT License.
 *
 * Authors:
 *		Ingo Weinhold, ingo_weinhold@gmx.de
 */

#include "Registrar.h"

#include <stdio.h>
#include <string.h>
#include <strings.h>
#include <syslog.h>
#include <unistd.h>

#include <exception>

#include <Application.h>
#include <Clipboard.h>
#include <FindDirectory.h>
#include <LaunchDaemonDefs.h>
#include <Message.h>
#include <MessengerPrivate.h>
#include <OS.h>
#include <Path.h>
#include <RegistrarDefs.h>
#include <RosterPrivate.h>
#include <system_info.h>

#include "AuthenticationManager.h"
#include "ClipboardHandler.h"
#include "Debug.h"
#include "EventQueue.h"
#include "MessageDeliverer.h"
#include "MessageEvent.h"
#include "MessageRunnerManager.h"
#include "MessagingService.h"
#include "MIMEManager.h"
#include "PackageWatchingManager.h"
#include "ShutdownProcess.h"
#include "TRoster.h"


/*!
	\class Registrar
	\brief The application class of the registrar.

	Glues the registrar services together and dispatches the roster messages.
*/

using std::nothrow;
using namespace BPrivate;

//! Name of the event queue.
static const char *kEventQueueName = "timer_thread";


/*!	\brief Creates the registrar application class.
	\param error Passed to the BServer constructor for returning an
		   error code.
*/
Registrar::Registrar(status_t* _error)
	:
	BServer(B_REGISTRAR_SIGNATURE, B_REGISTRAR_PORT_NAME, -1, false, _error),
	fRoster(NULL),
	fClipboardHandler(NULL),
	fMIMEManager(NULL),
	fEventQueue(NULL),
	fMessageRunnerManager(NULL),
	fShutdownProcess(NULL),
	fAuthenticationManager(NULL),
	fPackageWatchingManager(NULL)
{
	FUNCTION_START();

	set_thread_priority(find_thread(NULL), B_NORMAL_PRIORITY + 1);
}


/*!	\brief Frees all resources associated with the registrar.

	All registrar services, that haven't been shut down earlier, are
	terminated.
*/
Registrar::~Registrar()
{
	FUNCTION_START();
	Lock();
	fEventQueue->Die();
	delete fAuthenticationManager;
	delete fPackageWatchingManager;
	delete fMessageRunnerManager;
	delete fEventQueue;
	fMIMEManager->Lock();
	fMIMEManager->Quit();
	RemoveHandler(fClipboardHandler);
	delete fClipboardHandler;
	delete fRoster;
	// Invalidate the global be_roster, so that the BApplication destructor
	// won't dead-lock when sending a message to itself.
	BRoster::Private().SetTo(BMessenger(), BMessenger());
	FUNCTION_END();
}


/*!	\brief Overrides the super class version to dispatch roster specific
		   messages.
	\param message The message to be handled
*/
void
Registrar::MessageReceived(BMessage *message)
{
	try {
		_MessageReceived(message);
	} catch (std::exception& exception) {
		char buffer[1024];
		snprintf(buffer, sizeof(buffer),
			"Registrar::MessageReceived() caught exception: %s",
			exception.what());
		debugger(buffer);
	} catch (...) {
		debugger("Registrar::MessageReceived() caught unknown exception");
	}
}


/*!	\brief Overrides the super class version to initialize the registrar
		   services.
*/
void
Registrar::ReadyToRun()
{
	FUNCTION_START();

	// create message deliverer
	status_t error = MessageDeliverer::CreateDefault();
	if (error != B_OK) {
		FATAL("Registrar::ReadyToRun(): Failed to create the message "
			"deliverer: %s\n", strerror(error));
	}

	// create event queue
	fEventQueue = new EventQueue(kEventQueueName);

	// create authentication manager
	fAuthenticationManager = new AuthenticationManager;
	fAuthenticationManager->Init();

	// create roster
	fRoster = new TRoster;
	fRoster->Init();

	// create clipboard handler
	fClipboardHandler = new ClipboardHandler;
	AddHandler(fClipboardHandler);

	// create MIME manager
	fMIMEManager = new MIMEManager;
	fMIMEManager->Run();

	// create message runner manager
	fMessageRunnerManager = new MessageRunnerManager(fEventQueue);

	// init the global be_roster
	BRoster::Private().SetTo(be_app_messenger, BMessenger(NULL, fMIMEManager));

	// create the messaging service
	error = MessagingService::CreateDefault();
	if (error != B_OK) {
		ERROR("Registrar::ReadyToRun(): Failed to init messaging service "
			"(that's by design when running under R5): %s\n", strerror(error));
	}

	// create the package watching manager
	fPackageWatchingManager = new PackageWatchingManager;

	// Sanity check roster after team deletion
	BMessenger target(this);
	BMessenger::Private messengerPrivate(target);

	port_id port = messengerPrivate.Port();
	int32 token = messengerPrivate.Token();
	__start_watching_system(-1, B_WATCH_SYSTEM_TEAM_DELETION, port, token);
	fRoster->CheckSanity();
		// Clean up any teams that exited before we started watching

	_AskApplicationsToRegister();
	_ResumeShutdown();

	FUNCTION_END();
}


/*!	If the registrar was restarted after the previous one ended (crashed,
	or was killed), the applications that are running are not in the
	roster: ask them to register again. The BApplication objects do that
	when they get a B_REG_REGISTRAR_RESTARTED message. On a normal boot no
	application runs yet, and nothing is sent.

	An application's looper port is found by its name: the default one of
	BApplication, the one the roster creates for pre-registered
	applications, or one that the launch_daemon created for a job, which
	is named after the job's signature.
*/
void
Registrar::_AskApplicationsToRegister()
{
	int32 count = 0;
	team_info teamInfo;
	int32 teamCookie = 0;
	while (get_next_team_info(&teamCookie, &teamInfo) == B_OK) {
		if (teamInfo.team == B_SYSTEM_TEAM || teamInfo.team == Team())
			continue;

		port_info portInfo;
		int32 portCookie = 0;
		while (get_next_port_info(teamInfo.team, &portCookie, &portInfo)
				== B_OK) {
			if (strcmp(portInfo.name, "AppLooperPort") != 0
				&& strcmp(portInfo.name, B_SESSION_LAUNCH_DAEMON_PORT_NAME)
					!= 0
					// the user launch_daemon's
				&& strcmp(portInfo.name, B_LAUNCH_DAEMON_PORT_NAME) != 0
					// the system launch_daemon's: it doesn't register, but
					// checks for the jobs that ended without a registrar
				&& strcmp(portInfo.name, kRAppLooperPortName) != 0
				&& strncasecmp(portInfo.name, "x-vnd.", 6) != 0) {
				continue;
			}

			BMessenger messenger;
			BMessenger::Private(messenger).SetTo(teamInfo.team, portInfo.port,
				B_PREFERRED_TOKEN);
			BMessage message(B_REG_REGISTRAR_RESTARTED);
			if (messenger.SendMessage(&message, (BHandler*)NULL, 0) == B_OK)
				count++;
		}
	}

	if (count > 0) {
		syslog(LOG_NOTICE, "registrar: started while applications were "
			"running, asked %" B_PRId32 " of them to register again\n",
			count);
	}
}


/*!	\brief Overrides the super class version to avoid termination of the
		   registrar until the system shutdown.
*/
bool
Registrar::QuitRequested()
{
	FUNCTION_START();
	// The final registrar must not quit. At least not that easily. ;-)
	return BApplication::QuitRequested();
}


/*!	\brief Returns the registrar's event queue.
	\return The registrar's event queue.
*/
EventQueue*
Registrar::GetEventQueue() const
{
	return fEventQueue;
}


/*!	\brief Returns the Registrar application object.
	\return The Registrar application object.
*/
Registrar*
Registrar::App()
{
	return dynamic_cast<Registrar*>(be_app);
}


void
Registrar::_MessageReceived(BMessage *message)
{
	switch (message->what) {
		// general requests
		case B_REG_GET_MIME_MESSENGER:
		{
			PRINT("B_REG_GET_MIME_MESSENGER\n");
			BMessenger messenger(NULL, fMIMEManager);
			BMessage reply(B_REG_SUCCESS);
			reply.AddMessenger("messenger", messenger);
			message->SendReply(&reply);
			break;
		}

		case B_REG_GET_CLIPBOARD_MESSENGER:
		{
			PRINT("B_REG_GET_CLIPBOARD_MESSENGER\n");
			BMessenger messenger(fClipboardHandler);
			BMessage reply(B_REG_SUCCESS);
			reply.AddMessenger("messenger", messenger);
			message->SendReply(&reply);
			break;
		}

		// shutdown process
		case B_REG_SHUT_DOWN:
		{
			PRINT("B_REG_SHUT_DOWN\n");

			_HandleShutDown(message);
			break;
		}
		case B_REG_IS_SHUT_DOWN_IN_PROGRESS:
		{
			PRINT("B_REG_IS_SHUT_DOWN_IN_PROGRESS\n");

			_HandleIsShutDownInProgress(message);
			break;
		}
		case B_REG_TEAM_DEBUGGER_ALERT:
		{
			// The debug_server keeps a team that crashed during a shutdown
			// until its report is written. Reply before forwarding the
			// message: a forwarded message takes the reply duty along.
			BMessage reply(B_REG_SUCCESS);
			reply.AddBool("shutting down", fShutdownProcess != NULL);
			message->SendReply(&reply);

			if (fShutdownProcess != NULL)
				fShutdownProcess->PostMessage(message);
			break;
		}

		// roster requests
		case B_REG_ADD_APP:
			fRoster->HandleAddApplication(message);
			break;
		case B_REG_COMPLETE_REGISTRATION:
			fRoster->HandleCompleteRegistration(message);
			break;
		case B_REG_IS_APP_REGISTERED:
			fRoster->HandleIsAppRegistered(message);
			break;
		case B_REG_REMOVE_PRE_REGISTERED_APP:
			fRoster->HandleRemovePreRegApp(message);
			break;
		case B_REG_REMOVE_APP:
			fRoster->HandleRemoveApp(message);
			break;
		case B_REG_SET_THREAD_AND_TEAM:
			fRoster->HandleSetThreadAndTeam(message);
			break;
		case B_REG_SET_SIGNATURE:
			fRoster->HandleSetSignature(message);
			break;
		case B_REG_GET_APP_INFO:
			fRoster->HandleGetAppInfo(message);
			break;
		case B_REG_GET_APP_LIST:
			fRoster->HandleGetAppList(message);
			break;
		case B_REG_UPDATE_ACTIVE_APP:
			fRoster->HandleUpdateActiveApp(message);
			break;
		case B_REG_BROADCAST:
			fRoster->HandleBroadcast(message);
			break;
		case B_REG_START_WATCHING:
			fRoster->HandleStartWatching(message);
			break;
		case B_REG_STOP_WATCHING:
			fRoster->HandleStopWatching(message);
			break;
		case B_REG_GET_RECENT_DOCUMENTS:
			fRoster->HandleGetRecentDocuments(message);
			break;
		case B_REG_GET_RECENT_FOLDERS:
			fRoster->HandleGetRecentFolders(message);
			break;
		case B_REG_GET_RECENT_APPS:
			fRoster->HandleGetRecentApps(message);
			break;
		case B_REG_ADD_TO_RECENT_DOCUMENTS:
			fRoster->HandleAddToRecentDocuments(message);
			break;
		case B_REG_ADD_TO_RECENT_FOLDERS:
			fRoster->HandleAddToRecentFolders(message);
			break;
		case B_REG_ADD_TO_RECENT_APPS:
			fRoster->HandleAddToRecentApps(message);
			break;
		case B_REG_CLEAR_RECENT_DOCUMENTS:
			fRoster->ClearRecentDocuments();
			break;
		case B_REG_CLEAR_RECENT_FOLDERS:
			fRoster->ClearRecentFolders();
			break;
		case B_REG_CLEAR_RECENT_APPS:
			fRoster->ClearRecentApps();
			break;
		case B_REG_LOAD_RECENT_LISTS:
			fRoster->HandleLoadRecentLists(message);
			break;
		case B_REG_SAVE_RECENT_LISTS:
			fRoster->HandleSaveRecentLists(message);
			break;

		// message runner requests
		case B_REG_REGISTER_MESSAGE_RUNNER:
			fMessageRunnerManager->HandleRegisterRunner(message);
			break;
		case B_REG_UNREGISTER_MESSAGE_RUNNER:
			fMessageRunnerManager->HandleUnregisterRunner(message);
			break;
		case B_REG_SET_MESSAGE_RUNNER_PARAMS:
			fMessageRunnerManager->HandleSetRunnerParams(message);
			break;
		case B_REG_GET_MESSAGE_RUNNER_INFO:
			fMessageRunnerManager->HandleGetRunnerInfo(message);
			break;

		// package watching requests
		case B_REG_PACKAGE_START_WATCHING:
		case B_REG_PACKAGE_STOP_WATCHING:
			fPackageWatchingManager->HandleStartStopWatching(message);
			break;
		case B_PACKAGE_UPDATE:
			fPackageWatchingManager->NotifyWatchers(message);
			break;

		// internal messages
		case B_SYSTEM_OBJECT_UPDATE:
		{
			team_id team = (team_id)message->GetInt32("team", -1);
			if (team >= 0 && message->GetInt32("opcode", 0) == B_TEAM_DELETED)
				fRoster->HandleRemoveApp(message);
			break;
		}
		case B_REG_SHUTDOWN_FINISHED:
			// the shutdown was cancelled (or failed)
			_RemoveShutdownState();
			if (fShutdownProcess) {
				fShutdownProcess->PostMessage(B_QUIT_REQUESTED,
					fShutdownProcess);
				fShutdownProcess = NULL;
			}
			break;

		case kMsgAppServerStarted:
		{
			fRoster->HandleAppServerStarted(message);

			// Don't pass this message on to our BApplication, as that may deadlock.
			break;
		}

		default:
			BApplication::MessageReceived(message);
			break;
	}
}


/*!	\brief Handle a shut down request message.
	\param request The request to be handled.
*/
void
Registrar::_HandleShutDown(BMessage *request)
{
	status_t error = B_OK;

	// check, whether we're already shutting down
	if (fShutdownProcess)
		error = B_SHUTTING_DOWN;

	bool needsReply = true;
	if (error == B_OK) {
		// create a ShutdownProcess
		fShutdownProcess = new(nothrow) ShutdownProcess(fRoster, fEventQueue);
		if (fShutdownProcess) {
			error = fShutdownProcess->Init(request);
			if (error == B_OK) {
				// (the request belongs to the shutdown process once it runs)
				_SaveShutdownState(request->GetBool("reboot", false));
				DetachCurrentMessage();
				fShutdownProcess->Run();
				needsReply = false;
			} else {
				delete fShutdownProcess;
				fShutdownProcess = NULL;
			}
		} else
			error = B_NO_MEMORY;
	}

	if (needsReply)
		ShutdownProcess::SendReply(request, error);
}


/*!	\brief Handle a is shut down in progress request message.
	\param request The request to be handled.
*/
void
Registrar::_HandleIsShutDownInProgress(BMessage *request)
{
	BMessage reply(B_REG_SUCCESS);
	reply.AddBool("in-progress", fShutdownProcess != NULL);
	request->SendReply(&reply);
}


//	#pragma mark -


/*!	\brief Creates and runs the registrar application.

	The main thread is renamed.

	\return 0.
*/
int
main()
{
	FUNCTION_START();

	// Create the global be_clipboard manually -- it will not work, since it
	// wants to talk to the registrar in its constructor, but it doesn't have
	// to and we would otherwise deadlock when initializing our GUI in the
	// app thread.
	be_clipboard = new BClipboard(NULL);

	// create and run the registrar application
	status_t error;
	Registrar *app = new Registrar(&error);
	if (error != B_OK) {
		fprintf(stderr, "REG: Failed to create the BApplication: %s\n",
			strerror(error));
		return 1;
	}

	// rename the main thread
	rename_thread(find_thread(NULL), "roster");

	PRINT("app->Run()...\n");

	try {
		app->Run();
	} catch (std::exception& exception) {
		char buffer[1024];
		snprintf(buffer, sizeof(buffer),
			"registrar main() caught exception: %s", exception.what());
		debugger(buffer);
	} catch (...) {
		debugger("registrar main() caught unknown exception");
	}

	PRINT("delete app...\n");
	delete app;

	FUNCTION_END();
	return 0;
}


// #pragma mark - shutdown state


/*!	The file that says that a shutdown is in progress, so that a registrar
	restarted after a crash during the shutdown can resume it. It holds the
	boot time of the system (a file from an earlier boot is stale) and
	whether to reboot.
*/
static status_t
get_shutdown_state_path(BPath& path)
{
	status_t error = find_directory(B_SYSTEM_VAR_DIRECTORY, &path, true);
	if (error == B_OK)
		error = path.Append("registrar_shutdown_state");
	return error;
}


void
Registrar::_SaveShutdownState(bool reboot)
{
	BPath path;
	if (get_shutdown_state_path(path) != B_OK)
		return;

	system_info info;
	get_system_info(&info);

	FILE* file = fopen(path.Path(), "w");
	if (file == NULL)
		return;
	fprintf(file, "%" B_PRId64 " %d\n", info.boot_time, reboot ? 1 : 0);
	fclose(file);
}


void
Registrar::_RemoveShutdownState()
{
	BPath path;
	if (get_shutdown_state_path(path) == B_OK)
		unlink(path.Path());
}


/*!	If the previous registrar died during a shutdown of this boot, finish
	the shutdown, without asking the user again: otherwise the system is
	left half shut down, with no way to finish or cancel it.
*/
void
Registrar::_ResumeShutdown()
{
	BPath path;
	if (get_shutdown_state_path(path) != B_OK)
		return;

	FILE* file = fopen(path.Path(), "r");
	if (file == NULL)
		return;
	int64 bootTime = -1;
	int reboot = 0;
	int count = fscanf(file, "%" B_SCNd64 " %d", &bootTime, &reboot);
	fclose(file);

	system_info info;
	get_system_info(&info);
	if (count != 2 || bootTime != info.boot_time) {
		// left behind by an earlier boot
		unlink(path.Path());
		return;
	}

	syslog(LOG_NOTICE, "registrar: resuming the %s that was in progress\n",
		reboot != 0 ? "reboot" : "shutdown");

	// Give the running applications time to register with us again, so
	// that they are asked to quit, instead of being killed.
	BMessage* request = new(std::nothrow) BMessage(B_REG_SHUT_DOWN);
	if (request == NULL)
		return;
	request->AddBool("reboot", reboot != 0);
	request->AddBool("confirm", false);
	request->AddBool("synchronous", false);
	thread_id thread = spawn_thread(&_ResumeShutdownThread, "resume shutdown",
		B_NORMAL_PRIORITY, request);
	if (thread < 0 || resume_thread(thread) != B_OK)
		delete request;
}


/*static*/ status_t
Registrar::_ResumeShutdownThread(void* data)
{
	BMessage* request = (BMessage*)data;
	snooze(3000000);
	App()->PostMessage(request);
	delete request;
	return B_OK;
}
