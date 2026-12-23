/*
 * Copyright 2026, Thomas Lindell, tlindell@gmail.com.
 * SPDX-License-Identifier: MIT
 */

/*!	The launch_daemon does not handle a message of another team that names
	the daemon, or a port of one of its jobs, as the address to reply to:
	the reply would arrive there as a message of the launch_daemon.

	A job that sends the daemon a message without waiting for the answer
	names a port of a job, too: its own looper port, which BMessenger fills
	in. That is an ordinary message and has to be handled.

	The test runs a launch_daemon of its own (test_launch_daemon, which
	reads /boot/home/test_launch) with an application of this test as a
	job, a service that is never started and a job that is never launched.
	It checks that

	- the application, which asks for the launch data of its own job as
	  the first thing it does, gets them, and a request for the launch
	  data of a job that is not launched is answered at once (B_NO_INIT)
	  instead of being kept;
	- a request to disable the service that this program sends with the
	  application's port as the reply address is not acted on;
	- the same request sent by the application itself, one-way, is;
	- this program can enable the service again the usual way.

	Run it as root in a test system.

	Usage: launch_daemon_job_message_test <test_launch_daemon>
*/


#include <Application.h>
#include <Message.h>
#include <Messenger.h>
#include <OS.h>

#include <errno.h>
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
static const char* const kLaunchFile
	= "/boot/home/test_launch/job_message_test";
static const char* const kWorkDirectory = "/boot/home/job_message_test";
static const char* const kAppFile = "/boot/home/job_message_test/app";
static const char* const kGoFile = "/boot/home/job_message_test/go";
static const char* const kSentFile = "/boot/home/job_message_test/sent";
static const char* const kDataFile = "/boot/home/job_message_test/data";
static const char* const kIdleJob = "x-vnd.test-jobmsg-idle";
static const char* const kAppJob = "x-vnd.test-jobmsg-app";
static const char* const kService = "x-vnd.test-jobmsg-service";
static const char* const kTarget = "job_message_test";

static int sFailures = 0;
static BMessenger sDaemon;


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


static BMessage
disable_request()
{
	BMessage message(B_ENABLE_LAUNCH_JOB);
	message.AddInt32("user", getuid());
	message.AddString("name", kService);
	message.AddBool("enable", false);
	return message;
}


// #pragma mark - the application that is the job


static status_t
app_sender(void*)
{
	// wait until the test says where the launch_daemon is
	int daemonTeam = -1;
	int daemonPort = -1;
	for (int32 tries = 0; tries < 1200; tries++) {
		FILE* go = fopen(kGoFile, "r");
		if (go != NULL) {
			const int count = fscanf(go, "%d %d", &daemonTeam, &daemonPort);
			fclose(go);
			if (count == 2)
				break;
		}
		snooze(100000);
	}
	if (daemonPort < 0)
		return B_ERROR;

	BMessenger daemon;
	BMessenger::Private(daemon).SetTo(daemonTeam, daemonPort,
		B_PREFERRED_TOKEN);

	// one-way: the reply address is this application's looper port
	BMessage message = disable_request();
	const status_t status = daemon.SendMessage(&message);

	FILE* sent = fopen(kSentFile, "w");
	if (sent != NULL) {
		fprintf(sent, "%d\n", (int)status);
		fclose(sent);
	}
	return B_OK;
}


class JobApp : public BApplication {
public:
	JobApp(const char* signature)
		:
		BApplication(signature)
	{
	}

	virtual void ReadyToRun()
	{
		FILE* file = fopen(kAppFile, "w");
		if (file != NULL) {
			fprintf(file, "%d %d\n", (int)Team(),
				(int)BMessenger::Private(be_app_messenger).Port());
			fclose(file);
		}

		resume_thread(spawn_thread(app_sender, "job message sender",
			B_NORMAL_PRIORITY, NULL));
	}
};


