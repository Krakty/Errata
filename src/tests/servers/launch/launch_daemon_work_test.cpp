/*
 * Copyright 2026, Thomas Lindell, tlindell@gmail.com.
 * SPDX-License-Identifier: MIT
 */

/*!	What the launch_daemon has to ask the registrar for is done by a few
	threads, and has to be done all the same when more of it comes at once
	than there are threads; and a job that is killed again and again right
	after its launch is launched again with growing delays.

	The test runs a launch_daemon of its own (test_launch_daemon, which
	reads /boot/home/test_launch) and checks three things with it:

	updates	40 applications with the names of 40 of its jobs register
			while the daemon is stopped; then the registrar is stopped and
			the daemon continued, so that it has 40 questions for the
			registrar at once. It must not have more than 8 threads for
			them, and once the registrar runs again every one of the 40
			jobs must have got the port of its application.
	stop	a target with 20 running applications is stopped while the
			registrar is stopped. No application may get a signal; once
			the registrar runs again each of the 20 must have been asked
			to quit (B_QUIT_REQUESTED).
	crash	a job of a target kills itself at once whenever it is launched;
			the event of the target is notified twice, after which such a
			job is launched again. In the 12 seconds after that it must
			have been launched again at least twice and at most 4 times
			(after 1, 2, 4 seconds), not as fast as it can end.

	Stops the registrar for a few seconds, twice: run it in a test system
	only. A child continues it after 90 seconds whatever happens.

	Usage: launch_daemon_work_test <test_launch_daemon> [ <libroot_debug.so> ]
		With the library, the daemon runs with the guarded heap.
	Used by the test itself:
		launch_daemon_work_test --app <signature> <directory>
		launch_daemon_work_test --crash <file>
*/


#include <Application.h>
#include <Message.h>
#include <Messenger.h>
#include <OS.h>
#include <Roster.h>
#include <String.h>

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <LaunchDaemonDefs.h>
#include <MessengerPrivate.h>
#include <TokenSpace.h>


using namespace BPrivate;


static const char* const kLaunchDirectory = "/boot/home/test_launch";
static const char* const kLaunchFile = "/boot/home/test_launch/work_test";
static const char* const kWorkDirectory = "/boot/home/launch_work_test";
static const int32 kUpdateJobs = 40;
static const int32 kStopJobs = 20;

static int sFailures = 0;
static BMessenger sDaemon;
static team_id sDaemonTeam = -1;
static const char* sMarkDirectory = NULL;


static void
check(bool ok, const char* format, ...)
{
	va_list args;
	va_start(args, format);
	printf("%s: ", ok ? "ok" : "FAIL");
	vprintf(format, args);
	printf("\n");
	va_end(args);
	fflush(stdout);

	if (!ok)
		sFailures++;
}


// #pragma mark - the programs the test runs


static void
mark(const char* suffix)
{
	char path[B_PATH_NAME_LENGTH];
	snprintf(path, sizeof(path), "%s/%d.%s", sMarkDirectory, (int)getpid(),
		suffix);
	int fd = open(path, O_WRONLY | O_CREAT, 0644);
	if (fd >= 0)
		close(fd);
}


static void
terminated(int)
{
	mark("term");
	_exit(0);
}


class TestApplication : public BApplication {
public:
	TestApplication(const char* signature)
		:
		BApplication(signature)
	{
	}

	virtual void ReadyToRun()
	{
		mark("run");
	}

	virtual bool QuitRequested()
	{
		mark("quit");
		return true;
	}
};


static int
app_main(const char* signature, const char* directory)
{
	sMarkDirectory = directory;
	signal(SIGTERM, terminated);

	TestApplication app(signature);
	app.Run();
	return 0;
}


static int
crash_main(const char* file)
{
	FILE* out = fopen(file, "a");
	if (out != NULL) {
		fprintf(out, "%" B_PRId64 "\n", system_time());
		fclose(out);
	}
	kill(getpid(), SIGKILL);
	return 1;
}


// #pragma mark - helpers


static status_t
request(BMessage& message, BMessage& reply)
{
	message.AddInt32("user", getuid());
	status_t status = sDaemon.SendMessage(&message, &reply, 5000000LL,
		15000000LL);
	if (status == B_OK)
		status = reply.what;
	return status;
}


