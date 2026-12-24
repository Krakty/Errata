/*
 * Copyright 2015-2026, Axel Dörfler, axeld@pinc-software.de.
 * Distributed under the terms of the MIT License.
 */


#include "LaunchDaemon.h"

#include <map>
#include <set>
#include <strings.h>

#include <errno.h>
#include <grp.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <syslog.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <Directory.h>
#include <driver_settings.h>
#include <MessageQueue.h>
#include <Entry.h>
#include <File.h>
#include <FindDirectory.h>
#include <image.h>
#include <OS.h>
#include <ObjectList.h>
#include <Path.h>
#include <PathFinder.h>
#include <Server.h>

#include <AppMisc.h>
#include <launch.h>
#include <LaunchDaemonDefs.h>
#include <LaunchRosterPrivate.h>
#include <locks.h>
#include <MessagePrivate.h>
#include <MessengerPrivate.h>
#include <RegistrarDefs.h>
#include <RosterPrivate.h>
#include <syscalls.h>
#include <system_info.h>

#include "multiuser_utils.h"

#include "Conditions.h"
#include "Events.h"
#include "InitRealTimeClockJob.h"
#include "InitSharedMemoryDirectoryJob.h"
#include "InitTemporaryDirectoryJob.h"
#include "Job.h"
#include "Log.h"
#include "SettingsParser.h"
#include "Target.h"
#include "Utility.h"
#include "Worker.h"
#include "WorkQueue.h"


#ifdef DEBUG
#	define TRACE(x, ...) debug_printf(x, __VA_ARGS__)
#	define TRACE_ONLY
#else
#	define TRACE(x, ...) ;
#	define TRACE_ONLY __attribute__((unused))
#endif


using namespace ::BPrivate;
using namespace BSupportKit;
using BSupportKit::BPrivate::JobQueue;


#ifndef TEST_MODE
static const char* kLaunchDirectory = "launch";
static const char* kUserLaunchDirectory = "user_launch";
#endif

// How long the system launch_daemon waits for a user launch_daemon to
// answer a query it passes on (targets, jobs, log). A thread waits for the
// answer, not the looper, which every team needs to find its servers.
static const bigtime_t kSessionDaemonTimeout = 5000000;

// How long to wait for the registrar where its answer isn't essential. The
// registrar may not run at all: it is a service that can end, and it is
// restarted with a delay when it keeps ending.
static const bigtime_t kRegistrarTimeout = 2000000;

// How long after the event of a launched target was triggered again (the
// app_server was restarted) a job of the target that is killed counts as
// taken down by that.
static const bigtime_t kRelaunchKilledJobsTime = 60000000;


enum launch_options {
	FORCE_NOW		= 0x01,
	TRIGGER_DEMAND	= 0x02
};


class Session {
public:
								Session(uid_t user, const BMessenger& target);

			uid_t				User() const
									{ return fUser; }
			const BMessenger&	Daemon() const
									{ return fDaemon; }

private:
			uid_t				fUser;
			BMessenger			fDaemon;
};


/*!	This class is the connection between the external events that are part of
	a job, and the external event source.

	There is one object per registered event source, and it keeps all jobs that
	reference the event as listeners. If the event source triggers the event,
	the object will be used to trigger the jobs.
*/
class ExternalEventSource {
public:
								ExternalEventSource(BMessenger& source,
									const char* ownerName,
									const char* name, uint32 flags);
								~ExternalEventSource();

			const BMessenger&	Source() const
									{ return fSource; }

			const char*			Name() const;
			const char*			OwnerName() const;
			uint32				Flags() const
									{ return fFlags; }

			void				Trigger();
			bool				StickyTriggered() const
									{ return fStickyTriggered; }
			void				ResetSticky();

			status_t			AddDestination(Event* event);
			void				RemoveDestination(Event* event);

private:
			BMessenger			fSource;
			BString				fName, fOwnerName;
			uint32				fFlags;
			BObjectList<Event>	fDestinations;
			bool				fStickyTriggered;
};


typedef std::map<BString, Job*> JobMap;
typedef std::map<uid_t, Session*> SessionMap;
typedef std::map<BString, Target*> TargetMap;
typedef std::map<BString, ExternalEventSource*> EventMap;
typedef std::map<team_id, Job*> TeamMap;

// A request that waits for the answer of the session's launch_daemon
struct PendingSessionRequest {
	BMessage*	message;
	BMessage	partialReply;
	bigtime_t	deadline;
		// when the answer is no longer to be expected
};
typedef std::map<int32, PendingSessionRequest*> SessionRequestMap;


class LaunchDaemon : public BServer, public Finder, public ConditionContext,
	public EventRegistrator, public TeamListener {
public:
								LaunchDaemon(bool userMode, status_t& error);
	virtual						~LaunchDaemon();

	virtual	Job*				FindJob(const char* name) const;
	virtual	Target*				FindTarget(const char* name) const;
			Session*			FindSession(uid_t user) const;

	// ConditionContext
	virtual	bool				IsSafeMode() const;
	virtual	bool				BootVolumeIsReadOnly() const;

	// EventRegistrator
	virtual	status_t			RegisterExternalEvent(Event* event,
									const char* name,
									const BStringList& arguments);
	virtual	void				UnregisterExternalEvent(Event* event,
									const char* name);

	// TeamListener
	virtual	void				TeamLaunched(Job* job, status_t status);

			struct _RegistrarWatch {
				LaunchDaemon*	daemon;
				team_id			team;
			};
	static	status_t			_WatchRegistrar(void* data);

			status_t			PostInternal(const BMessage& message);
			status_t			WakeForInternal();

	virtual	void				ReadyToRun();
	virtual	void				MessageReceived(BMessage* message);
	virtual	void				DispatchMessage(BMessage* message,
									BHandler* handler);

private:
			void				_CheckTeams();
			void				_RestartJob(Job* job, bigtime_t delay);
			void				_RelaunchKilledJobs(Target* target);
			bool				_IsAnsweredToUs(BMessage* message);
			bool				_GetSender(BMessage* message, team_id& _team,
									uid_t& _user);
			bool				_MayControl(BMessage* message, uid_t owner);
			bool				_IsForAnotherSession(BMessage* message);
			bool				_IsFromRegistrar(BMessage* message);
			bool				_IsRegistrarTeam(team_id team);
			bool				_IsOwnPort(port_id port) const;
			status_t			_SendToSession(Session* session,
									BMessage* message);
			bool				_MayChangeEvent(BMessage* message,
									uid_t user);
			bool				_MayChangeEventOf(BMessage* message,
									const char* ownerName);
			void				_Refuse(BMessage* message);
			void				_NoteRefused(BMessage* message,
									const char* why);
			void				_HandleInternalMessages();
			void				_HandleInternal(BMessage* message);
			void				_HandleSessionReply(BMessage* message);
			void				_ExpireSessionRequests();
			status_t			_SendSessionRequest(Session* session,
									BMessage& request,
									const BMessage* partialReply = NULL);
			void				_SendLaunchTargets(BMessage* message,
									status_t status, BMessage& reply);
			void				_SendLaunchJobs(BMessage* message,
									status_t status, BMessage& reply);
			void				_HandleGetLaunchData(BMessage* message);
			void				_HandleLaunchTarget(BMessage* message);
			void				_HandleStopLaunchTarget(BMessage* message);
			void				_HandleLaunchJob(BMessage* message);
			void				_HandleEnableLaunchJob(BMessage* message);
			void				_HandleStopLaunchJob(BMessage* message);
			void				_HandleLaunchSession(BMessage* message);
			void				_HandleRegisterSessionDaemon(BMessage* message);
			void				_HandleRegisterLaunchEvent(BMessage* message);
			void				_HandleUnregisterLaunchEvent(BMessage* message);
			void				_HandleNotifyLaunchEvent(BMessage* message);
			void				_HandleResetStickyLaunchEvent(
									BMessage* message);
			void				_HandleGetLaunchTargets(BMessage* message);
			void				_HandleGetLaunchTargetInfo(BMessage* message);
			void				_HandleGetLaunchJobs(BMessage* message);
			void				_HandleGetLaunchJobInfo(BMessage* message);
			void				_HandleGetLaunchLog(BMessage* message);
			uid_t				_GetUserID(BMessage* message);

			void				_ReadPaths(const BStringList& paths);
			void				_ReadEntry(const char* context, BEntry& entry);
			void				_ReadDirectory(const char* context,
									BEntry& directory);
			status_t			_ReadFile(const char* context, BEntry& entry);

			void				_AddJobs(Target* target, BMessage& message);
			void				_AddTargets(BMessage& message);
			void				_AddRunTargets(BMessage& message);
			void				_AddRunTargets(BMessage& message,
									const char* name);
			void				_AddJob(Target* target, bool service,
									BMessage& message);
			void				_InitJobs(Target* target);
			void				_LaunchJobs(Target* target,
									bool forceNow = false);
			void				_StopJobs(Target* target, bool force);
			bool				_CanLaunchJob(Job* job, uint32 options,
									bool testOnly = false);
			bool				_CanLaunchJobRequirements(Job* job,
									uint32 options);
			bool				_LaunchJob(Job* job, uint32 options = 0);
			void				_StopJob(Job* job, bool force);
			void				_AddTarget(Target* target);
			void				_SetCondition(BaseJob* job,
									const BMessage& message);
			void				_SetEvent(BaseJob* job,
									const BMessage& message);
			void				_SetEnvironment(BaseJob* job,
									const BMessage& message);

			ExternalEventSource*
								_FindExternalEventSource(const char* owner,
									const char* name) const;
			void				_ResolveExternalEvents(
									ExternalEventSource* event,
									const BString& name);
			void				_GetBaseJobInfo(BaseJob* job, BMessage& info);
			void				_ForwardEventMessage(uid_t user,
									BMessage* message);

			status_t			_StartSession(const char* login);

			void				_RetrieveKernelOptions();
			void				_SetupEnvironment();
			void				_InitSystem();
			void				_AddInitJob(BJob* job);

private:
			Log					fLog;
			JobMap				fJobs;
			TargetMap			fTargets;
			BStringList			fRunTargets;
			EventMap			fEvents;
			JobQueue			fJobQueue;
			SessionMap			fSessions;
			SessionRequestMap	fSessionRequests;
			int32				fNextSessionRequest;
			int32				fRefusedMessages;
			BMessageQueue		fInternalQueue;
			int32				fInternalWakePending;
			MainWorker*			fMainWorker;
			Target*				fInitTarget;
			TeamMap				fTeams;
			mutex				fTeamsLock;
			team_id				fRegistrarTeams[8];
				// the teams the registrar has been launched as, the
				// last ones (under fTeamsLock)
			int32				fRegistrarTeamCount;
			bool				fSafeMode;
			bool				fReadOnlyBootVolume;
			bool				fUserMode;
};


static const char* const kRegistrarJobName = "x-vnd.haiku-registrar";


static const char*
get_leaf(const char* signature)
{
	if (signature == NULL)
		return NULL;

	const char* separator = strrchr(signature, '/');
	if (separator != NULL)
		return separator + 1;

	return signature;
}


// #pragma mark -


Session::Session(uid_t user, const BMessenger& daemon)
	:
	fUser(user),
	fDaemon(daemon)
{
}


// #pragma mark -


ExternalEventSource::ExternalEventSource(BMessenger& source,
	const char* ownerName, const char* name, uint32 flags)
	:
	fSource(source),
	fName(name),
	fOwnerName(ownerName),
	fFlags(flags),
	fDestinations(5),
	fStickyTriggered(false)
{
}


ExternalEventSource::~ExternalEventSource()
{
}


const char*
ExternalEventSource::Name() const
{
	return fName.String();
}


const char*
ExternalEventSource::OwnerName() const
{
	return fOwnerName.String();
}


void
ExternalEventSource::Trigger()
{
	for (int32 index = 0; index < fDestinations.CountItems(); index++)
		Events::TriggerExternalEvent(fDestinations.ItemAt(index));

	if ((fFlags & B_STICKY_EVENT) != 0)
		fStickyTriggered = true;
}


void
ExternalEventSource::ResetSticky()
{
	if ((fFlags & B_STICKY_EVENT) != 0)
		fStickyTriggered = false;

	for (int32 index = 0; index < fDestinations.CountItems(); index++)
		Events::ResetStickyExternalEvent(fDestinations.ItemAt(index));
}


status_t
ExternalEventSource::AddDestination(Event* event)
{
	if (fStickyTriggered)
		Events::TriggerExternalEvent(event);

	if (fDestinations.AddItem(event))
		return B_OK;

	return B_NO_MEMORY;
}


void
ExternalEventSource::RemoveDestination(Event* event)
{
	fDestinations.RemoveItem(event);
}


// #pragma mark -


LaunchDaemon::LaunchDaemon(bool userMode, status_t& error)
	:
	BServer(kLaunchDaemonSignature, NULL,
		create_port(B_LOOPER_PORT_DEFAULT_CAPACITY,
			userMode ? B_SESSION_LAUNCH_DAEMON_PORT_NAME
				: B_LAUNCH_DAEMON_PORT_NAME), false, &error),
	fJobQueue(false),
	fNextSessionRequest(0),
	fRefusedMessages(0),
	fInternalWakePending(0),
	fInitTarget(userMode ? NULL : new Target("init")),
	fRegistrarTeamCount(0),
#ifdef TEST_MODE
	fUserMode(true)
#else
	fUserMode(userMode)