/*!	The first thing the application does: it asks the launch_daemon that
	has launched it (its parent) for the launch data of its own job, as an
	application does for its ports, and notes the answer.
*/
static void
ask_for_launch_data()
{
	port_id daemonPort = -1;
	int32 cookie = 0;
	port_info info;
	while (get_next_port_info(getppid(), &cookie, &info) == B_OK) {
		if (strcmp(info.name, B_SESSION_LAUNCH_DAEMON_PORT_NAME) == 0) {
			daemonPort = info.port;
			break;
		}
	}

	BMessenger daemon;
	BMessenger::Private(daemon).SetTo(getppid(), daemonPort,
		B_PREFERRED_TOKEN);
	BMessage request(B_GET_LAUNCH_DATA);
	request.AddInt32("user", getuid());
	request.AddString("name", kAppJob);
	BMessage reply;
	const bigtime_t start = system_time();
	status_t status = daemon.SendMessage(&request, &reply, 5000000LL,
		20000000LL);
	if (status == B_OK)
		status = reply.what;

	FILE* file = fopen(kDataFile, "w");
	if (file != NULL) {
		fprintf(file, "%d %d %d\n", (int)status,
			(int)reply.GetInt32("team", -1),
			(int)((system_time() - start) / 1000));
		fclose(file);
	}
}


static int
app_main(const char* signature)
{
	ask_for_launch_data();

	JobApp app(signature);
	app.Run();
	return 0;
}


// #pragma mark - the test


static status_t
send(BMessage& message, BMessage* _reply = NULL)
{
	BMessage reply;
	status_t status = sDaemon.SendMessage(&message, &reply, 5000000LL,
		20000000LL);
	if (status == B_OK)
		status = reply.what;
	if (_reply != NULL)
		*_reply = reply;
	return status;
}


static status_t
job_info(const char* name, BMessage& info)
{
	BMessage message(B_GET_LAUNCH_JOB_INFO);
	message.AddInt32("user", getuid());
	message.AddString("name", name);
	return send(message, &info);
}


static bool
service_enabled()
{
	BMessage info;
	return job_info(kService, info) == B_OK && info.GetBool("enabled");
}


static bool
write_launch_file(const char* self)
{
	mkdir(kLaunchDirectory, 0755);
	mkdir(kWorkDirectory, 0755);

	FILE* file = fopen(kLaunchFile, "w");
	if (file == NULL)
		return false;

	fprintf(file, "service %s {\n\tlaunch /bin/true\n\ton_demand\n}\n\n",
		kService);
	fprintf(file, "target %s {\n\tjob %s {\n\t\tlaunch %s --app "
		"application/%s\n\t}\n}\n\n", kTarget, kAppJob, self, kAppJob);
	// a job that is never launched: its target is not
	fprintf(file, "target job_message_test_idle {\n\tjob %s {\n"
		"\t\tlaunch /bin/true\n\t}\n}\n", kIdleJob);

	fclose(file);
	return true;
}