static status_t
job_info(const char* name, BMessage& info)
{
	BMessage message(B_GET_LAUNCH_JOB_INFO);
	message.AddString("name", name);
	return request(message, info);
}


static team_id
find_team(const char* argument)
{
	int32 cookie = 0;
	team_info info;
	while (get_next_team_info(&cookie, &info) == B_OK) {
		if (strstr(info.args, argument) != NULL)
			return info.team;
	}
	return -1;
}


static int32
count_threads(team_id team, const char* name)
{
	int32 count = 0;
	int32 cookie = 0;
	thread_info info;
	while (get_next_thread_info(team, &cookie, &info) == B_OK) {
		if (strcmp(info.name, name) == 0)
			count++;
	}
	return count;
}


static bool
has_mark(pid_t team, const char* suffix)
{
	char path[B_PATH_NAME_LENGTH];
	snprintf(path, sizeof(path), "%s/%d.%s", kWorkDirectory, (int)team,
		suffix);
	struct stat st;
	return stat(path, &st) == 0;
}


static bool
team_exists(team_id team)
{
	team_info info;
	return get_team_info(team, &info) == B_OK;
}


static void
job_name(char* buffer, size_t size, const char* kind, int32 index)
{
	snprintf(buffer, size, "x-vnd.test-work-%s-%02d", kind, (int)index);
}


static bool
write_launch_file(const char* self)
{
	mkdir(kLaunchDirectory, 0755);
	mkdir(kWorkDirectory, 0755);

	FILE* file = fopen(kLaunchFile, "w");
	if (file == NULL)
		return false;

	char name[64];

	// jobs that are never launched: their applications are started by the
	// test
	fprintf(file, "target work_test_updates {\n");
	for (int32 i = 0; i < kUpdateJobs; i++) {
		job_name(name, sizeof(name), "update", i);
		fprintf(file, "\tjob %s {\n\t\tlaunch /bin/true\n\t}\n", name);
	}
	fprintf(file, "}\n\n");

	fprintf(file, "target work_test_stop {\n");
	for (int32 i = 0; i < kStopJobs; i++) {
		job_name(name, sizeof(name), "stop", i);
		fprintf(file, "\tjob %s {\n\t\tlaunch %s --app application/%s %s\n"
			"\t}\n", name, self, name, kWorkDirectory);
	}
	fprintf(file, "}\n\n");

	fprintf(file, "target work_test_crash {\n\ton work_test_event\n"
		"\tjob x-vnd.test-work-crash {\n\t\tlaunch %s --crash %s/launches\n"
		"\t}\n}\n", self, kWorkDirectory);

	fclose(file);
	return true;
}


// #pragma mark - updates