#endif
{
	mutex_init(&fTeamsLock, "teams lock");

#ifdef TEST_MODE
	// The launch_daemon of the tests has not launched a registrar. A test
	// names the team it is to take for one (itself), to see what such a
	// team is refused.
	const char* registrar = getenv("TEST_LAUNCH_DAEMON_REGISTRAR_TEAM");
	if (registrar != NULL)
		fRegistrarTeams[fRegistrarTeamCount++] = atoi(registrar);
#endif

	fMainWorker = new MainWorker(fJobQueue);
	fMainWorker->Init();

	if (fInitTarget != NULL)
		_AddTarget(fInitTarget);

	// We may not be able to talk to the registrar
	if (!fUserMode)
		BRoster::Private().SetWithoutRegistrar(true);
}


LaunchDaemon::~LaunchDaemon()
{
}


Job*
LaunchDaemon::FindJob(const char* name) const
{
	if (name == NULL)
		return NULL;

	JobMap::const_iterator found = fJobs.find(BString(name).ToLower());
	if (found != fJobs.end())
		return found->second;

	return NULL;
}


Target*
LaunchDaemon::FindTarget(const char* name) const
{
	if (name == NULL)
		return NULL;

	TargetMap::const_iterator found = fTargets.find(BString(name).ToLower());
	if (found != fTargets.end())
		return found->second;

	return NULL;
}


Session*
LaunchDaemon::FindSession(uid_t user) const
{
	SessionMap::const_iterator found = fSessions.find(user);
	if (found != fSessions.end())
		return found->second;

	return NULL;
}


bool
LaunchDaemon::IsSafeMode() const
{
	return fSafeMode;
}


bool
LaunchDaemon::BootVolumeIsReadOnly() const
{
	return fReadOnlyBootVolume;
}


status_t
LaunchDaemon::RegisterExternalEvent(Event* event, const char* name,
	const BStringList& arguments)
{
	status_t status TRACE_ONLY = B_NAME_NOT_FOUND;
	for (EventMap::iterator iterator = fEvents.begin();
			iterator != fEvents.end(); iterator++) {
		ExternalEventSource* eventSource = iterator->second;
		Event* externalEvent = Events::ResolveExternalEvent(event,
			eventSource->Name(), eventSource->Flags());
		if (externalEvent != NULL) {
			status = eventSource->AddDestination(event);
			break;
		}
	}

	TRACE("Register external event '%s': %" B_PRId32 "\n", name, status);

	// Even if we failed to find a matching source, we do not want to return an error,
	// as that will be propagated up the chain and prevent this job from being instantiated.
	// Jobs will be re-scanned later for unregistered external events.
	return B_OK;
}


void
LaunchDaemon::UnregisterExternalEvent(Event* event, const char* name)
{
	for (EventMap::iterator iterator = fEvents.begin();
			iterator != fEvents.end(); iterator++) {
		ExternalEventSource* eventSource = iterator->second;
		Event* externalEvent = Events::ResolveExternalEvent(event,
			eventSource->Name(), eventSource->Flags());
		if (externalEvent != NULL) {
			eventSource->RemoveDestination(event);
			break;
		}
	}
}


void
LaunchDaemon::TeamLaunched(Job* job, status_t status)
{
	fLog.JobLaunched(job, status);

	const bool isRegistrar = status == B_OK && job->Team() >= 0
		&& strcasecmp(job->Name(), kRegistrarJobName) == 0;

	MutexLocker locker(fTeamsLock);
	fTeams.insert(std::make_pair(job->Team(), job));
	if (isRegistrar) {
		// (also the ones that have ended: what they have sent may still
		// be in the port, see _IsRegistrarTeam())
		const int32 count = B_COUNT_OF(fRegistrarTeams);
		fRegistrarTeams[fRegistrarTeamCount++ % count] = job->Team();
	}
	locker.Unlock();

	if (isRegistrar) {
		// The kernel delivers its notifications through the registrar,
		// including the one that a team has been deleted. When the
		// registrar itself ends, that notification is never delivered:
		// wait for it here instead, so that it gets restarted.
		_RegistrarWatch* watch = new(std::nothrow) _RegistrarWatch;
		if (watch != NULL) {
			watch->daemon = this;
			watch->team = job->Team();
			thread_id thread = spawn_thread(&_WatchRegistrar,
				"registrar watch", B_LOW_PRIORITY, watch);
			if (thread < 0 || resume_thread(thread) != B_OK)
				delete watch;
		}
	}
}


/*static*/ status_t
LaunchDaemon::_WatchRegistrar(void* data)
{
	_RegistrarWatch* watch = (_RegistrarWatch*)data;

	status_t exitStatus = B_OK;
	status_t status;
	do {
		status = wait_for_thread(watch->team, &exitStatus);
	} while (status == B_INTERRUPTED);

	BMessage message(B_SYSTEM_OBJECT_UPDATE);
	message.AddInt32("opcode", B_TEAM_DELETED);
	message.AddInt32("team", watch->team);
	if (status == B_OK)
		message.AddInt32("exit status", exitStatus);
	BMessenger(watch->daemon).SendMessage(&message);

	delete watch;
	return B_OK;
}


void
LaunchDaemon::ReadyToRun()
{
	_RetrieveKernelOptions();
	_SetupEnvironment();

	fReadOnlyBootVolume = Utility::IsReadOnlyVolume("/boot");
	if (fReadOnlyBootVolume)
		Utility::BlockMedia("/boot", true);

	if (fUserMode) {
#ifndef TEST_MODE
		BLaunchRoster roster;
		BLaunchRoster::Private(roster).RegisterSessionDaemon(this);
#endif	// TEST_MODE
	} else
		_InitSystem();

	BStringList paths;
#ifdef TEST_MODE
	paths.Add("/boot/home/test_launch");
#else
	if (fUserMode) {
		// System-wide user specific jobs
		BPathFinder::FindPaths(B_FIND_PATH_DATA_DIRECTORY, kUserLaunchDirectory,
			B_FIND_PATHS_SYSTEM_ONLY, paths);
		_ReadPaths(paths);

		// The same, from packages installed in the home hierarchy: a
		// package puts its file into $dataDir/user_launch, wherever it is
		// installed.
		BPathFinder::FindPaths(B_FIND_PATH_DATA_DIRECTORY, kUserLaunchDirectory,
			B_FIND_PATHS_USER_ONLY, paths);
		_ReadPaths(paths);
	}

	BPathFinder::FindPaths(B_FIND_PATH_DATA_DIRECTORY, kLaunchDirectory,
		fUserMode ? B_FIND_PATHS_USER_ONLY : B_FIND_PATHS_SYSTEM_ONLY, paths);
	_ReadPaths(paths);

	if (fUserMode) {
		BPathFinder::FindPaths(B_FIND_PATH_SETTINGS_DIRECTORY,
			kUserLaunchDirectory, B_FIND_PATHS_SYSTEM_ONLY, paths);
		_ReadPaths(paths);
	}

	BPathFinder::FindPaths(B_FIND_PATH_SETTINGS_DIRECTORY, kLaunchDirectory,
		fUserMode ? B_FIND_PATHS_USER_ONLY : B_FIND_PATHS_SYSTEM_ONLY, paths);
#endif	// TEST_MODE
	_ReadPaths(paths);

	BMessenger target(this);
	BMessenger::Private messengerPrivate(target);
	port_id port = messengerPrivate.Port();
	int32 token = messengerPrivate.Token();
	__start_watching_system(-1, B_WATCH_SYSTEM_TEAM_DELETION, port, token);

	_InitJobs(NULL);
	_LaunchJobs(NULL);

	// Launch run targets; those that wait for an event are launched when
	// it triggers
	for (int32 index = 0; index < fRunTargets.CountStrings(); index++) {
		Target* target = FindTarget(fRunTargets.StringAt(index));
		if (target != NULL) {
			target->SetRequested(true);
			_LaunchJobs(target);
		}
	}

	if (fUserMode)
		be_roster->StartWatching(this, B_REQUEST_LAUNCHED);
}


// BMessageRunner (and anything else routed through BRoster::Private(),
// which always targets the global be_roster) cannot be used here: the
// *system* launch_daemon tells be_roster SetWithoutRegistrar(true) in its
// own constructor, since the registrar isn't necessarily reachable yet --
// be_roster's fMessenger is simply never pointed at it, so
// BMessageRunner::StartSending()'s BRoster::Private().SendTo() always
// returns B_BAD_VALUE there. A plain thread that snoozes and then posts
// straight to this BLooper's own port has no such dependency.
struct _DeferredRestart {
	LaunchDaemon*	daemon;
	BString			name;
	bigtime_t		delay;
	uint32			generation;
	bool			askRegistrar;
};


/*!	Asks the registrar whether the system is shutting down.

	Must not be called by the looper thread, or with a lock held: this waits
	for the launch_daemon (for the system launch_daemon, that is the caller's
	own looper) to find the registrar, and for the registrar. It doesn't wait
	for long, though. A registrar that isn't running, as while it is being
	restarted, or doesn't answer, can't shut down the system either.
*/
static bool
is_shutdown_in_progress()
{
	BMessenger daemon;
	port_id daemonPort = ::BPrivate::get_launch_daemon_port();
	port_info portInfo;
	if (daemonPort < 0 || get_port_info(daemonPort, &portInfo) != B_OK)
		return false;
	BMessenger::Private(daemon).SetTo(portInfo.team, daemonPort,
		B_PREFERRED_TOKEN);

	// BRoster and BLaunchRoster launch a registrar that doesn't run, also
	// when its restart is to be delayed, and wait until it has been
	// launched, however long that takes.
	BMessage request(B_GET_LAUNCH_DATA);
	BMessage data;
	if (request.AddString("name", B_REGISTRAR_SIGNATURE) != B_OK
		|| request.AddInt32("user", getuid()) != B_OK
		|| request.AddBool("running only", true) != B_OK
		|| daemon.SendMessage(&request, &data, kRegistrarTimeout,
			kRegistrarTimeout) != B_OK
		|| data.what != (uint32)B_OK) {
		return false;
	}

	BMessenger registrar;
	BMessenger::Private(registrar).SetTo(data.GetInt32("team", -1),
		data.GetInt32("port", -1), B_PREFERRED_TOKEN);

	BMessage shutdownRequest(B_REG_IS_SHUT_DOWN_IN_PROGRESS);
	BMessage reply;
	if (registrar.SendMessage(&shutdownRequest, &reply, kRegistrarTimeout,
			kRegistrarTimeout) != B_OK
		|| reply.what != B_REG_SUCCESS) {
		return false;
	}

	return reply.GetBool("in-progress", false);
}


/*!	Limits the number of threads of a kind. The threads that wait for
	somebody else on behalf of a request (for the registrar, which may not
	run, or for a session's launch_daemon, which may not answer) are
	started by messages anybody can send, as often as they like.
*/
struct ThreadLimit {
	int32	count;
	int32	max;

	bool Acquire()
	{
		if (atomic_add(&count, 1) < max)
			return true;
		atomic_add(&count, -1);
		return false;
	}

	void Release()
	{
		atomic_add(&count, -1);
	}
};

static ThreadLimit sSessionRequestThreads = { 0, 16 };

// What asks the registrar on behalf of a message, see below, is done by a
// few threads each, and waits for one of them when all are busy: it is
// done later then, but it is done.
static WorkQueue sDefaultPortUpdates("default port update", 8, 4096);
static WorkQueue sStopRequests("stop job", 8, 4096);


/*!	Hands a message of the launch_daemon to itself: what one of its
	threads has found out, or an event that was triggered. See
	LaunchDaemon::PostInternal().
*/
status_t
post_internal_message(const BMessage& message)
{
	LaunchDaemon* daemon = dynamic_cast<LaunchDaemon*>(be_app);
	if (daemon == NULL)
		return B_NO_INIT;

	return daemon->PostInternal(message);
}


static status_t
deferred_restart_thread(void* data)
{
	_DeferredRestart* restart = (_DeferredRestart*)data;

	if (restart->delay > 0)
		snooze(restart->delay);

	// A shutdown may have started, also during the delay: the services it
	// ends are not to be launched again.
	if (!restart->askRegistrar || !is_shutdown_in_progress()) {
		BMessage message(kMsgRestartJob);
		message.AddString("name", restart->name);
		message.AddUInt32("generation", restart->generation);
		status_t status = restart->daemon->PostInternal(message);
		if (status != B_OK) {
			fprintf(stderr, "launch_daemon: could not post deferred restart "
				"for \"%s\": %s\n", restart->name.String(),
				strerror(status));
		}
	}

	delete restart;
	return B_OK;
}


// The registrar is asked for the port of an application that was launched,
// and whether a job to be stopped is an application that can be asked to
// quit. Like the question for a shutdown, that is left to a thread: the
// registrar is a service like the others, and while it doesn't run, a
// BRoster waits for it.
class DefaultPortUpdate : public WorkQueue::Item {
public:
	DefaultPortUpdate(LaunchDaemon* daemon, const char* name, team_id team,
		bool tracked)
		:
		fDaemon(daemon),
		fName(name),
		fTeam(team),
		fTracked(tracked)
	{
	}

	virtual void Do()
	{
		app_info info;
		if (be_roster->GetRunningAppInfo(fTeam, &info) != B_OK)
			return;

		BMessage message(kMsgUpdateDefaultPort);
		message.AddString("name", fName);
		message.AddInt32("team", fTeam);
		message.AddInt32("port", info.port);
		message.AddBool("tracked", fTracked);
		fDaemon->PostInternal(message);
	}

	virtual bool IsSameAs(const WorkQueue::Item* _other) const
	{
		// (asking again for the same team of the same job, before the
		// first question was even put, would get the same answer)
		const DefaultPortUpdate* other
			= dynamic_cast<const DefaultPortUpdate*>(_other);
		return other != NULL && other->fTeam == fTeam
			&& other->fTracked == fTracked && other->fName == fName;
	}

private:
	LaunchDaemon*	fDaemon;
	BString			fName;
	team_id			fTeam;
	bool			fTracked;
};


class StopRequest : public WorkQueue::Item {
public:
	StopRequest(team_id team, port_id defaultPort, int32 token)
		:
		fTeam(team),
		fDefaultPort(defaultPort),
		fToken(token)
	{
	}