int
main(int argc, char** argv)
{
	if (argc == 3 && strcmp(argv[1], "--app") == 0)
		return app_main(argv[2]);
	if (argc != 2 || argv[1][0] == '-') {
		fprintf(stderr, "Usage: %s <test_launch_daemon>\n", argv[0]);
		return 1;
	}
	if (geteuid() != 0) {
		printf("FAIL: to be run as root\n");
		return 1;
	}

	char self[B_PATH_NAME_LENGTH];
	if (realpath(argv[0], self) == NULL) {
		printf("FAIL: can't find myself: %s\n", strerror(errno));
		return 1;
	}

	system("rm -rf /boot/home/job_message_test");
	if (!write_launch_file(self)) {
		printf("FAIL: can't write %s: %s\n", kLaunchFile, strerror(errno));
		return 1;
	}

	fflush(stdout);
	pid_t daemon = fork();
	if (daemon == 0) {
		execl(argv[1], argv[1], "user", (char*)NULL);
		_exit(1);
	}

	port_id port = -1;
	for (int32 tries = 0; tries < 300 && port < 0; tries++) {
		snooze(100000);
		int32 cookie = 0;
		port_info info;
		while (get_next_port_info(daemon, &cookie, &info) == B_OK) {
			if (strcmp(info.name, B_SESSION_LAUNCH_DAEMON_PORT_NAME) == 0) {
				port = info.port;
				break;
			}
		}
	}
	if (port < 0) {
		printf("FAIL: %s does not run, or has no port\n", argv[1]);
		kill(daemon, SIGKILL);
		return 1;
	}
	BMessenger::Private(sDaemon).SetTo(daemon, port, B_PREFERRED_TOKEN);
	snooze(3000000);

	// launch the application
	BMessage launch(B_LAUNCH_TARGET);
	launch.AddInt32("user", getuid());
	launch.AddString("target", kTarget);
	status_t status = send(launch);
	check(status == B_OK, "the target with the application is launched: %s",
		strerror(status));

	// its team and looper port, as it says, and as the daemon knows them
	int appTeam = -1;
	int appPort = -1;
	BMessage info;
	bool known = false;
	for (int32 tries = 0; tries < 300 && !known; tries++) {
		snooze(100000);
		FILE* file = fopen(kAppFile, "r");
		if (file != NULL) {
			if (fscanf(file, "%d %d", &appTeam, &appPort) != 2)
				appPort = -1;
			fclose(file);
		}
		known = appPort >= 0 && job_info(kAppJob, info) == B_OK
			&& info.GetInt32("team", -1) == appTeam
			&& info.GetInt32("default port", -1) == appPort;
	}
	check(known, "the application runs as team %d with looper port %d; the "
		"launch_daemon has team %" B_PRId32 " and port %" B_PRId32
		" for its job", appTeam, appPort, info.GetInt32("team", -1),
		info.GetInt32("default port", -1));
	check(service_enabled(), "%s is enabled", kService);

	// launch data: the job that was being launched has got its own, and
	// for a job that is not launched the answer comes at once and says so
	int dataStatus = 1;
	int dataTeam = -1;
	int dataTime = -1;
	FILE* dataFile = fopen(kDataFile, "r");
	if (dataFile != NULL) {
		if (fscanf(dataFile, "%d %d %d", &dataStatus, &dataTeam, &dataTime)
				!= 3) {
			dataStatus = 1;
		}
		fclose(dataFile);
	}
	check(dataStatus == B_OK && dataTeam == appTeam, "the application "
		"asked for the launch data of its job when it started: %s, team %d, "
		"after %d ms", dataStatus == 1 ? "no answer noted"
			: strerror(dataStatus), dataTeam, dataTime);

	BMessage idle(B_GET_LAUNCH_DATA);
	idle.AddInt32("user", getuid());
	idle.AddString("name", kIdleJob);
	const bigtime_t asked = system_time();
	status = send(idle);
	check(status == B_NO_INIT, "the launch data of %s, a job that is not "
		"launched: %s after %.2f s", kIdleJob, strerror(status),
		(system_time() - asked) / 1000000.0);

	if (known) {
		// this program, naming the port of the job as the reply address
		BMessenger appMessenger;
		BMessenger::Private(appMessenger).SetTo(appTeam, appPort,
			B_PREFERRED_TOKEN);
		BMessage message = disable_request();
		status = sDaemon.SendMessage(&message, appMessenger, 5000000LL);
		snooze(1500000);
		check(status == B_OK && service_enabled(), "a request to disable "
			"it, sent by this program with the job's port as the reply "
			"address (%s): the service is %s", strerror(status),
			service_enabled() ? "enabled" : "DISABLED");

		// the application itself
		FILE* go = fopen(kGoFile, "w");
		if (go != NULL) {
			fprintf(go, "%d %d\n", (int)daemon, (int)port);
			fclose(go);
		}
		int sent = 1;
		bool disabled = false;
		for (int32 tries = 0; tries < 150 && !disabled; tries++) {
			snooze(100000);
			disabled = !service_enabled();
		}
		FILE* sentFile = fopen(kSentFile, "r");
		if (sentFile != NULL) {
			if (fscanf(sentFile, "%d", &sent) != 1)
				sent = 1;
			fclose(sentFile);
		}
		check(sent == B_OK && disabled, "the same request sent by the job "
			"itself, one-way (%s): the service is %s",
			sent == 1 ? "not sent" : strerror(sent),
			disabled ? "disabled" : "STILL ENABLED");
	}

	BMessage enable(B_ENABLE_LAUNCH_JOB);
	enable.AddInt32("user", getuid());
	enable.AddString("name", kService);
	enable.AddBool("enable", true);
	status = send(enable);
	check(status == B_OK && service_enabled(), "this program enables it "
		"again: %s", strerror(status));

	team_info teamInfo;
	check(get_team_info(daemon, &teamInfo) == B_OK, "the launch_daemon of "
		"the test still runs");

	if (appTeam >= 0)
		kill(appTeam, SIGKILL);
	kill(daemon, SIGKILL);
	waitpid(daemon, NULL, 0);
	unlink(kLaunchFile);
	system("rm -rf /boot/home/job_message_test");

	if (sFailures > 0) {
		printf("FAILED: %d checks\n", sFailures);
		return 1;
	}

	printf("PASSED\n");
	return 0;
}