static void
test_updates(const char* self, team_id registrar)
{
	char name[64];
	int32 known = 0;
	for (int32 i = 0; i < kUpdateJobs; i++) {
		job_name(name, sizeof(name), "update", i);
		BMessage info;
		if (job_info(name, info) == B_OK
			&& info.GetInt32("default port", 0) < 0) {
			known++;
		}
	}
	check(known == kUpdateJobs, "the daemon has %" B_PRId32 " of %" B_PRId32
		" jobs without a port to begin with", known, kUpdateJobs);

	// their applications register while the daemon does not look
	kill(sDaemonTeam, SIGSTOP);

	pid_t teams[kUpdateJobs];
	for (int32 i = 0; i < kUpdateJobs; i++) {
		job_name(name, sizeof(name), "update", i);
		BString signature("application/");
		signature << name;

		teams[i] = fork();
		if (teams[i] == 0) {
			execl(self, self, "--app", signature.String(), kWorkDirectory,
				(char*)NULL);
			_exit(1);
		}
	}

	int32 running = 0;
	for (int32 tries = 0; tries < 600 && running < kUpdateJobs; tries++) {
		snooze(100000);
		running = 0;
		for (int32 i = 0; i < kUpdateJobs; i++) {
			if (has_mark(teams[i], "run"))
				running++;
		}
	}
	port_id ports[kUpdateJobs];
	int32 registered = 0;
	for (int32 i = 0; i < kUpdateJobs; i++) {
		app_info info;
		ports[i] = -1;
		if (be_roster->GetRunningAppInfo(teams[i], &info) == B_OK) {
			ports[i] = info.port;
			registered++;
		}
	}
	check(running == kUpdateJobs && registered == kUpdateJobs,
		"%" B_PRId32 " applications run, the registrar knows %" B_PRId32,
		running, registered);
	snooze(1000000);
		// (the registrar has told the daemon by now)

	// the daemon asks about all of them at once, and nobody answers
	kill(registrar, SIGSTOP);
	kill(sDaemonTeam, SIGCONT);
	snooze(3000000);

	const int32 threads = count_threads(sDaemonTeam, "default port update");
	int32 updated = 0;
	int32 answered = 0;
	for (int32 i = 0; i < kUpdateJobs; i++) {
		job_name(name, sizeof(name), "update", i);
		BMessage info;
		if (job_info(name, info) == B_OK) {
			answered++;
			if (info.GetInt32("default port", -1) >= 0)
				updated++;
		}
	}
	check(threads >= 1 && threads <= 8, "the daemon has %" B_PRId32
		" threads that ask the registrar (at most 8)", threads);
	check(answered == kUpdateJobs && updated == 0, "the daemon answers "
		"meanwhile (%" B_PRId32 " of %" B_PRId32 " requests), %" B_PRId32
		" jobs have a port while the registrar is stopped", answered,
		kUpdateJobs, updated);

	kill(registrar, SIGCONT);

	int32 right = 0;
	bigtime_t start = system_time();
	for (int32 tries = 0; tries < 300 && right < kUpdateJobs; tries++) {
		snooze(100000);
		right = 0;
		for (int32 i = 0; i < kUpdateJobs; i++) {
			job_name(name, sizeof(name), "update", i);
			BMessage info;
			if (job_info(name, info) == B_OK
				&& info.GetInt32("default port", -1) == ports[i]) {
				right++;
			}
		}
	}
	check(right == kUpdateJobs, "%" B_PRId32 " of %" B_PRId32 " jobs have "
		"the port of their application %.1f s after the registrar was "
		"continued", right, kUpdateJobs,
		(system_time() - start) / 1000000.0);

	bool idle = false;
	for (int32 tries = 0; tries < 100 && !idle; tries++) {
		snooze(100000);
		idle = count_threads(sDaemonTeam, "default port update") == 0;
	}
	check(idle, "none of those threads is left afterwards");

	for (int32 i = 0; i < kUpdateJobs; i++)
		kill(teams[i], SIGKILL);
	for (int32 i = 0; i < kUpdateJobs; i++)
		waitpid(teams[i], NULL, 0);
}


// #pragma mark - stop