	virtual void Do()
	{
		// Be nice first, and send a simple quit message
		BMessenger messenger;
		if (Job::GetMessenger(fTeam, fDefaultPort, fToken, messenger)
				== B_OK) {
			BMessage request(B_QUIT_REQUESTED);
			messenger.SendMessage(&request);

			// TODO: wait a bit before going further
		} else {
			// TODO: allow custom shutdown

			send_signal(fTeam, SIGTERM);
			// TODO: this would be the next step, again, after a delay
			//send_signal(fTeam, SIGKILL);
		}
	}

	virtual bool IsSameAs(const WorkQueue::Item* _other) const
	{
		const StopRequest* other = dynamic_cast<const StopRequest*>(_other);
		return other != NULL && other->fTeam == fTeam;
	}

private:
	team_id			fTeam;
	port_id			fDefaultPort;
	int32			fToken;
};


// The system launch_daemon passes the requests for the lists of targets and
// jobs and for the log on to the session's launch_daemon, and adds what it
// knows itself to the answer. A thread waits for that answer and posts it
// to the looper, which then replies to the request it has kept. The looper
// doesn't wait: it has to answer B_GET_LAUNCH_DATA, which every BRoster and
// every BMessenger made from a signature needs, and the session's
// launch_daemon may itself be waiting for one of those.
struct _SessionRequest {
	LaunchDaemon*	daemon;
	BMessenger		session;
	BMessage		request;
	int32			id;
};


static status_t
session_request_thread(void* data)
{
	_SessionRequest* request = (_SessionRequest*)data;

	BMessage reply;
	status_t status = request->session.SendMessage(&request->request, &reply,
		kSessionDaemonTimeout, kSessionDaemonTimeout);

	BMessage message(kMsgSessionReply);
	message.AddInt32("id", request->id);
	message.AddInt32("status", status);
	if (status == B_OK)
		message.AddMessage("reply", &reply);

	// Somebody waits for this: try again for some seconds when it could
	// not be posted (for lack of memory). After that the looper gives up
	// on the request by itself when the next one arrives, see
	// LaunchDaemon::_ExpireSessionRequests().
	status_t posted = B_NO_MEMORY;
	for (int32 tries = 0; tries < 100 && posted != B_OK; tries++) {
		if (posted == B_NO_MEMORY)
			posted = request->daemon->PostInternal(message);
		else {
			// it is in the queue, the looper has not been told
			posted = request->daemon->WakeForInternal();
		}
		if (posted != B_OK)
			snooze(100000);
	}

	delete request;
	sSessionRequestThreads.Release();
	return B_OK;
}


void
LaunchDaemon::DispatchMessage(BMessage* message, BHandler* handler)
{
	if (_IsAnsweredToUs(message)) {
		// Nothing of this is looked at, and nothing is sent to the address
		// it names (when a message that asks for a reply is deleted, it
		// tells that address so).
		_NoteRefused(message, "a message whose reply would go to the "
			"launch_daemon");
		BMessage::Private messagePrivate(message);
		messagePrivate.GetMessageHeader()->flags |= MESSAGE_FLAG_REPLY_DONE;
		return;
	}

	// (the message may be gone when it has been handled: a request for
	// launch data is deleted when it has been answered)
	const bool registrarRestarted
		= message->what == B_REG_REGISTRAR_RESTARTED && handler == this;

	BServer::DispatchMessage(message, handler);

	// (BApplication handles this message itself)
	if (registrarRestarted)
		_CheckTeams();
}


/*!	Puts a copy of \a message, one of the messages of LaunchDaemon.h, into
	the daemon's own queue, and tells the looper to handle it. May be called
	by any thread of the daemon.

	That queue is how the daemon tells itself something. It is filled by
	this method only, which is called within this program: nothing that
	arrives from outside, through the port of the looper or as a reply to
	whatever the daemon has sent, gets into it. The looper's queue is not
	used for that: replies to the daemon's own team are put into it
	directly, as the daemon's own messages are, and can't be told apart
	from them there.
	\return \c B_NO_MEMORY if the message is not in the queue; another
		error if it is, but the looper could not be told, see
		WakeForInternal().
*/
status_t
LaunchDaemon::PostInternal(const BMessage& message)
{
	BMessage* copy = new(std::nothrow) BMessage(message);
	if (copy == NULL)
		return B_NO_MEMORY;

	fInternalQueue.AddMessage(copy);
	status_t status = WakeForInternal();
	return status == B_NO_MEMORY ? B_ERROR : status;
}


/*!	Tells the looper to handle what is in the daemon's own queue. The
	message for that says nothing: it does not matter who sends it.
*/
status_t
LaunchDaemon::WakeForInternal()
{
	if (atomic_get_and_set(&fInternalWakePending, 1) != 0)
		return B_OK;

	BMessage wake(kMsgInternalWake);
	status_t status = PostMessage(&wake, this);
	if (status != B_OK)
		atomic_set(&fInternalWakePending, 0);
	return status;
}


void
LaunchDaemon::_HandleInternalMessages()
{
	atomic_set(&fInternalWakePending, 0);

	while (BMessage* message = fInternalQueue.NextMessage()) {
		_HandleInternal(message);
		delete message;
	}
}


/*!	The kernel reports the end of a team through the registrar. What it
	had to report while there was no registrar is lost: a job that ended
	between the end of the registrar and the start of its successor would
	never be noticed, and a service never be restarted. The new registrar
	tells us when it has taken over; look for those jobs then.
*/
void
LaunchDaemon::_CheckTeams()
{
	MutexLocker locker(fTeamsLock);

	for (TeamMap::iterator iterator = fTeams.begin();
			iterator != fTeams.end(); iterator++) {
		team_id team = iterator->first;
		team_info info;
		if (iterator->second->Team() != team
			|| get_team_info(team, &info) == B_OK) {
			continue;
		}

		BMessage message(B_SYSTEM_OBJECT_UPDATE);
		message.AddInt32("opcode", B_TEAM_DELETED);
		message.AddInt32("team", team);
		PostMessage(&message);
	}
}


/*!	Whether \a message was sent by another team, and names the
	launch_daemon as the one to reply to.

	The address a reply goes to is written by the sender of a message. A
	reply the daemon sends to its own team is put into the queue of its
	looper directly, and one sent to its own port is written by the daemon
	itself: either way it would arrive as a message from the daemon, with
	a code and with fields that depend on the request. The same goes for
	the ports the daemon has created for its services, which would get a
	message from the launch_daemon. Nobody has a reason to ask for that,
	except the job itself for its own ports; such a message is not handled
	at all.

	(Whether the port belongs to the daemon's team does not tell: whoever
	waits for a reply gives the port it waits at to the team it asks, until
	the reply has arrived.)
*/
bool
LaunchDaemon::_IsAnsweredToUs(BMessage* message)
{
	team_id sender;
	uid_t user;
	if (!BMessage::Private(message).GetPortSender(sender, user)
		|| sender == Team()) {
		return false;
	}

	BMessage::Private messagePrivate(message);
	if (messagePrivate.GetMessageHeader() == NULL)
		return false;
	const team_id replyTeam = messagePrivate.GetMessageHeader()->reply_team;
	const port_id replyPort = messagePrivate.GetMessageHeader()->reply_port;
	if (replyTeam == Team())
		return true;
	if (replyPort < 0)
		return false;
	if (replyPort == BMessenger::Private(be_app_messenger).Port())
		return true;

	for (JobMap::const_iterator iterator = fJobs.begin();
			iterator != fJobs.end(); iterator++) {
		Job* job = iterator->second;
		if (!job->HasPort(replyPort))
			continue;

		// A job that wants the reply at a port of its own is an ordinary
		// sender: BMessenger names the looper port of the sender when a
		// message is sent without waiting for the reply, and for a job
		// that is such a port. (By the team of the job as the daemon
		// knows it, not by who owns the port now: any team can make
		// itself the owner of a port.)
		return job->Team() != sender;
	}

	return false;
}


/*!	Tells who sent \a message, as the kernel has recorded it when the
	message was read from the port (see BMessage::Private::GetPortSender();
	what the message itself says about its origin, like its "user" field,
	is written by the sender).
	\return \c true if the daemon has sent the message to itself: one of
		its threads through the port, or put into the queue directly, which
		only the daemon's own team can do.
*/
bool
LaunchDaemon::_GetSender(BMessage* message, team_id& _team, uid_t& _user)
{
	if (!BMessage::Private(message).GetPortSender(_team, _user)) {
		_team = Team();
		_user = geteuid();
		return true;
	}

	return _team == Team();
}


/*!	Whether the sender of \a message may start, stop, enable or disable
	what belongs to \a owner (the user of this daemon for its own jobs and
	targets, the user of a session for what is passed on to the session's
	launch_daemon): root, and that user. The system launch_daemon passes
	requests on as root, which a session's launch_daemon therefore accepts.
*/
bool
LaunchDaemon::_MayControl(BMessage* message, uid_t owner)
{
	team_id team;
	uid_t user;
	if (_GetSender(message, team, user))
		return true;

	// (not for being root, see there)
	if (_IsRegistrarTeam(team))
		return false;

	return user == 0 || user == owner;
}


/*!	Whether \a message is a request for the session of another user than the
	one of this launch_daemon (that of a session).

	The system launch_daemon passes the requests for a user on to the port
	that was registered for that user's session, as root. Who owns a port
	can be changed by any team, so that port can be the one of another
	user's session: its launch_daemon would take the request of a user who
	is nobody there for one of root. The user a request is for is what the
	system launch_daemon has checked the sender for, so go by that.
	(0 is the system, and every session: only root is passed on with that.)
*/
bool
LaunchDaemon::_IsForAnotherSession(BMessage* message)
{
	int32 user;
	return fUserMode && message->FindInt32("user", &user) == B_OK
		&& user != 0 && (uid_t)user != geteuid();
}


/*!	Whether \a message is from the registrar, which reports the teams that
	have ended and the applications that were launched, or from the daemon
	itself (see _CheckTeams() and _WatchRegistrar()).

	The system launch_daemon has launched the registrar and knows its
	team. A session's launch_daemon does not, and must not wait for an
	answer to that question here: it takes the word of root.

	This tells who reports, not whether the report is true. What the
	registrar says about an application that was launched is what it was
	told when that application was registered: it takes the team and the
	port from the request, and does not compare them with the sender.
*/
bool
LaunchDaemon::_IsFromRegistrar(BMessage* message)
{
	team_id team;
	uid_t user;
	if (_GetSender(message, team, user))
		return true;

	if (fUserMode)
		return user == 0;

	Job* registrar = FindJob(kRegistrarJobName);
	return registrar != NULL && registrar->Team() >= 0
		&& registrar->Team() == team;
}


/*!	Whether \a team runs the program of the registrar.
*/
static bool
is_registrar_program(team_id team)
{
	BPath path;
	struct stat st;
	if (find_directory(B_SYSTEM_SERVERS_DIRECTORY, &path) != B_OK
		|| path.Append("registrar") != B_OK
		|| stat(path.Path(), &st) != 0) {
		return false;
	}

	image_info info;
	int32 cookie = 0;
	while (get_next_image_info(team, &cookie, &info) == B_OK) {
		if (info.type == B_APP_IMAGE)
			return info.device == st.st_dev && info.node == st.st_ino;
	}

	return false;
}


/*!	Whether \a team is the registrar: the one this daemon has launched (now
	or before: a message of a registrar that has ended can still be in the
	port), or any team that runs the registrar's program, which is how the
	launch_daemon of a session knows it.

	This is for refusing only. The registrar is root, but it also sends
	messages for others: it delivers what a message runner was given, to
	whatever target, and what was asked to be broadcast. Such a message
	comes from the registrar's team as far as the kernel can tell. The
	registrar itself never asks the launch_daemon to start, stop, enable
	or register anything (it asks for launch data only), so a request for
	that from its team is somebody else's, and is not granted for the
	registrar being root. (The registrar does not deliver such messages
	to a launch_daemon either, see is_launch_daemon_port() there.)
*/
bool
LaunchDaemon::_IsRegistrarTeam(team_id team)
{
	if (team < 0)
		return false;

	MutexLocker locker(fTeamsLock);
	for (int32 i = 0; i < fRegistrarTeamCount
			&& i < (int32)B_COUNT_OF(fRegistrarTeams); i++) {
		if (fRegistrarTeams[i] == team)
			return true;
	}
	locker.Unlock();

	Job* registrar = FindJob(kRegistrarJobName);
	if (registrar != NULL && registrar->Team() == team)
		return true;

	return is_registrar_program(team);
}


/*!	Whether the sender of \a message may register, remove, notify or reset
	the event the message names, for the session of \a user (0: for the
	system and every session).

	Like _MayControl(). On top of that, in the system launch_daemon the
	events of a job that runs are that job's: if the owner the message
	names is one of the daemon's running jobs, the sender has to be its
	team.
*/
bool
LaunchDaemon::_MayChangeEvent(BMessage* message, uid_t user)
{
	team_id team;
	uid_t senderUser;
	if (_GetSender(message, team, senderUser))
		return true;

	// (not for being root, see there)
	if (_IsRegistrarTeam(team))
		return false;

	if (user != 0 && !fUserMode) {
		// only passed on, to the session of that user
		return senderUser == 0 || senderUser == user;
	}

	if (senderUser != 0 && (!fUserMode || senderUser != geteuid()))
		return false;

	// (the owner the message names; the owner of the event that is found
	// by its name is checked where it is found)
	return _MayChangeEventOf(message, message->GetString("owner"));
}


/*!	Whether the sender of \a message may change an event of \a ownerName
	as far as that owner goes: in the system launch_daemon the events of
	one of its jobs that runs are that job's, and the sender has to be
	its team.

	An event is found by its name alone if that is enough to tell it,
	whatever owner the request names: so this has to be asked for the
	owner of the event that was found, too.
*/
bool
LaunchDaemon::_MayChangeEventOf(BMessage* message, const char* ownerName)
{
	team_id team;
	uid_t user;
	if (_GetSender(message, team, user) || fUserMode)
		return true;

	Job* owner = FindJob(get_leaf(ownerName));
	return owner == NULL || owner->Team() < 0 || owner->Team() == team;
}


/*!	Whether \a port is one this daemon reads from, or one it has created
	for one of its jobs.
*/
bool
LaunchDaemon::_IsOwnPort(port_id port) const
{
	if (port < 0)
		return false;
	if (port == BMessenger::Private(be_app_messenger).Port())
		return true;

	for (JobMap::const_iterator iterator = fJobs.begin();
			iterator != fJobs.end(); iterator++) {
		if (iterator->second->HasPort(port))
			return true;
	}

	return false;
}


/*!	Passes \a message on to the launch_daemon of \a session, unless that
	would be to a port of our own: a session is not registered with such a
	port (see _HandleRegisterSessionDaemon()), but a port we create later
	could get the number of one that is gone.
*/
status_t
LaunchDaemon::_SendToSession(Session* session, BMessage* message)
{
	BMessenger daemon(session->Daemon());
	if (_IsOwnPort(BMessenger::Private(daemon).Port()))
		return B_NOT_ALLOWED;

	return daemon.SendMessage(message);
}


/*!	Answers a request that the sender may not make.
*/
void
LaunchDaemon::_Refuse(BMessage* message)
{
	_NoteRefused(message, "a request its sender may not make");

	BMessage reply((uint32)B_PERMISSION_DENIED);
	message->SendReply(&reply);
}


/*!	Notes a message that is not handled because of who sent it.
*/
void
LaunchDaemon::_NoteRefused(BMessage* message, const char* why)
{
	// don't let them fill the log either
	if (fRefusedMessages++ >= 16)
		return;

	team_id team = -1;
	uid_t user = (uid_t)-1;
	if (BMessage::Private(message).GetPortSender(team, user)) {
		syslog(LOG_WARNING, "launch_daemon: ignoring %s (%#" B_PRIx32
			") sent by team %" B_PRId32 " (user %d)\n", why, message->what,
			team, (int)user);
	} else {
		syslog(LOG_WARNING, "launch_daemon: ignoring %s (%#" B_PRIx32
			") that did not come through the port%s\n", why, message->what,
			message->IsReply() ? ", a reply" : "");
	}
}


void
LaunchDaemon::MessageReceived(BMessage* message)
{
	if (_IsForAnotherSession(message)) {
		_Refuse(message);
		return;
	}

	switch (message->what) {
		case kMsgInternalWake:
			_HandleInternalMessages();
			break;

		case kMsgUpdateDefaultPort:
		case kMsgRestartJob:
		case kMsgSessionReply:
		case kMsgEventTriggered:
			// The daemon passes these to itself in a queue of its own,
			// see PostInternal(): one that is in the looper's queue,
			// however it got there, is not ours.
			_NoteRefused(message, "an internal message");
			break;

		case B_SYSTEM_OBJECT_UPDATE:
		{
			int32 opcode = message->GetInt32("opcode", 0);
			team_id team = (team_id)message->GetInt32("team", -1);
			if (opcode != B_TEAM_DELETED || team < 0)
				break;

			// The end of a team is reported by the registrar, through
			// which the kernel tells it, and by ourselves. What the old
			// registrar could not report anymore, _CheckTeams() finds.
			if (!_IsFromRegistrar(message)) {
				_NoteRefused(message, "the end of a team reported by "
					"somebody else");
				break;
			}

			MutexLocker locker(fTeamsLock);

			TeamMap::iterator found = fTeams.find(team);
			if (found != fTeams.end()) {
				Job* job = found->second;
				fTeams.erase(found);
				locker.Unlock();
				if (job->Team() != team) {
					// The end of this team has been handled already: it
					// can be reported twice, by the kernel and by
					// _CheckTeams().
					break;
				}
				TRACE("Job %s ended!\n", job->Name());

				// Get the exit status, and pass it on to the log (the
				// registrar watch has waited for it already)
				status_t exitStatus = B_OK;
				if (message->FindInt32("exit status", &exitStatus) != B_OK)
					wait_for_thread(team, &exitStatus);
				fLog.JobTerminated(job, exitStatus);
				job->TeamDeleted();

				// We are the parent of the team, and are told how it ended.
				int childStatus = 0;
				const bool killed = waitpid(team, &childStatus, WNOHANG) == team
					&& WIFSIGNALED(childStatus);

				if (job->IsService()) {
					{
						// Services that exit again right after being
						// launched (for example because something they
						// depend on, like a network link, isn't ready yet)
						// must not be relaunched as fast as the system can
						// manage: with no minimum interval between
						// attempts, a service stuck failing on every
						// launch starves the rest of the system of CPU
						// time in a tight respawn loop instead of a few
						// retries a second.
						static const bigtime_t kMinRestartInterval = 1000000;
						bigtime_t elapsed
							= system_time() - job->LastLaunchTime();

						// On top of that, a service that keeps exiting soon
						// after its launch (one that can't run at all, like
						// Tracker without a display) is relaunched after
						// longer and longer delays, up to a minute, instead
						// of once a second forever.
						RestartBackoff::Change change;
						bigtime_t delay
							= job->RestartBackoff().Exited(elapsed, &change);
						if (change == RestartBackoff::kStarted) {
							syslog(LOG_NOTICE, "launch_daemon: \"%s\" exited "
								"%.1f s after its launch, relaunching it with "
								"increasing delays\n", job->Name(),
								elapsed / 1000000.0);
						} else if (change == RestartBackoff::kCapped) {
							syslog(LOG_NOTICE, "launch_daemon: \"%s\" keeps "
								"exiting, relaunching it every %d s\n",
								job->Name(), (int)(RestartBackoff::kMaxDelay
									/ 1000000));
						}
						if (delay < kMinRestartInterval - elapsed)
							delay = kMinRestartInterval - elapsed;

						// (unless the system is shutting down then)
						_RestartJob(job, delay);
					}
				} else if (killed) {
					// A job that did not get to its end. If that is because
					// the app_server was restarted (which notifies the event
					// of the job's target again), the job is launched
					// again, see _RelaunchKilledJobs(): the event may have
					// come before the job was gone.
					job->SetWasKilled(true);
					Target* target = job->Target();
					if (target != NULL && target->EventRepeated() != 0
						&& system_time() - target->EventRepeated()
							< kRelaunchKilledJobsTime) {
						// One that is killed again and again right after
						// its launch (it crashes) is launched again after
						// longer and longer delays, like a service, not as
						// fast as it can crash.
						const bigtime_t delay = job->RestartBackoff().Exited(
							system_time() - job->LastLaunchTime());
						if (delay == 0)
							_RelaunchKilledJobs(target);
						else {
							syslog(LOG_NOTICE, "launch_daemon: \"%s\" was "
								"killed %.1f s after its launch, launching "
								"it again in %d s\n", job->Name(),
								(system_time() - job->LastLaunchTime())
									/ 1000000.0, (int)(delay / 1000000));
							_RestartJob(job, delay);
						}
					}
				}
			}
			break;
		}
		case B_SOME_APP_LAUNCHED:
		{
			// (the registrar tells those who watch the roster)
			if (!_IsFromRegistrar(message)) {
				_NoteRefused(message, "an application reported by somebody "
					"else");
				break;
			}

			team_id team = (team_id)message->GetInt32("be:team", -1);
			Job* job = NULL;
			bool tracked = false;

			MutexLocker locker(fTeamsLock);

			TeamMap::iterator found = fTeams.find(team);
			if (found != fTeams.end()) {
				job = found->second;
				tracked = true;
				locker.Unlock();
			} else {
				locker.Unlock();

				// Find job by name instead
				const char* signature = message->GetString("be:signature");
				job = FindJob(get_leaf(signature));
				if (job != NULL) {
					TRACE("Updated default port of untracked team %d, %s\n",
						(int)team, signature);
				}
			}

			if (job != NULL) {
				// Update port info: a thread asks the registrar for it.
				// While the registrar does not answer, these threads
				// stay, so there are only a few of them: each job is
				// asked about in its turn.
				DefaultPortUpdate* update = new (std::nothrow)
					DefaultPortUpdate(this, job->Name(), team, tracked);
				if (update != NULL)
					sDefaultPortUpdates.Add(update);
			}
			break;
		}
		case B_GET_LAUNCH_DATA:
			_HandleGetLaunchData(message);
			break;

		case B_LAUNCH_TARGET:
			_HandleLaunchTarget(message);
			break;
		case B_STOP_LAUNCH_TARGET:
			_HandleStopLaunchTarget(message);
			break;
		case B_LAUNCH_JOB:
			_HandleLaunchJob(message);
			break;
		case B_ENABLE_LAUNCH_JOB:
			_HandleEnableLaunchJob(message);
			break;
		case B_STOP_LAUNCH_JOB:
			_HandleStopLaunchJob(message);
			break;

		case B_LAUNCH_SESSION:
			_HandleLaunchSession(message);
			break;
		case B_REGISTER_SESSION_DAEMON:
			_HandleRegisterSessionDaemon(message);
			break;

		case B_REGISTER_LAUNCH_EVENT:
			_HandleRegisterLaunchEvent(message);
			break;
		case B_UNREGISTER_LAUNCH_EVENT:
			_HandleUnregisterLaunchEvent(message);
			break;
		case B_NOTIFY_LAUNCH_EVENT:
			_HandleNotifyLaunchEvent(message);
			break;
		case B_RESET_STICKY_LAUNCH_EVENT:
			_HandleResetStickyLaunchEvent(message);
			break;

		case B_GET_LAUNCH_TARGETS:
			_HandleGetLaunchTargets(message);
			break;
		case B_GET_LAUNCH_TARGET_INFO:
			_HandleGetLaunchTargetInfo(message);
			break;
		case B_GET_LAUNCH_JOBS:
			_HandleGetLaunchJobs(message);
			break;
		case B_GET_LAUNCH_JOB_INFO:
			_HandleGetLaunchJobInfo(message);
			break;

		case B_GET_LAUNCH_LOG:
			_HandleGetLaunchLog(message);
			break;

		default:
			BServer::MessageReceived(message);
			break;
	}
}


/*!	Handles a message from the daemon's own queue, see PostInternal().
*/
void
LaunchDaemon::_HandleInternal(BMessage* message)
{
	switch (message->what) {
		case kMsgUpdateDefaultPort:
		{
			Job* job = FindJob(message->GetString("name"));
			port_id port = message->GetInt32("port", -1);
			if (job == NULL || port < 0)
				break;

			// (the job of a team we launched may have been launched again
			// since the registrar was asked)
			if (message->GetBool("tracked")
				&& job->Team() != message->GetInt32("team", -1)) {
				break;
			}

			if (port != job->DefaultPort()) {
				TRACE("Update default port for %s to %d\n", job->Name(),
					(int)port);
				job->SetDefaultPort(port);
			}
			break;
		}

		case kMsgRestartJob:
		{
			// A service restart (see B_SYSTEM_OBJECT_UPDATE above) is now
			// due.
			const char* name = message->GetString("name");
			if (name == NULL)
				break;

			Job* job = FindJob(name);
			if (job != NULL && !job->IsRunning()
				&& message->GetUInt32("generation", 0)
					== job->RestartBackoff().Generation()) {
				// (a restart scheduled before the backoff was reset, by an
				// explicit start, is stale)
				// The thread that sent this has made sure that no shutdown
				// is in progress.
				if (!job->IsService()) {
					// a job that was killed, see B_SYSTEM_OBJECT_UPDATE:
					// unless it has been launched again since
					if (!job->WasKilled() || job->IsLaunching())
						break;
					job->SetWasKilled(false);
				}
				_LaunchJob(job);
			}
			break;
		}

		case kMsgSessionReply:
			_HandleSessionReply(message);
			break;

		case kMsgEventTriggered:
		{
			// An internal event has been triggered.
			// Check if its job(s) can be launched now.
			const char* name = message->GetString("owner");
			if (name == NULL)
				break;

			const char* event = message->GetString("event", "");

			Job* job = FindJob(name);
			if (job != NULL) {
				fLog.EventTriggered(job, event);
				_LaunchJob(job);
				break;
			}

			Target* target = FindTarget(name);
			if (target != NULL) {
				fLog.EventTriggered(target, event);
				// The event only starts targets the session asked for;
				// the run block picks one of first_boot and desktop.
				// And it starts them once: the app_server notifies
				// desktop_available again whenever it has been restarted,
				// and the jobs of the session (the first boot prompt, the
				// user's boot script) are not to run again then. Services
				// that ended with the app_server are restarted as such.
				// A job that ended with the app_server before it was done
				// is launched again, though: nothing else brings the first
				// boot prompt back, which launches the desktop when it is
				// done.
				if (target->IsRequested() && !target->HasLaunched())
					_LaunchJobs(target);
				else if (target->IsRequested()) {
					target->SetEventRepeated(system_time());
					_RelaunchKilledJobs(target);
				}
				break;
			}
			break;
		}
	}
}