static void
test_stop(team_id registrar)
{
	BMessage launch(B_LAUNCH_TARGET);
	launch.AddString("target", "work_test_stop");
	BMessage reply;
	status_t status = request(launch, reply);
	check(status == B_OK, "the target was launched: %s", strerror(status));

	char name[64];
	team_id teams[kStopJobs];
	int32 ready = 0;
	for (int32 tries = 0; tries < 600 && ready < kStopJobs; tries++) {
		snooze(100000);
		ready = 0;
		for (int32 i = 0; i < kStopJobs; i++) {
			job_name(name, sizeof(name), "stop", i);
			BMessage info;
			teams[i] = -1;
			if (job_info(name, info) != B_OK)
				continue;
			teams[i] = info.GetInt32("team", -1);
			if (teams[i] >= 0 && info.GetInt32("default port", -1) >= 0
				&& has_mark(teams[i], "run")) {
				ready++;
			}
		}
	}
	check(ready == kStopJobs, "%" B_PRId32 " of %" B_PRId32 " jobs of the "
		"target run as applications the daemon has a port of", ready,
		kStopJobs);
	snooze(1000000);

	// stop them while nobody tells which of them are applications
	kill(registrar, SIGSTOP);

	BMessage stop(B_STOP_LAUNCH_TARGET);
	stop.AddString("target", "work_test_stop");
	status = request(stop, reply);
	snooze(3000000);

	const int32 threads = count_threads(sDaemonTeam, "stop job");
	int32 signalled = 0;
	int32 alive = 0;
	for (int32 i = 0; i < kStopJobs; i++) {
		if (has_mark(teams[i], "term"))
			signalled++;
		if (team_exists(teams[i]))
			alive++;
	}
	check(status == B_OK && threads >= 1 && threads <= 8, "the target was "
		"stopped (%s), the daemon has %" B_PRId32 " threads that ask the "
		"registrar (at most 8)", strerror(status), threads);
	check(signalled == 0 && alive == kStopJobs, "while the registrar is "
		"stopped, %" B_PRId32 " jobs got a signal, %" B_PRId32 " of %"
		B_PRId32 " still run", signalled, alive, kStopJobs);

	kill(registrar, SIGCONT);

	int32 asked = 0;
	bigtime_t start = system_time();
	for (int32 tries = 0; tries < 300 && asked < kStopJobs; tries++) {
		snooze(100000);
		asked = 0;
		for (int32 i = 0; i < kStopJobs; i++) {
			if (has_mark(teams[i], "quit"))
				asked++;
		}
	}
	snooze(1000000);
	signalled = 0;
	alive = 0;
	for (int32 i = 0; i < kStopJobs; i++) {
		if (has_mark(teams[i], "term"))
			signalled++;
		if (team_exists(teams[i]))
			alive++;
	}
	check(asked == kStopJobs && signalled == 0, "%" B_PRId32 " of %"
		B_PRId32 " jobs were asked to quit %.1f s after the registrar was "
		"continued, %" B_PRId32 " got a signal", asked, kStopJobs,
		(system_time() - start) / 1000000.0, signalled);
	check(alive == 0, "%" B_PRId32 " of them still run", alive);
}


// #pragma mark - crash


static int32
read_launches(bigtime_t* times, int32 max)
{
	char path[B_PATH_NAME_LENGTH];
	snprintf(path, sizeof(path), "%s/launches", kWorkDirectory);
	FILE* file = fopen(path, "r");
	if (file == NULL)
		return 0;

	int32 count = 0;
	char line[64];
	while (fgets(line, sizeof(line), file) != NULL) {
		if (count < max)
			times[count] = strtoll(line, NULL, 10);
		count++;
	}
	fclose(file);
	return count;
}


static void
test_crash()
{
	BMessage event(B_REGISTER_LAUNCH_EVENT);
	event.AddString("name", "work_test_event");
	event.AddString("owner", "x-vnd.test-work-owner");
	event.AddMessenger("source", BMessenger());
	BMessage reply;
	status_t status = request(event, reply);
	check(status == B_OK, "the event was registered: %s", strerror(status));

	BMessage launch(B_LAUNCH_TARGET);
	launch.AddString("target", "work_test_crash");
	status = request(launch, reply);
	check(status == B_OK, "the target was asked for: %s", strerror(status));

	bigtime_t times[64];
	snooze(1000000);
	check(read_launches(times, 64) == 0, "its job is not launched before "
		"the event");

	// the event: the job is launched, and kills itself
	BMessage notify(B_NOTIFY_LAUNCH_EVENT);
	notify.AddString("name", "work_test_event");
	notify.AddString("owner", "x-vnd.test-work-owner");
	notify.AddMessenger("source", BMessenger());
	notify.AddInt32("user", getuid());
	sDaemon.SendMessage(&notify);

	int32 count = 0;
	for (int32 tries = 0; tries < 100 && count < 1; tries++) {
		snooze(100000);
		count = read_launches(times, 64);
	}
	snooze(2000000);
	count = read_launches(times, 64);
	check(count == 1, "the job was launched %" B_PRId32 " times after the "
		"event (once: nothing launches a job again that was killed)",
		count);

	// the event again, as after a restart of the app_server: the job that
	// was killed is launched again, and again when it is killed again
	const bigtime_t again = system_time();
	sDaemon.SendMessage(&notify);
	snooze(12000000);

	count = read_launches(times, 64);
	const int32 after = count - 1;
	bigtime_t shortest = B_INFINITE_TIMEOUT;
	for (int32 i = 2; i < count && i < 64; i++) {
		if (times[i] - times[i - 1] < shortest)
			shortest = times[i] - times[i - 1];
	}
	printf("launches after the second event:");
	for (int32 i = 1; i < count && i < 64; i++)
		printf(" +%.1f s", (times[i] - again) / 1000000.0);
	printf("\n");
	check(after >= 3 && after <= 5, "the job was launched %" B_PRId32
		" times in the 12 s after the event came again (3 to 5: at once, "
		"and after 1, 2 and 4 s)", after);
	check(count < 3 || shortest >= 800000, "the shortest time between two "
		"of these launches is %.2f s (at least 0.8 s)",
		shortest / 1000000.0);
}


// #pragma mark -


int
main(int argc, char** argv)
{
	if (argc == 4 && strcmp(argv[1], "--app") == 0)
		return app_main(argv[2], argv[3]);
	if (argc == 3 && strcmp(argv[1], "--crash") == 0)
		return crash_main(argv[2]);
	if (argc < 2 || argc > 3 || argv[1][0] == '-') {
		fprintf(stderr, "Usage: %s <test_launch_daemon> "
			"[ <libroot_debug.so> ]\n", argv[0]);
		return 1;
	}

	char self[B_PATH_NAME_LENGTH];
	if (realpath(argv[0], self) == NULL) {
		printf("FAIL: can't find myself: %s\n", strerror(errno));
		return 1;
	}

	team_id registrar = find_team("servers/registrar");
	if (registrar < 0) {
		printf("FAIL: no registrar\n");
		return 1;
	}

	system("rm -rf /boot/home/launch_work_test");
	if (!write_launch_file(self)) {
		printf("FAIL: can't write %s: %s\n", kLaunchFile, strerror(errno));
		return 1;
	}

	// the launch_daemon of the test
	fflush(stdout);
	pid_t daemon = fork();
	if (daemon == 0) {
		if (argc == 3) {
			setenv("LD_PRELOAD", argv[2], 1);
			setenv("MALLOC_DEBUG", "g", 1);
		}
		execl(argv[1], argv[1], "user", (char*)NULL);
		_exit(1);
	}
	sDaemonTeam = daemon;

	// whatever happens, nothing stays stopped
	pid_t guard = fork();
	if (guard == 0) {
		snooze(90000000);
		kill(registrar, SIGCONT);
		kill(daemon, SIGCONT);
		_exit(0);
	}

	port_id port = -1;
	for (int32 tries = 0; tries < 300 && port < 0; tries++) {
		snooze(100000);
		int32 cookie = 0;
		port_info info;
		while (get_next_port_info(daemon, &cookie, &info) == B_OK) {
			if (strcmp(info.name, "AppPort") == 0) {
				port = info.port;
				break;
			}
		}
	}
	if (port < 0) {
		printf("FAIL: %s does not run, or has no port\n", argv[1]);
		kill(daemon, SIGKILL);
		kill(guard, SIGKILL);
		return 1;
	}
	BMessenger::Private daemonPrivate(sDaemon);
	daemonPrivate.SetTo(daemon, port, B_PREFERRED_TOKEN);
	snooze(3000000);
		// (it reads its files and starts to watch the roster)

	printf("launch_daemon of the test: team %d, port %" B_PRId32 "%s\n",
		(int)daemon, port, argc == 3 ? ", with the guarded heap" : "");

	printf("updates:\n");
	test_updates(self, registrar);
	printf("stop:\n");
	test_stop(registrar);
	printf("crash:\n");
	test_crash();

	check(team_exists(daemon), "the launch_daemon of the test still runs");

	kill(registrar, SIGCONT);
	kill(guard, SIGKILL);
	waitpid(guard, NULL, 0);
	kill(daemon, SIGKILL);
	waitpid(daemon, NULL, 0);
	system("rm -rf /boot/home/launch_work_test "
		"/boot/home/test_launch/work_test");

	if (sFailures > 0) {
		printf("FAILED: %d checks\n", sFailures);
		return 1;
	}

	printf("PASSED\n");
	return 0;
}