/*!	Launches the jobs of \a target again that are no services (those are
	restarted anyway) and whose team was ended by a signal within the last
	minute. Called when the event of the target is triggered again after
	the target was launched, that is, when the app_server has been
	restarted, and when a job is killed shortly after that.

	A job that has run to its end, with whatever exit status, is not
	launched again: the jobs of a session are to run once.
*/
void
LaunchDaemon::_RelaunchKilledJobs(Target* target)
{
	for (JobMap::iterator iterator = fJobs.begin(); iterator != fJobs.end();
			iterator++) {
		Job* job = iterator->second;
		if (job->Target() != target || job->IsService() || job->IsRunning()
			|| job->IsLaunching() || !job->WasKilled()) {
			continue;
		}

		// (one that was killed long before has nothing to do with this)
		if (system_time() - job->KilledTime() > kRelaunchKilledJobsTime) {
			job->SetWasKilled(false);
			continue;
		}

		syslog(LOG_NOTICE, "launch_daemon: launching \"%s\" again, it was "
			"killed and \"%s\" has been triggered again\n", job->Name(),
			target->Name());
		job->SetWasKilled(false);
		_LaunchJob(job);
	}
}


/*!	Launches the service \a job, which has ended, again after \a delay,
	unless the system is shutting down then. The registrar knows that, and
	a thread asks it: the looper must not wait for the registrar, which may
	be about to be restarted by this very looper, or by the looper of the
	system launch_daemon while that one waits for us.
*/
void
LaunchDaemon::_RestartJob(Job* job, bigtime_t delay)
{
	_DeferredRestart* restart = new (std::nothrow) _DeferredRestart;
	if (restart != NULL) {
		restart->daemon = this;
		restart->name = job->Name();
		restart->delay = delay;
		restart->generation = job->RestartBackoff().Generation();
		// the registrar that has just ended can't be asked
		restart->askRegistrar
			= strcasecmp(job->Name(), "x-vnd.haiku-registrar") != 0;

		thread_id thread = spawn_thread(deferred_restart_thread,
			"launch job restart", B_NORMAL_PRIORITY, restart);
		if (thread >= 0 && resume_thread(thread) == B_OK)
			return;

		fprintf(stderr, "launch_daemon: could not spawn the restart thread "
			"for \"%s\": %s, restarting now\n", job->Name(),
			strerror(thread));
		delete restart;
	}

	_LaunchJob(job);
}


/*!	Sends \a request to the launch_daemon of \a session, and keeps the
	current message until the answer has arrived, or the wait for it has
	timed out: _HandleSessionReply() is called then.
	\param partialReply What is to be kept with the request for the reply.
	\return \c B_OK if the current message has been kept; it is still the
		caller's to answer otherwise.
*/
status_t
LaunchDaemon::_SendSessionRequest(Session* session, BMessage& request,
	const BMessage* partialReply)
{
	_ExpireSessionRequests();

	// (see _SendToSession())
	BMessenger sessionDaemon(session->Daemon());
	if (_IsOwnPort(BMessenger::Private(sessionDaemon).Port()))
		return B_NOT_ALLOWED;

	// Each request has a thread that waits for the answer, for some
	// seconds if the session's launch_daemon does not answer: when there
	// are too many, the caller answers with what it has.
	if (!sSessionRequestThreads.Acquire())
		return B_BUSY;

	_SessionRequest* sessionRequest = new (std::nothrow) _SessionRequest;
	PendingSessionRequest* pending
		= new (std::nothrow) PendingSessionRequest;
	if (sessionRequest == NULL || pending == NULL) {
		delete sessionRequest;
		delete pending;
		sSessionRequestThreads.Release();
		return B_NO_MEMORY;
	}

	sessionRequest->daemon = this;
	sessionRequest->session = session->Daemon();
	sessionRequest->request = request;
	sessionRequest->id = fNextSessionRequest++;
	if (partialReply != NULL)
		pending->partialReply = *partialReply;

	thread_id thread = spawn_thread(session_request_thread,
		"session request", B_NORMAL_PRIORITY, sessionRequest);
	if (thread < 0) {
		delete sessionRequest;
		delete pending;
		sSessionRequestThreads.Release();
		return thread;
	}

	const int32 id = sessionRequest->id;
	pending->message = DetachCurrentMessage();
	pending->deadline = system_time() + 2 * kSessionDaemonTimeout + 5000000;
	fSessionRequests.insert(std::make_pair(id, pending));

	status_t status = resume_thread(thread);
	if (status != B_OK) {
		// Nobody will ask the session's launch_daemon: answer the request,
		// which is ours now, without it.
		kill_thread(thread);
		delete sessionRequest;
		sSessionRequestThreads.Release();

		BMessage failed(kMsgSessionReply);
		failed.AddInt32("id", id);
		failed.AddInt32("status", status);
		_HandleSessionReply(&failed);
	}

	return B_OK;
}


/*!	Answers the requests whose thread has not reported back in time, which
	it does even if the session's launch_daemon does not answer: it could
	not post its message then, and the client would wait forever.
*/
void
LaunchDaemon::_ExpireSessionRequests()
{
	const bigtime_t now = system_time();

	SessionRequestMap::iterator iterator = fSessionRequests.begin();
	while (iterator != fSessionRequests.end()) {
		const int32 id = iterator->first;
		const bool expired = iterator->second->deadline < now;
		iterator++;
			// _HandleSessionReply() removes the entry
		if (expired) {
			BMessage failed(kMsgSessionReply);
			failed.AddInt32("id", id);
			failed.AddInt32("status", B_TIMED_OUT);
			_HandleSessionReply(&failed);
		}
	}
}


/*!	Copies the strings \a name of \a from to \a to, and nothing else.
*/
static status_t
copy_strings(const BMessage& from, const char* name, BMessage& to)
{
	const char* string;
	for (int32 index = 0; from.FindString(name, index, &string) == B_OK;
			index++) {
		status_t status = to.AddString(name, string);
		if (status != B_OK)
			return status;
	}
	return B_OK;
}


/*!	Answers the request that waited for the launch_daemon of its session.

	That daemon is a program of the session's user, and what it has sent is
	whatever it likes. The reply to the client is made here: of the answer
	only the fields the request asks for are copied, and its code is taken
	as an error code or not at all. The answer itself is not passed on.
*/
void
LaunchDaemon::_HandleSessionReply(BMessage* message)
{
	SessionRequestMap::iterator found = fSessionRequests.find(
		message->GetInt32("id", -1));
	if (found == fSessionRequests.end())
		return;

	PendingSessionRequest* pending = found->second;
	fSessionRequests.erase(found);

	BMessage answer;
	status_t status = message->GetInt32("status", B_ERROR);
	if (status == B_OK)
		status = message->FindMessage("reply", &answer);
	if (status == B_OK) {
		// (error codes are negative)
		status = (status_t)answer.what <= 0 ? (status_t)answer.what
			: B_ERROR;
	}

	BMessage reply;
	switch (pending->message->what) {
		case B_GET_LAUNCH_TARGETS:
			if (status == B_OK)
				status = copy_strings(answer, "target", reply);
			_SendLaunchTargets(pending->message, status, reply);
			break;

		case B_GET_LAUNCH_JOBS:
			if (status == B_OK)
				status = copy_strings(answer, "job", reply);
			_SendLaunchJobs(pending->message, status, reply);
			break;

		case B_GET_LAUNCH_LOG:
			// the log comes without the user part on error
			if (status == B_OK) {
				reply.what = (uint32)B_OK;
				BMessage item;
				for (int32 index = 0; answer.FindMessage("item", index,
						&item) == B_OK; index++) {
					if (reply.AddMessage("item", &item) != B_OK)
						break;
				}
				pending->partialReply.AddMessage("user", &reply);
			}
			pending->message->SendReply(&pending->partialReply);
			break;
	}

	delete pending->message;
	delete pending;
}


void
LaunchDaemon::_HandleGetLaunchData(BMessage* message)
{
	uid_t user = _GetUserID(message);
	if (user < 0)
		return;

	BMessage reply((uint32)B_OK);
	bool launchJob = true;
	bool launchForRequest = false;

	Job* job = FindJob(get_leaf(message->GetString("name")));
	if (job == NULL) {
		Session* session = FindSession(user);
		if (session != NULL) {
			// Forward request to user launch_daemon
			if (_SendToSession(session, message) == B_OK)
				return;
		}
		reply.what = B_NAME_NOT_FOUND;
	} else if (!job->IsRunning() && !job->IsLaunching()
		&& message->GetBool("running only")) {
		// is_shutdown_in_progress() asks like this: the job is not to be
		// launched for the request, and the request doesn't wait for it
		reply.what = B_NO_INIT;
		launchJob = false;
	} else if (job->IsService() && !job->IsLaunched()) {
		if (job->InitCheck() == B_NO_INIT || !job->CheckCondition(*this)) {
			// The job exists, but cannot be started yet, as its
			// conditions are not met; don't make it available yet
			// TODO: we may not want to initialize jobs with conditions
			// that aren't met yet
			reply.what = B_NO_INIT;
		} else if (job->IsLaunching()) {
			// The job is in the launch queue already: the request is
			// answered when it has been launched. Its event must not be
			// triggered once more, either: nothing would reset it, and
			// the job would look triggered for good.
			launchJob = false;
		} else if (job->Event() != NULL) {
			if (Events::DemandTriggered(job->Event())) {
				// An earlier request has triggered the demand event of the
				// job already, and the launch that follows from it is
				// still on its way to us as a message, behind this
				// request. TriggerDemand() must not be asked here: it
				// returns false for an event that is triggered already,
				// which looked as if the job was not launched on demand,
				// and left all but the first of several clients that came
				// at the same time without the service.
				// Only the demand event counts. Other events may be
				// triggered for good ("on initial_volumes_mounted"), and a
				// job with such an event is not to be launched for a
				// request, as before.
				if (job->RestartBackoff().IsBackingOff()) {
					// The job keeps exiting and is launched again after a
					// delay. A request must not cut that short; it is kept
					// and answered when the job is launched.
					launchJob = false;
				} else
					launchForRequest = true;
			} else if (!Events::TriggerDemand(job->Event())) {
				// The job is not triggered by demand; we cannot start it now
				reply.what = B_NO_INIT;
			} else {
				// The job has just been triggered, don't launch it again
				launchJob = false;
			}
		}
	} else if (!job->IsLaunching() && !job->IsLaunched()) {
		// A job that is not a service is not launched on demand. Whoever
		// asks for its data would wait until it is launched some day,
		// which may be never: its conditions may not be met, or it has
		// run already. The application may even be running, started by
		// somebody else; the caller finds it with the roster then.
		reply.what = B_NO_INIT;
	} else
		launchJob = false;

	bool ownsMessage = false;
	if (reply.what == B_OK) {
		// Launch the job if it hasn't been launched already
		if (launchJob) {
			bool launched = _LaunchJob(job, TRIGGER_DEMAND);
			if (!launched && launchForRequest) {
				// A requirement of the job cannot be launched, and its
				// event stays triggered. Do not keep this request: the
				// earlier one is there already, for the case that the
				// job is launched after all.
				reply.what = B_NO_INIT;
			}
			// Otherwise the result does not matter here. A service
			// without an event that cannot be launched yet is launched
			// when what it requires is, and the request waits for that
			// with the job, as it always did.
		}
	}

	if (reply.what == B_OK) {
		DetachCurrentMessage();
		status_t result = job->HandleGetLaunchData(message);
		if (result == B_OK) {
			// Replying is delegated to the job.
			return;
		}

		ownsMessage = true;
		reply.what = result;
	}

	message->SendReply(&reply);
	if (ownsMessage)
		delete message;
}


void
LaunchDaemon::_HandleLaunchTarget(BMessage* message)
{
	uid_t user = _GetUserID(message);
	if (user < 0)
		return;

	const char* name = message->GetString("target");
	const char* baseName = message->GetString("base target");

	Target* target = FindTarget(name);
	if ((target != NULL || FindTarget(baseName) != NULL)
		&& !_MayControl(message, geteuid())) {
		// one of our targets, or one to be made from ours
		_Refuse(message);
		return;
	}
	if (target == NULL && baseName != NULL) {
		Target* baseTarget = FindTarget(baseName);
		if (baseTarget != NULL) {
			target = new Target(name);

			// Copy all jobs with the base target into the new target
			for (JobMap::iterator iterator = fJobs.begin();
					iterator != fJobs.end();) {
				Job* job = iterator->second;
				iterator++;

				if (job->Target() == baseTarget) {
					Job* copy = new Job(*job);
					copy->SetTarget(target);

					fJobs.insert(std::make_pair(copy->Name(), copy));
				}
			}
		}
	}
	if (target == NULL) {
		Session* session = FindSession(user);
		if (session != NULL) {
			// Forward request to user launch_daemon, for root and for
			// the user of that session
			if (!_MayControl(message, user)) {
				_Refuse(message);
				return;
			}
			if (_SendToSession(session, message) == B_OK)
				return;
		}

		BMessage reply(B_NAME_NOT_FOUND);
		message->SendReply(&reply);
		return;
	}

	BMessage data;
	if (message->FindMessage("data", &data) == B_OK)
		target->AddData(data.GetString("name"), data);

	target->SetRequested(true);
	_LaunchJobs(target);

	BMessage reply((uint32)B_OK);
	message->SendReply(&reply);
}


void
LaunchDaemon::_HandleStopLaunchTarget(BMessage* message)
{
	uid_t user = _GetUserID(message);
	if (user < 0)
		return;

	const char* name = message->GetString("target");

	Target* target = FindTarget(name);
	if (target == NULL) {
		Session* session = FindSession(user);
		if (session != NULL) {
			// Forward request to user launch_daemon, for root and for
			// the user of that session
			if (!_MayControl(message, user)) {
				_Refuse(message);
				return;
			}
			if (_SendToSession(session, message) == B_OK)
				return;
		}

		BMessage reply(B_NAME_NOT_FOUND);
		message->SendReply(&reply);
		return;
	}

	if (!_MayControl(message, geteuid())) {
		_Refuse(message);
		return;
	}

	BMessage data;
	if (message->FindMessage("data", &data) == B_OK)
		target->AddData(data.GetString("name"), data);

	bool force = message->GetBool("force");
	fLog.JobStopped(target, force);
	_StopJobs(target, force);

	BMessage reply((uint32)B_OK);
	message->SendReply(&reply);
}


void
LaunchDaemon::_HandleLaunchJob(BMessage* message)
{
	uid_t user = _GetUserID(message);
	if (user < 0)
		return;

	const char* name = message->GetString("name");

	Job* job = FindJob(name);
	if (job == NULL) {
		Session* session = FindSession(user);
		if (session != NULL) {
			// Forward request to user launch_daemon, for root and for
			// the user of that session
			if (!_MayControl(message, user)) {
				_Refuse(message);
				return;
			}
			if (_SendToSession(session, message) == B_OK)
				return;
		}

		BMessage reply(B_NAME_NOT_FOUND);
		message->SendReply(&reply);
		return;
	}

	if (!_MayControl(message, geteuid())) {
		// Anybody else may ask for a service that is enabled to run: the
		// daemon keeps such a service running anyway, and programs rely
		// on being able to ask (launch_media_server() of the Media Kit
		// does, for whoever uses it). Such a request does not enable
		// anything, does not launch a job that is no service, does not
		// override the event the service waits for, and does not end a
		// restart backoff.
		if (!job->IsService() || !job->IsEnabled()
			|| job->InitCheck() == B_NO_INIT) {
			_Refuse(message);
			return;
		}

		if (!job->RestartBackoff().IsBackingOff())
			_LaunchJob(job, TRIGGER_DEMAND);

		BMessage reply((uint32)B_OK);
		message->SendReply(&reply);
		return;
	}

	job->SetEnabled(true);
	// an explicit start by the user ends any restart backoff
	job->RestartBackoff().Reset();

	// An explicit start is a request by the user: it launches the job even
	// when its target hasn't been launched, as when the target waits for an
	// event that hasn't happened (the desktop target without a desktop).
	// Such a job hasn't been initialized yet. Its event is registered when
	// its target is launched.
	if (job->InitCheck() == B_NO_INIT) {
		std::set<BString> dependencies;
		status_t status = job->Init(*this, dependencies);
		if (status != B_OK) {
			BMessage reply(status);
			message->SendReply(&reply);
			return;
		}
		fLog.JobInitialized(job);
	}

	_LaunchJob(job, FORCE_NOW);

	BMessage reply((uint32)B_OK);
	message->SendReply(&reply);
}


void
LaunchDaemon::_HandleEnableLaunchJob(BMessage* message)
{
	uid_t user = _GetUserID(message);
	if (user < 0)
		return;

	const char* name = message->GetString("name");
	bool enable = message->GetBool("enable");

	Job* job = FindJob(name);
	if (job == NULL) {
		Session* session = FindSession(user);
		if (session != NULL) {
			// Forward request to user launch_daemon, for root and for
			// the user of that session
			if (!_MayControl(message, user)) {
				_Refuse(message);
				return;
			}
			if (_SendToSession(session, message) == B_OK)
				return;
		}

		BMessage reply(B_NAME_NOT_FOUND);
		message->SendReply(&reply);
		return;
	}

	if (!_MayControl(message, geteuid())) {
		_Refuse(message);
		return;
	}

	job->SetEnabled(enable);
	fLog.JobEnabled(job, enable);

	BMessage reply((uint32)B_OK);
	message->SendReply(&reply);
}


void
LaunchDaemon::_HandleStopLaunchJob(BMessage* message)
{
	uid_t user = _GetUserID(message);
	if (user < 0)
		return;

	const char* name = message->GetString("name");

	Job* job = FindJob(name);
	if (job == NULL) {
		Session* session = FindSession(user);
		if (session != NULL) {
			// Forward request to user launch_daemon, for root and for
			// the user of that session
			if (!_MayControl(message, user)) {
				_Refuse(message);
				return;
			}
			if (_SendToSession(session, message) == B_OK)
				return;
		}

		BMessage reply(B_NAME_NOT_FOUND);
		message->SendReply(&reply);
		return;
	}

	if (!_MayControl(message, geteuid())) {
		_Refuse(message);
		return;
	}

	bool force = message->GetBool("force");
	fLog.JobStopped(job, force);
	_StopJob(job, force);

	BMessage reply((uint32)B_OK);
	message->SendReply(&reply);
}


void
LaunchDaemon::_HandleLaunchSession(BMessage* message)
{
	uid_t user = _GetUserID(message);
	if (user < 0)
		return;

	status_t status = B_OK;
	const char* login = message->GetString("login");
	if (login == NULL)
		status = B_BAD_VALUE;
	team_id senderTeam;
	uid_t sender;
	if (status == B_OK && (user != 0
			|| (!_GetSender(message, senderTeam, sender)
				&& (sender != 0 || _IsRegistrarTeam(senderTeam))))) {
		// Only the root user can start sessions: whoever sent this, not
		// whoever it says it is for (and not the registrar, which sends
		// what others give it, see _IsRegistrarTeam())
		_NoteRefused(message, "a request its sender may not make");
		status = B_PERMISSION_DENIED;
	}
	if (status == B_OK)
		status = _StartSession(login);

	BMessage reply((uint32)status);
	message->SendReply(&reply);
}


void
LaunchDaemon::_HandleRegisterSessionDaemon(BMessage* message)
{
	uid_t user = _GetUserID(message);
	if (user < 0)
		return;

	status_t status = B_OK;

	BMessenger target;
	if (message->FindMessenger("daemon", &target) != B_OK)
		status = B_BAD_VALUE;

	// The launch_daemon of a session is a program of the session's user
	// that registers itself: requests for that user are passed on to it,
	// and its answers to the clients. Nobody registers one for somebody
	// else, or names another team than its own, least of all this one.
	team_id senderTeam;
	uid_t sender;
	if (status == B_OK && (_GetSender(message, senderTeam, sender)
			|| sender != user || target.Team() != senderTeam
			|| _IsRegistrarTeam(senderTeam))) {
		_NoteRefused(message, "a request its sender may not make");
		status = B_PERMISSION_DENIED;
	}

	// The team in a messenger is what the sender has written there: where
	// the requests go is its port. That has to be a port of the sender,
	// and never one of ours: what we pass on to our own port, or to the
	// port of one of our jobs, would arrive there as a message of the
	// launch_daemon (and a request for a job we don't know would be passed
	// on to ourselves again and again). The owner of a port can be
	// changed by any team, so the second check does not rely on it.
	if (status == B_OK) {
		const port_id port = BMessenger::Private(target).Port();
		port_info portInfo;
		if (_IsOwnPort(port) || get_port_info(port, &portInfo) != B_OK
			|| portInfo.team != senderTeam || portInfo.team == Team()) {
			_NoteRefused(message, "a session daemon whose port is not its "
				"own");
			status = B_PERMISSION_DENIED;
		}
	}

	if (status == B_OK) {
		Session* session = new (std::nothrow) Session(user, target);
		if (session != NULL) {
			// (the launch_daemon of a session that has ended is replaced)
			SessionMap::iterator found = fSessions.find(user);
			if (found != fSessions.end()
				&& !found->second->Daemon().IsValid()) {
				delete found->second;
				fSessions.erase(found);
			}
			if (!fSessions.insert(std::make_pair(user, session)).second)
				delete session;
		} else
			status = B_NO_MEMORY;

		// Send registration messages for all already-known events.
		for (EventMap::iterator iterator = fEvents.begin(); iterator != fEvents.end();
				iterator++) {
			ExternalEventSource* eventSource = iterator->second;
			if (eventSource->Name() != iterator->first)
				continue; // skip alternative event names

			BMessage message(B_REGISTER_LAUNCH_EVENT);
			message.AddInt32("user", 0);
			message.AddString("name", eventSource->Name());
			message.AddString("owner", eventSource->OwnerName());
			message.AddUInt32("flags", eventSource->Flags());
			message.AddMessenger("source", eventSource->Source());
			target.SendMessage(&message);

			if (eventSource->StickyTriggered()) {
				message.what = B_NOTIFY_LAUNCH_EVENT;
				target.SendMessage(&message);
			}
		}
	}

	BMessage reply((uint32)status);
	message->SendReply(&reply);
}


void
LaunchDaemon::_HandleRegisterLaunchEvent(BMessage* message)
{
	uid_t user = _GetUserID(message);
	if (user < 0)
		return;

	if (!_MayChangeEvent(message, user)) {
		_Refuse(message);
		return;
	}

	if (user == 0 || fUserMode) {
		status_t status = B_OK;

		const char* name = message->GetString("name");
		const char* ownerName = message->GetString("owner");
		uint32 flags = message->GetUInt32("flags", 0);
		BMessenger source;
		if (name != NULL && ownerName != NULL
			&& message->FindMessenger("source", &source) == B_OK) {
			// Register event
			ownerName = get_leaf(ownerName);

			ExternalEventSource* event = new (std::nothrow)
				ExternalEventSource(source, ownerName, name, flags);
			if (event != NULL) {
				// Use short name, and fully qualified name
				BString eventName = name;
				fEvents.insert(std::make_pair(eventName, event));
				_ResolveExternalEvents(event, eventName);

				eventName.Prepend("/");
				eventName.Prepend(ownerName);
				fEvents.insert(std::make_pair(eventName, event));
				_ResolveExternalEvents(event, eventName);

				fLog.ExternalEventRegistered(name);
			} else
				status = B_NO_MEMORY;
		} else
			status = B_BAD_VALUE;

		BMessage reply((uint32)status);
		message->SendReply(&reply);
	}

	_ForwardEventMessage(user, message);
}


void
LaunchDaemon::_HandleUnregisterLaunchEvent(BMessage* message)
{
	uid_t user = _GetUserID(message);
	if (user < 0)
		return;

	if (!_MayChangeEvent(message, user)) {
		_Refuse(message);
		return;
	}

	if (user == 0 || fUserMode) {
		status_t status = B_OK;

		const char* name = message->GetString("name");
		const char* ownerName = message->GetString("owner");
		BMessenger source;
		if (name != NULL && ownerName != NULL
			&& message->FindMessenger("source", &source) == B_OK) {
			// Unregister short and fully qualified event name
			ownerName = get_leaf(ownerName);

			// The short name may be that of another owner's event (the
			// first one registered has it): that one is not ours to
			// remove, and if it is the event of a job that runs, only
			// that job is to try.
			BString eventName = name;
			EventMap::iterator found = fEvents.find(eventName);
			if (found != fEvents.end()) {
				if (!_MayChangeEventOf(message,
						found->second->OwnerName())) {
					_Refuse(message);
					return;
				}
				if (strcasecmp(found->second->OwnerName(), ownerName) == 0)
					fEvents.erase(found);
			}

			eventName.Prepend("/");
			eventName.Prepend(ownerName);
			fEvents.erase(eventName);

			fLog.ExternalEventRegistered(name);
		} else
			status = B_BAD_VALUE;

		BMessage reply((uint32)status);
		message->SendReply(&reply);
	}

	_ForwardEventMessage(user, message);
}


void
LaunchDaemon::_HandleNotifyLaunchEvent(BMessage* message)
{
	uid_t user = _GetUserID(message);
	if (user < 0)
		return;

	if (!_MayChangeEvent(message, user)) {
		_Refuse(message);
		return;
	}

	if (user == 0 || fUserMode) {
		// Trigger events
		const char* name = message->GetString("name");
		const char* ownerName = message->GetString("owner");
		// TODO: support arguments (as selectors)

		ExternalEventSource* event = _FindExternalEventSource(ownerName, name);
		if (event != NULL) {
			// (found by its name alone, maybe: it is its owner that
			// counts, not the one the message names)
			if (!_MayChangeEventOf(message, event->OwnerName())) {
				_Refuse(message);
				return;
			}
			fLog.ExternalEventTriggered(name);
			event->Trigger();
		}
	}

	_ForwardEventMessage(user, message);
}


void
LaunchDaemon::_HandleResetStickyLaunchEvent(BMessage* message)
{
	uid_t user = _GetUserID(message);
	if (user < 0)
		return;

	if (!_MayChangeEvent(message, user)) {
		_Refuse(message);
		return;
	}

	if (user == 0 || fUserMode) {
		// Reset sticky events
		const char* name = message->GetString("name");
		const char* ownerName = message->GetString("owner");
		// TODO: support arguments (as selectors)

		ExternalEventSource* eventSource = _FindExternalEventSource(ownerName, name);
		if (eventSource != NULL) {
			if (!_MayChangeEventOf(message, eventSource->OwnerName())) {
				_Refuse(message);
				return;
			}
			eventSource->ResetSticky();
		}
	}

	_ForwardEventMessage(user, message);
}


void
LaunchDaemon::_HandleGetLaunchTargets(BMessage* message)
{
	uid_t user = _GetUserID(message);
	if (user < 0)
		return;

	BMessage reply;
	status_t status = B_OK;

	if (!fUserMode) {
		// Request the data from the user's daemon, too
		Session* session = FindSession(user);
		if (session != NULL) {
			BMessage request(B_GET_LAUNCH_TARGETS);
			status = request.AddInt32("user", 0);
			if (status == B_OK)
				status = _SendSessionRequest(session, request);
			if (status == B_OK) {
				// answered by _HandleSessionReply()
				return;
			}
		} else
			status = B_NAME_NOT_FOUND;
	}

	_SendLaunchTargets(message, status, reply);
}


/*!	Answers the B_GET_LAUNCH_TARGETS request \a message with our targets,
	added to \a reply (the answer of the session's launch_daemon, if any).
*/
void
LaunchDaemon::_SendLaunchTargets(BMessage* message, status_t status,
	BMessage& reply)
{
	if (status == B_OK) {
		TargetMap::const_iterator iterator = fTargets.begin();
		for (; iterator != fTargets.end(); iterator++)
			reply.AddString("target", iterator->first);
	}

	reply.what = status;
	message->SendReply(&reply);
}


void
LaunchDaemon::_HandleGetLaunchTargetInfo(BMessage* message)
{
	uid_t user = _GetUserID(message);
	if (user < 0)
		return;

	const char* name = message->GetString("name");
	Target* target = FindTarget(name);
	if (target == NULL && !fUserMode) {
		_ForwardEventMessage(user, message);
		return;
	}

	BMessage info(uint32(target != NULL ? B_OK : B_NAME_NOT_FOUND));
	if (target != NULL) {
		_GetBaseJobInfo(target, info);

		for (JobMap::iterator iterator = fJobs.begin(); iterator != fJobs.end();
				iterator++) {
			Job* job = iterator->second;
			if (job->Target() == target)
				info.AddString("job", job->Name());
		}
	}
	message->SendReply(&info);
}


void
LaunchDaemon::_HandleGetLaunchJobs(BMessage* message)
{
	uid_t user = _GetUserID(message);
	if (user < 0)
		return;

	const char* targetName = message->GetString("target");

	BMessage reply;
	status_t status = B_OK;

	if (!fUserMode) {
		// Request the data from the user's daemon, too
		Session* session = FindSession(user);
		if (session != NULL) {
			BMessage request(B_GET_LAUNCH_JOBS);
			status = request.AddInt32("user", 0);
			if (status == B_OK && targetName != NULL)
				status = request.AddString("target", targetName);
			if (status == B_OK)
				status = _SendSessionRequest(session, request);
			if (status == B_OK) {
				// answered by _HandleSessionReply()
				return;
			}
		} else
			status = B_NAME_NOT_FOUND;
	}

	_SendLaunchJobs(message, status, reply);
}


/*!	Answers the B_GET_LAUNCH_JOBS request \a message with our jobs, added
	to \a reply (the answer of the session's launch_daemon, if any).
*/
void
LaunchDaemon::_SendLaunchJobs(BMessage* message, status_t status,
	BMessage& reply)
{
	const char* targetName = message->GetString("target");

	if (status == B_OK) {
		JobMap::const_iterator iterator = fJobs.begin();
		for (; iterator != fJobs.end(); iterator++) {
			Job* job = iterator->second;
			if (targetName != NULL && (job->Target() == NULL
					|| job->Target()->Title() != targetName)) {
				continue;
			}
			reply.AddString("job", iterator->first);
		}
	}

	reply.what = status;
	message->SendReply(&reply);
}


void
LaunchDaemon::_HandleGetLaunchJobInfo(BMessage* message)
{
	uid_t user = _GetUserID(message);
	if (user < 0)
		return;

	const char* name = message->GetString("name");
	Job* job = FindJob(name);
	if (job == NULL && !fUserMode) {
		_ForwardEventMessage(user, message);
		return;
	}

	BMessage info(uint32(job != NULL ? B_OK : B_NAME_NOT_FOUND));
	if (job != NULL) {
		_GetBaseJobInfo(job, info);

		info.SetInt32("team", job->Team());
		info.SetInt32("default port", job->DefaultPort());
		info.SetBool("enabled", job->IsEnabled());
		info.SetBool("running", job->IsRunning());
		info.SetBool("launched", job->IsLaunched());
		info.SetBool("service", job->IsService());
		if (job->RestartBackoff().IsBackingOff()) {
			info.SetInt64("restart backoff",
				job->RestartBackoff().Delay());
		}

		if (job->Target() != NULL)
			info.SetString("target", job->Target()->Name());

		for (int32 i = 0; i < job->Arguments().CountStrings(); i++)
			info.AddString("launch", job->Arguments().StringAt(i));

		for (int32 i = 0; i < job->Requirements().CountStrings(); i++)
			info.AddString("requires", job->Requirements().StringAt(i));

		PortMap ports;
		job->GetPorts(ports);
		PortMap::const_iterator iterator = ports.begin();
		for (; iterator != ports.end(); iterator++)
			info.AddMessage("port", &iterator->second);
	}
	message->SendReply(&info);
}


void
LaunchDaemon::_HandleGetLaunchLog(BMessage* message)
{
	uid_t user = _GetUserID(message);
	if (user < 0)
		return;

	BMessage filter;
	BString jobName;
	const char* event = NULL;
	int32 limit = 0;
	bool systemOnly = false;
	bool userOnly = false;
	if (message->FindMessage("filter", &filter) == B_OK) {
		limit = filter.GetInt32("limit", 0);
		jobName = filter.GetString("job");
		jobName.ToLower();
		event = filter.GetString("event");
		systemOnly = filter.GetBool("systemOnly");
		userOnly = filter.GetBool("userOnly");
	}

	BMessage info((uint32)B_OK);
	int32 count = 0;

	if (user == 0 || !userOnly) {
		LogItemList::Iterator iterator = fLog.Iterator();
		while (iterator.HasNext()) {
			LogItem* item = iterator.Next();
			if (!item->Matches(jobName.IsEmpty() ? NULL : jobName.String(),
					event)) {
				continue;
			}

			BMessage itemMessage;
			itemMessage.AddUInt64("when", item->When());
			itemMessage.AddInt32("type", (int32)item->Type());
			itemMessage.AddString("message", item->Message());

			BMessage parameter;
			item->GetParameter(parameter);
			itemMessage.AddMessage("parameter", &parameter);

			info.AddMessage("item", &itemMessage);

			// limit == 0 means no limit
			if (++count == limit)
				break;
		}
	}

	// Get the list from the user daemon, and merge it into our reply
	Session* session = FindSession(user);
	if (session != NULL && !systemOnly) {
		if (limit != 0) {
			// Update limit for user daemon
			limit -= count;
			if (limit <= 0) {
				message->SendReply(&info);
				return;
			}
		}

		BMessage request(B_GET_LAUNCH_LOG);
		status_t status = request.AddInt32("user", 0);
		if (status == B_OK && (limit != 0 || !jobName.IsEmpty()
				|| event != NULL)) {
			// Forward filter specification when needed
			status = filter.SetInt32("limit", limit);
			if (status == B_OK)
				status = request.AddMessage("filter", &filter);
		}
		if (status == B_OK)
			status = _SendSessionRequest(session, request, &info);
		if (status == B_OK) {
			// answered by _HandleSessionReply(), with the user part
			return;
		}
	}

	message->SendReply(&info);
}


uid_t
LaunchDaemon::_GetUserID(BMessage* message)
{
	uid_t user = (uid_t)message->GetInt32("user", -1);
	if (user < 0) {
		BMessage reply((uint32)B_BAD_VALUE);
		message->SendReply(&reply);
	}
	return user;
}


void
LaunchDaemon::_ReadPaths(const BStringList& paths)
{
	for (int32 i = 0; i < paths.CountStrings(); i++) {
		BEntry entry(paths.StringAt(i));
		if (entry.InitCheck() != B_OK || !entry.Exists())
			continue;

		_ReadDirectory(NULL, entry);
	}
}


void
LaunchDaemon::_ReadEntry(const char* context, BEntry& entry)
{
	if (entry.IsDirectory())
		_ReadDirectory(context, entry);
	else
		_ReadFile(context, entry);
}


void
LaunchDaemon::_ReadDirectory(const char* context, BEntry& directoryEntry)
{
	BDirectory directory(&directoryEntry);

	BEntry entry;
	while (directory.GetNextEntry(&entry) == B_OK) {
		_ReadEntry(context, entry);
	}
}


status_t
LaunchDaemon::_ReadFile(const char* context, BEntry& entry)
{
	BPath path;
	status_t status = path.SetTo(&entry);
	if (status != B_OK)
		return status;

	SettingsParser parser;
	BMessage message;
	status = parser.ParseFile(path.Path(), message);
	if (status == B_OK) {
		TRACE("launch_daemon: read file %s\n", path.Path());
		_AddJobs(NULL, message);
		_AddTargets(message);
		_AddRunTargets(message);
	}

	return status;
}


void
LaunchDaemon::_AddJobs(Target* target, BMessage& message)
{
	BMessage job;
	for (int32 index = 0; message.FindMessage("service", index,
			&job) == B_OK; index++) {
		_AddJob(target, true, job);
	}

	for (int32 index = 0; message.FindMessage("job", index, &job) == B_OK;
			index++) {
		_AddJob(target, false, job);
	}
}


void
LaunchDaemon::_AddTargets(BMessage& message)
{
	BMessage targetMessage;
	for (int32 index = 0; message.FindMessage("target", index,
			&targetMessage) == B_OK; index++) {
		const char* name = targetMessage.GetString("name");
		if (name == NULL) {
			// TODO: log error
			debug_printf("Target has no name, ignoring it!\n");
			continue;
		}

		Target* target = FindTarget(name);
		if (target == NULL) {
			target = new Target(name);
			_AddTarget(target);
		} else if (targetMessage.GetBool("reset")) {
			// Remove all jobs from this target
			for (JobMap::iterator iterator = fJobs.begin();
					iterator != fJobs.end();) {
				Job* job = iterator->second;
				JobMap::iterator remove = iterator++;

				if (job->Target() == target) {
					fJobs.erase(remove);
					delete job;
				}
			}
		}

		_SetCondition(target, targetMessage);
		_SetEvent(target, targetMessage);
		_SetEnvironment(target, targetMessage);
		_AddJobs(target, targetMessage);

		if (target->Event() != NULL)
			target->Event()->Register(*this);
	}
}


void
LaunchDaemon::_AddRunTargets(BMessage& message)
{
	BMessage runMessage;
	for (int32 index = 0; message.FindMessage("run", index,
			&runMessage) == B_OK; index++) {
		BMessage conditions;
		bool pass = true;
		if (runMessage.FindMessage("if", &conditions) == B_OK) {
			Condition* condition = Conditions::FromMessage(conditions);
			if (condition != NULL) {
				pass = condition->Test(*this);
				debug_printf("Test: %s -> %d\n", condition->ToString().String(),
					pass);
				delete condition;
			} else
				debug_printf("Could not parse condition!\n");
		}

		if (pass) {
			_AddRunTargets(runMessage, NULL);
			_AddRunTargets(runMessage, "then");
		} else {
			_AddRunTargets(runMessage, "else");
		}
	}
}


void
LaunchDaemon::_AddRunTargets(BMessage& message, const char* name)
{
	BMessage targetsMessage;
	BMessage* targets;
	if (name != NULL) {
		targets = &targetsMessage;
		if (message.FindMessage(name, &targetsMessage) != B_OK)
			return;
	} else {
		targets = &message;
	}

	const char* target;
	for (int32 index = 0; targets->FindString("target", index, &target) == B_OK;
			index++) {
		fRunTargets.Add(target);
	}
}


void
LaunchDaemon::_AddJob(Target* target, bool service, BMessage& message)
{
	BString name = message.GetString("name");
	if (name.IsEmpty()) {
		// Invalid job description
		return;
	}
	name.ToLower();

	Job* job = FindJob(name);
	if (job == NULL) {
		TRACE("  add job \"%s\"\n", name.String());

		job = new (std::nothrow) Job(name);
		if (job == NULL)
			return;

		job->SetTeamListener(this);
		job->SetService(service);
		job->SetCreateDefaultPort(service);
		job->SetTarget(target);
	} else
		TRACE("  amend job \"%s\"\n", name.String());

	if (message.HasBool("disabled")) {
		job->SetEnabled(!message.GetBool("disabled", !job->IsEnabled()));
		fLog.JobEnabled(job, job->IsEnabled());
	}

	if (message.HasBool("legacy"))
		job->SetCreateDefaultPort(!message.GetBool("legacy", !service));

	_SetCondition(job, message);
	_SetEvent(job, message);
	_SetEnvironment(job, message);

	BMessage portMessage;
	for (int32 index = 0;
			message.FindMessage("port", index, &portMessage) == B_OK; index++) {
		job->AddPort(portMessage);
	}

	if (message.HasString("launch"))
		message.FindStrings("launch", &job->Arguments());

	const char* requirement;
	for (int32 index = 0;
			message.FindString("requires", index, &requirement) == B_OK;
			index++) {
		job->AddRequirement(requirement);
	}
	if (fInitTarget != NULL)
		job->AddRequirement(fInitTarget->Name());

	fJobs.insert(std::make_pair(job->Title(), job));
}


/*!	Initializes all jobs for the specified target (may be \c NULL).
	Jobs that cannot be initialized, and those that never will be due to
	conditions, will be removed from the list.
*/
void
LaunchDaemon::_InitJobs(Target* target)
{
	for (JobMap::iterator iterator = fJobs.begin(); iterator != fJobs.end();) {
		Job* job = iterator->second;
		JobMap::iterator remove = iterator++;

		if (job->Target() != target)
			continue;

		status_t status = B_NO_INIT;
		if (job->IsEnabled()) {
			// Filter out jobs that have a constant and failing condition
			if (job->Condition() == NULL || !job->Condition()->IsConstant(*this)
				|| job->Condition()->Test(*this)) {
				std::set<BString> dependencies;
				status = job->Init(*this, dependencies);
				if (status == B_OK && job->Event() != NULL)
					status = job->Event()->Register(*this);
			}
		}

		if (status == B_OK) {
			fLog.JobInitialized(job);
		} else {
			if (status != B_NO_INIT) {
				// TODO: log error
				debug_printf("Init \"%s\" failed: %s\n", job->Name(),
					strerror(status));
			}
			fLog.JobIgnored(job, status);

			// Remove jobs that won't be used later on
			fJobs.erase(remove);
			delete job;
		}
	}
}


/*!	Adds all jobs for the specified target (may be \c NULL) to the launch
	queue, except those that are triggered by events that haven't been
	triggered yet.

	Unless \a forceNow is true, the target is only launched if its events,
	if any, have been triggered already, and its conditions are met.
*/
void
LaunchDaemon::_LaunchJobs(Target* target, bool forceNow)
{
	if (!forceNow && target != NULL && (!target->EventHasTriggered()
		|| !target->CheckCondition(*this))) {
		return;
	}

	if (target != NULL && !target->HasLaunched()) {
		target->SetLaunched(true);
		_InitJobs(target);
	}

	for (JobMap::iterator iterator = fJobs.begin(); iterator != fJobs.end();
			iterator++) {
		Job* job = iterator->second;
		if (job->Target() == target)
			_LaunchJob(job);
	}
}


/*!	Stops all running jobs of the specified target (may be \c NULL).
*/
void
LaunchDaemon::_StopJobs(Target* target, bool force)
{
	if (target != NULL && !target->HasLaunched())
		return;

	for (JobMap::reverse_iterator iterator = fJobs.rbegin();
			iterator != fJobs.rend(); iterator++) {
		Job* job = iterator->second;
		if (job->Target() == target)
			_StopJob(job, force);
	}
}


/*!	Checks whether or not the specified \a job can be launched.
	If \a testOnly is \c false, calling this method will trigger a demand
	to the \a job.
*/
bool
LaunchDaemon::_CanLaunchJob(Job* job, uint32 options, bool testOnly)
{
	if (job == NULL || !job->CanBeLaunched())
		return false;

	if ((options & FORCE_NOW) != 0 || job->EventHasTriggered())
		return true;
	return (options & TRIGGER_DEMAND) != 0 && Events::TriggerDemand(job->Event(), testOnly);
}


/*!	Checks recursively if the requirements of the specified job can be launched,
	if they are not running already.
	Calling this method will not trigger a demand for the requirements.
*/
bool
LaunchDaemon::_CanLaunchJobRequirements(Job* job, uint32 options)
{
	int32 count = job->Requirements().CountStrings();
	for (int32 index = 0; index < count; index++) {
		Job* requirement = FindJob(job->Requirements().StringAt(index));
		// running already?
		if (requirement == NULL || requirement->IsRunning() || requirement->IsLaunching())
			continue;
		// can be launched?
		if (_CanLaunchJob(requirement, options, true)
			&& _CanLaunchJobRequirements(requirement, options)) {
			continue;
		}
		// launch again when required job is launched
		requirement->AddPending(job->Name());
		return false;
	}

	return true;
}


/*!	Adds the specified \a job to the launch queue
	queue, except those that are triggered by events.

	Unless \c FORCE_NOW is set, the job is only launched if its events,
	if any, have been triggered already, and its target has been launched.
	\c FORCE_NOW is used for explicit starts by the user.

	Calling this method will trigger a demand event if \c TRIGGER_DEMAND has
	been set.
*/
bool
LaunchDaemon::_LaunchJob(Job* job, uint32 options)
{
	if (job != NULL && (job->IsLaunching() || job->IsRunning()))
		return true;

	if (!_CanLaunchJob(job, options))
		return false;

	// Test if we can launch all requirements
	if (!_CanLaunchJobRequirements(job, options | TRIGGER_DEMAND))
		return false;

	// Actually launch the requirements
	int32 count = job->Requirements().CountStrings();
	for (int32 index = 0; index < count; index++) {
		Job* requirement = FindJob(job->Requirements().StringAt(index));
		if (requirement != NULL) {
			if (requirement->IsLaunching() || requirement->IsRunning())
				continue;

			// TODO: For jobs that have their communication channels set up,
			// we would not need to trigger demand at this point
			if (!_LaunchJob(requirement, options | TRIGGER_DEMAND)) {
				// Failed to put a requirement into the launch queue
				return false;
			}
		}
	}

	if (job->Target() != NULL)
		job->Target()->ResolveSourceFiles();
	if (job->Event() != NULL)
		job->Event()->ResetTrigger();

	if (!job->IsLaunching() && !job->IsRunning()) {
		// A forced (explicit) launch only needs the job's own conditions;
		// automatic launches also wait for the job's target.
		bool conditionMet = (options & FORCE_NOW) != 0
			? job->BaseJob::CheckCondition(*this) : job->CheckCondition(*this);
		if (conditionMet) {
			job->SetLaunching(true);
			status_t status = fJobQueue.AddJob(job);
			if (status != B_OK) {
				debug_printf("Adding job %s to queue failed: %s\n", job->Name(), strerror(status));
				return false;
			}
		} else {
			fLog.JobSkipped(job);

			// job conditions not present, launch
			while (BJob* dependantJob = job->DependantJobAt(0))
				fJobQueue.RemoveDependency(dependantJob, job);
		}
	}

	// Try to launch pending jobs as well. Take them off the pending list
	// first: a pending job launches its requirements, this job among them.
	// When this job was skipped, as its condition is not met, it is neither
	// launching nor running, and would launch the pending job again, and so
	// on, until the stack overflows.
	BStringList pendingJobs = job->Pending();
	job->Pending().MakeEmpty();

	count = pendingJobs.CountStrings();
	for (int32 index = 0; index < count; index++) {
		const BString& name = pendingJobs.StringAt(index);
		Job* pending = FindJob(name);
		if (pending != NULL && !_LaunchJob(pending, 0)
			&& !job->Pending().HasString(name)) {
			// Not in the launch queue yet: try again next time
			job->AddPending(name);
		}
	}

	return true;
}


void
LaunchDaemon::_StopJob(Job* job, bool force)
{
	// TODO: find out which jobs require this job, and don't stop if any,
	// unless force, and then stop them all.
	job->SetEnabled(false);

	if (!job->IsRunning())
		return;

	// A thread asks an application to quit, and sends a signal to anything
	// else: only the registrar knows which it is. While the registrar does
	// not answer, these threads stay, so there are only a few of them, and
	// the job waits for one of them. It gets the signal right away only if
	// no thread at all can do that.
	StopRequest* stop = new (std::nothrow) StopRequest(job->Team(),
		job->DefaultPort(), job->Token());
	if (stop != NULL && sStopRequests.Add(stop) == B_OK)
		return;

	send_signal(job->Team(), SIGTERM);
}


void
LaunchDaemon::_AddTarget(Target* target)
{
	fTargets.insert(std::make_pair(target->Title(), target));
}


void
LaunchDaemon::_SetCondition(BaseJob* job, const BMessage& message)
{
	Condition* condition = job->Condition();
	bool updated = false;

	BMessage conditions;
	if (message.FindMessage("if", &conditions) == B_OK) {
		condition = Conditions::FromMessage(conditions);
		updated = true;
	}

	if (message.GetBool("no_safemode")) {
		condition = Conditions::AddNotSafeMode(condition);
		updated = true;
	}

	if (updated)
		job->SetCondition(condition);
}


void
LaunchDaemon::_SetEvent(BaseJob* job, const BMessage& message)
{
	Event* event = job->Event();
	bool updated = false;

	BMessage events;
	if (message.FindMessage("on", &events) == B_OK) {
		event = Events::FromMessage(this, events);
		updated = true;
	}

	if (message.GetBool("on_demand")) {
		event = Events::AddOnDemand(this, event);
		updated = true;
	}

	if (updated) {
		TRACE("    event: %s\n", event->ToString().String());
		job->SetEvent(event);
	}
}


void
LaunchDaemon::_SetEnvironment(BaseJob* job, const BMessage& message)
{
	BMessage environmentMessage;
	if (message.FindMessage("env", &environmentMessage) == B_OK)
		job->SetEnvironment(environmentMessage);
}


ExternalEventSource*
LaunchDaemon::_FindExternalEventSource(const char* owner, const char* name) const
{
	if (name == NULL)
		return NULL;

	BString eventName = name;
	eventName.ToLower();

	EventMap::const_iterator found = fEvents.find(eventName);
	if (found != fEvents.end())
		return found->second;

	if (owner == NULL)
		return NULL;

	eventName.Prepend("/");
	eventName.Prepend(get_leaf(owner));

	found = fEvents.find(eventName);
	if (found != fEvents.end())
		return found->second;

	return NULL;
}


void
LaunchDaemon::_ResolveExternalEvents(ExternalEventSource* eventSource,
	const BString& name)
{
	for (JobMap::iterator iterator = fJobs.begin(); iterator != fJobs.end();
			iterator++) {
		Event* externalEvent = Events::ResolveExternalEvent(iterator->second->Event(),
			name, eventSource->Flags());
		if (externalEvent != NULL)
			eventSource->AddDestination(externalEvent);
	}

	// Targets can wait for an event as well (for example, the desktop
	// target waits until the app_server has a desktop)
	for (TargetMap::iterator iterator = fTargets.begin();
			iterator != fTargets.end(); iterator++) {
		Event* externalEvent = Events::ResolveExternalEvent(
			iterator->second->Event(), name, eventSource->Flags());
		if (externalEvent != NULL)
			eventSource->AddDestination(externalEvent);
	}
}


void
LaunchDaemon::_GetBaseJobInfo(BaseJob* job, BMessage& info)
{
	info.SetString("name", job->Name());

	if (job->Event() != NULL)
		info.SetString("event", job->Event()->ToString());

	if (job->Condition() != NULL)
		info.SetString("condition", job->Condition()->ToString());
}


void
LaunchDaemon::_ForwardEventMessage(uid_t user, BMessage* message)
{
	if (fUserMode)
		return;

	// Forward event to user launch_daemon(s)
	if (user == 0) {
		for (SessionMap::iterator iterator = fSessions.begin();
				iterator != fSessions.end(); iterator++) {
			Session* session = iterator->second;
			_SendToSession(session, message);
				// ignore reply
		}
	} else {
		Session* session = FindSession(user);
		if (session != NULL)
			_SendToSession(session, message);
	}
}


status_t
LaunchDaemon::_StartSession(const char* login)
{
	char path[B_PATH_NAME_LENGTH];
	status_t status = get_app_path(path);
	if (status != B_OK)
		return status;

	pid_t pid = -1;
	const char* argv[] = {path, login, NULL};
	status = posix_spawn(&pid, path, NULL, NULL, (char* const*)argv, environ);
	if (status != B_OK)
		return status;

	return B_OK;
}


void
LaunchDaemon::_RetrieveKernelOptions()
{
	char buffer[32];
	size_t size = sizeof(buffer);
	status_t status = _kern_get_safemode_option(B_SAFEMODE_SAFE_MODE, buffer,
		&size);
	if (status == B_OK) {
		fSafeMode = !strncasecmp(buffer, "true", size)
			|| !strncasecmp(buffer, "yes", size)
			|| !strncasecmp(buffer, "on", size)
			|| !strncasecmp(buffer, "enabled", size);
	} else
		fSafeMode = false;
}


void
LaunchDaemon::_SetupEnvironment()
{
	// Determine safemode kernel option
	setenv("SAFEMODE", IsSafeMode() ? "yes" : "no", true);
}


/*!	Basic system initialization that must happen before any jobs are launched.
*/
void
LaunchDaemon::_InitSystem()
{
#ifndef TEST_MODE
	_AddInitJob(new InitRealTimeClockJob());
	_AddInitJob(new InitSharedMemoryDirectoryJob());
	_AddInitJob(new InitTemporaryDirectoryJob());
#endif

	fJobQueue.AddJob(fInitTarget);
}


void
LaunchDaemon::_AddInitJob(BJob* job)
{
	fInitTarget->AddDependency(job);
	fJobQueue.AddJob(job);
}


// #pragma mark -


#ifndef TEST_MODE


static void
open_stdio(int targetFD, int openMode)
{
#ifdef DEBUG
	int fd = open("/dev/dprintf", openMode);
#else
	int fd = open("/dev/null", openMode);
#endif
	if (fd != targetFD) {
		dup2(fd, targetFD);
		close(fd);
	}
}


#endif	// TEST_MODE


static int
user_main(const char* login)
{
	struct passwd* passwd = getpwnam(login);
	if (passwd == NULL)
		return B_NAME_NOT_FOUND;
	if (strcmp(passwd->pw_name, login) != 0)
		return B_NAME_NOT_FOUND;

	// Check if there is a user session running already
	uid_t user = passwd->pw_uid;
	gid_t group = passwd->pw_gid;

	if (setsid() < 0)
		exit(EXIT_FAILURE);

	if (initgroups(login, group) == -1)
		exit(EXIT_FAILURE);
	if (setgid(group) != 0)
		exit(EXIT_FAILURE);
	if (setuid(user) != 0)
		exit(EXIT_FAILURE);

	if (passwd->pw_dir != NULL && passwd->pw_dir[0] != '\0') {
		setenv("HOME", passwd->pw_dir, true);

		if (chdir(passwd->pw_dir) != 0) {
			debug_printf("Could not switch to home dir %s: %s\n",
				passwd->pw_dir, strerror(errno));
		}
	}

	// TODO: take over system jobs, and reserve their names? (by asking parent)
	status_t status;
	LaunchDaemon* daemon = new LaunchDaemon(true, status);
	if (status == B_OK)
		daemon->Run();

	delete daemon;
	return 0;
}


int
main(int argc, char* argv[])
{
	if (argc == 2 && geteuid() == 0)
		return user_main(argv[1]);

	if (find_port(B_LAUNCH_DAEMON_PORT_NAME) >= 0) {
		fprintf(stderr, "The launch_daemon is already running!\n");
		return EXIT_FAILURE;
	}

#ifndef TEST_MODE
	// Make stdin/out/err available
	open_stdio(STDIN_FILENO, O_RDONLY);
	open_stdio(STDOUT_FILENO, O_WRONLY);
	dup2(STDOUT_FILENO, STDERR_FILENO);
#endif

	status_t status;
	LaunchDaemon* daemon = new LaunchDaemon(false, status);
	if (status == B_OK)
		daemon->Run();

	delete daemon;
	return status == B_OK ? EXIT_SUCCESS : EXIT_FAILURE;
}
