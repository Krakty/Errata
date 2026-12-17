/*
 * Copyright 2006-2026, Haiku, Inc. All Rights Reserved.
 * Distributed under the terms of the MIT License.
 *
 * Authors:
 *		Axel Dörfler, axeld@pinc-software.de
 */


#include "Services.h"

#include <new>

#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <spawn.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <syslog.h>

#include <Application.h>
#include <Autolock.h>
#include <AutoDeleter.h>
#include <MessageRunner.h>
#include <NetworkAddress.h>
#include <NetworkSettings.h>

#include <NetServer.h>


using namespace std;
using namespace BNetworkKit;


struct service_connection {
	struct service* owner;
	int		socket;
	BNetworkServiceAddressSettings address;

	//service_connection() : owner(NULL), socket(-1) {}

	int Family() const { return address.Family(); }
	int Protocol() const { return address.Protocol(); }
	int Type() const { return address.Type(); }
	const BNetworkAddress& Address() const { return address.Address(); }

	bool operator==(const struct service_connection& other) const;
};

typedef std::vector<service_connection> ConnectionList;
typedef std::vector<std::string> StringList;

struct service {
	std::string		name;
	StringList		arguments;
	uid_t			user;
	gid_t			group;
	ConnectionList	connections;
	uint32			update;
	bool			stand_alone;
	pid_t			process;
	uint32			serial;
		// tells a restarted or replaced service from the old one
	bigtime_t		started;
	bigtime_t		restart_delay;

	~service();
	bool operator!=(const struct service& other) const;
	bool operator==(const struct service& other) const;
};


static const bigtime_t kMinRestartDelay = 1000000LL;
static const bigtime_t kMaxRestartDelay = 60000000LL;
	// a stand-alone service that dies is started again after a delay that
	// doubles each time it dies again within kMaxRestartDelay of its start


struct service_output {
	int				fd;
	std::string		name;
	pid_t			pid;
};


struct service_child {
	std::string		name;
	uint32			serial;
	pid_t			pid;
	bool			report;
};


/*!	Writes what a stand-alone service prints to the syslog, a line at a
	time: the net_server's own standard output goes nowhere.
*/
static status_t
service_output_reader(void* data)
{
	service_output* output = (service_output*)data;
	char buffer[1024];
	size_t length = 0;

	while (true) {
		ssize_t bytesRead = read(output->fd, buffer + length,
			sizeof(buffer) - 1 - length);
		if (bytesRead < 0 && errno == B_INTERRUPTED)
			continue;
		if (bytesRead <= 0)
			break;
		length += bytesRead;

		char* start = buffer;
		char* end = buffer + length;
		char* newLine;
		while ((newLine = (char*)memchr(start, '\n', end - start)) != NULL) {
			*newLine = '\0';
			if (newLine > start) {
				syslog(LOG_NOTICE, "%s[%" B_PRId32 "]: %s",
					output->name.c_str(), output->pid, start);
			}
			start = newLine + 1;
		}
		length = end - start;
		if (length == sizeof(buffer) - 1) {
			// line too long: log what we have
			buffer[length] = '\0';
			syslog(LOG_NOTICE, "%s[%" B_PRId32 "]: %s", output->name.c_str(),
				output->pid, buffer);
			length = 0;
		} else
			memmove(buffer, start, length);
	}

	if (length > 0) {
		buffer[length] = '\0';
		syslog(LOG_NOTICE, "%s[%" B_PRId32 "]: %s", output->name.c_str(),
			output->pid, buffer);
	}

	close(output->fd);
	delete output;
	return B_OK;
}


/*!	Waits for a service process to exit (so that it does not stay around as
	a dead child), and tells the Services handler about it, through the
	application, for a stand-alone service.
*/
static status_t
service_child_waiter(void* data)
{
	service_child* child = (service_child*)data;

	int status;
	pid_t result;
	do {
		result = waitpid(child->pid, &status, 0);
	} while (result < 0 && errno == B_INTERRUPTED);

	if (result == child->pid && child->report) {
		BMessage message(kMsgServiceExited);
		message.AddString("name", child->name.c_str());
		message.AddUInt32("serial", child->serial);
		message.AddInt32("pid", child->pid);
		message.AddInt32("status", status);
		be_app_messenger.SendMessage(&message);
	}

	delete child;
	return B_OK;
}


//	#pragma mark -


bool
service_connection::operator==(const struct service_connection& other) const
{
	return address == other.address;
}


//	#pragma mark -


service::~service()
{
	// close all open sockets
	ConnectionList::const_iterator iterator = connections.begin();
	for (; iterator != connections.end(); iterator++) {
		const service_connection& connection = *iterator;

		close(connection.socket);
	}
}


bool
service::operator!=(const struct service& other) const
{
	return !(*this == other);
}


bool
service::operator==(const struct service& other) const
{
	if (name != other.name
		|| arguments.size() != other.arguments.size()
		|| connections.size() != other.connections.size()
		|| stand_alone != other.stand_alone)
		return false;

	// Compare arguments

	for(size_t i = 0; i < arguments.size(); i++) {
		if (arguments[i] != other.arguments[i])
			return false;
	}

	// Compare connections

	ConnectionList::const_iterator iterator = connections.begin();
	for (; iterator != connections.end(); iterator++) {
		const service_connection& connection = *iterator;

		// Find address in other addresses

		ConnectionList::const_iterator otherIterator
			= other.connections.begin();
		for (; otherIterator != other.connections.end(); otherIterator++) {
			if (connection == *otherIterator)
				break;
		}

		if (otherIterator == other.connections.end())
			return false;
	}

	return true;
}


//	#pragma mark -


Services::Services(const BMessage& services)
	:
	fListener(-1),
	fUpdate(0),
	fNextSerial(1),
	fMaxSocket(0)
{
	// setup pipe to communicate with the listener thread - as the listener
	// blocks on select(), we need a mechanism to interrupt it
	if (pipe(&fReadPipe) < 0) {
		fReadPipe = -1;
		return;
	}

	fcntl(fReadPipe, F_SETFD, FD_CLOEXEC);
	fcntl(fWritePipe, F_SETFD, FD_CLOEXEC);

	FD_ZERO(&fSet);
	FD_SET(fReadPipe, &fSet);

	fMinSocket = fWritePipe + 1;
	fMaxSocket = fWritePipe + 1;

	_Update(services);

	fListener = spawn_thread(_Listener, "services listener", B_NORMAL_PRIORITY,
		this);
	if (fListener >= B_OK)
		resume_thread(fListener);
}


Services::~Services()
{
	wait_for_thread(fListener, NULL);

	close(fReadPipe);
	close(fWritePipe);

	// stop all services

	while (!fNameMap.empty()) {
		_StopService(fNameMap.begin()->second);
	}
}


status_t
Services::InitCheck() const
{
	return fListener >= B_OK ? B_OK : fListener;
}


void
Services::MessageReceived(BMessage* message)
{
	switch (message->what) {
		case kMsgUpdateServices:
			_Update(*message);
			break;

		case kMsgServiceExited:
			_ServiceExited(*message);
			break;

		case kMsgRestartService:
			_RestartService(*message);
			break;

		case kMsgIsServiceRunning:
		{
			const char* name = message->GetString("name");
			if (name == NULL)
				break;

			BMessage reply(B_REPLY);
			reply.AddString("name", name);
			reply.AddBool("running", fNameMap.find(name) != fNameMap.end());
			message->SendReply(&reply);
			break;
		}

		default:
			BHandler::MessageReceived(message);
	}
}


void
Services::_NotifyListener(bool quit)
{
	write(fWritePipe, quit ? "q" : "u", 1);
}


void
Services::_UpdateMinMaxSocket(int socket)
{
	if (socket >= fMaxSocket)
		fMaxSocket = socket + 1;
	if (socket < fMinSocket)
		fMinSocket = socket;
}


status_t
Services::_StartService(struct service& service)
{
	if (service.stand_alone && service.process == -1) {
		status_t status = _LaunchService(service, -1);
		if (status == B_OK) {
			// add service
			fNameMap[service.name] = &service;
			service.update = fUpdate;
		}
		return status;
	}

	// create socket

	bool failed = false;
	ConnectionList::iterator iterator = service.connections.begin();
	for (; iterator != service.connections.end(); iterator++) {
		service_connection& connection = *iterator;

		connection.socket = socket(connection.Family(),
			connection.Type(), connection.Protocol());
		if (connection.socket < 0
			|| bind(connection.socket, connection.Address(),
				connection.Address().Length()) < 0
			|| fcntl(connection.socket, F_SETFD, FD_CLOEXEC) < 0) {
			failed = true;
			break;
		}

		if (connection.Type() == SOCK_STREAM
			&& listen(connection.socket, 50) < 0) {
			failed = true;
			break;
		}
	}

	if (failed) {
		// open sockets will be closed when the service is deleted
		return errno;
	}

	// add service to maps and activate it

	fNameMap[service.name] = &service;
	service.update = fUpdate;

	iterator = service.connections.begin();
	for (; iterator != service.connections.end(); iterator++) {
		service_connection& connection = *iterator;

		fSocketMap[connection.socket] = &connection;
		_UpdateMinMaxSocket(connection.socket);
		FD_SET(connection.socket, &fSet);
	}

	_NotifyListener();
	syslog(LOG_INFO, "Starting service '%s'", service.name.c_str());
	return B_OK;
}


status_t
Services::_StopService(struct service* service)
{
	syslog(LOG_INFO, "Stop service '%s'", service->name.c_str());

	// remove service from maps
	{
		ServiceNameMap::iterator iterator = fNameMap.find(service->name);
		if (iterator != fNameMap.end())
			fNameMap.erase(iterator);
	}

	if (!service->stand_alone) {
		ConnectionList::const_iterator iterator = service->connections.begin();
		for (; iterator != service->connections.end(); iterator++) {
			const service_connection& connection = *iterator;

			ServiceSocketMap::iterator socketIterator
				= fSocketMap.find(connection.socket);
			if (socketIterator != fSocketMap.end())
				fSocketMap.erase(socketIterator);

			close(connection.socket);
			FD_CLR(connection.socket, &fSet);
		}
	}

	// Shutdown the running server, if any
	if (service->process != -1) {
		syslog(LOG_INFO, "Sending SIGTERM to service %s (%" B_PRId32 ")",
			service->name.c_str(), service->process);
		kill(-service->process, SIGTERM);
	}

	delete service;
	return B_OK;
}


status_t
Services::_ToService(const BMessage& message, struct service*& service)
{
	BNetworkServiceSettings settings(message);
	status_t status = settings.InitCheck();
	if (status != B_OK)
		return status;
	if (!settings.IsEnabled())
		return B_NAME_NOT_FOUND;

	service = new (std::nothrow) ::service;
	if (service == NULL)
		return B_NO_MEMORY;

	service->name = settings.Name();
	service->stand_alone = settings.IsStandAlone();
	service->process = -1;
	service->serial = fNextSerial++;
	service->started = 0;
	service->restart_delay = 0;

	// Copy launch arguments
	for (int32 i = 0; i < settings.CountArguments(); i++)
		service->arguments.push_back(settings.ArgumentAt(i));

	// Copy addresses to listen to
	for (int32 i = 0; i < settings.CountAddresses(); i++) {
		const BNetworkServiceAddressSettings& address = settings.AddressAt(i);
		service_connection connection;
		connection.owner = service;
		connection.socket = -1;
		connection.address = address;

		service->connections.push_back(connection);
	}

	return B_OK;
}


void
Services::_Update(const BMessage& services)
{
	BAutolock locker(fLock);
	fUpdate++;

	BMessage message;
	for (int32 index = 0; services.FindMessage("service", index,
			&message) == B_OK; index++) {
		struct service* service;
		if (_ToService(message, service) != B_OK)
			continue;

		ServiceNameMap::iterator iterator = fNameMap.find(service->name);
		if (iterator == fNameMap.end()) {
			// this service does not exist yet, start it
			syslog(LOG_INFO, "New service %s", service->name.c_str());
			_StartService(*service);
		} else {
			// this service does already exist - check for any changes

			if (*service != *iterator->second) {
				syslog(LOG_INFO, "Restart service %s", service->name.c_str());
				_StopService(iterator->second);
				_StartService(*service);
			} else
				iterator->second->update = fUpdate;
		}
	}

	// stop all services that are not part of the update message

	ServiceNameMap::iterator iterator = fNameMap.begin();
	while (iterator != fNameMap.end()) {
		struct service* service = iterator->second;
		iterator++;

		if (service->update != fUpdate) {
			// this service has to be removed
			_StopService(service);
		}
	}
}


status_t
Services::_LaunchService(struct service& service, int socket)
{
	syslog(LOG_INFO, "Launch service: %s", service.arguments[0].c_str());

	if (socket != -1 && fcntl(socket, F_SETFD, 0) < 0) {
		// could not clear FD_CLOEXEC on socket
		return errno;
	}

	posix_spawnattr_t attr;
	status_t status = posix_spawnattr_init(&attr);
	if (status != 0)
		return status;
	CObjectDeleter<posix_spawnattr_t, int, posix_spawnattr_destroy>
		attrDeleter(&attr);

	posix_spawn_file_actions_t fileActions;
	status = posix_spawn_file_actions_init(&fileActions);
	if (status != 0)
		return status;
	CObjectDeleter<posix_spawn_file_actions_t, int, posix_spawn_file_actions_destroy>
		actionsDeleter(&fileActions);

	// make sure the child has its own session, and doesn't accidentally quit
	// the net_server
	posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETSID);

	int outputPipe[2] = { -1, -1 };
	if (socket != -1) {
		// replace standard input/output in the child
		posix_spawn_file_actions_adddup2(&fileActions, socket, STDIN_FILENO);
		posix_spawn_file_actions_adddup2(&fileActions, socket, STDOUT_FILENO);
		posix_spawn_file_actions_adddup2(&fileActions, socket, STDERR_FILENO);
		posix_spawn_file_actions_addclose(&fileActions, socket);
	} else {
		// A stand-alone service: no input, and its output goes to the
		// syslog, so that it is not lost when it fails to start.
		posix_spawn_file_actions_addopen(&fileActions, STDIN_FILENO,
			"/dev/null", O_RDONLY, 0);
		if (pipe(outputPipe) == 0) {
			fcntl(outputPipe[0], F_SETFD, FD_CLOEXEC);
			fcntl(outputPipe[1], F_SETFD, FD_CLOEXEC);
			posix_spawn_file_actions_adddup2(&fileActions, outputPipe[1],
				STDOUT_FILENO);
			posix_spawn_file_actions_adddup2(&fileActions, outputPipe[1],
				STDERR_FILENO);
		} else {
			outputPipe[0] = outputPipe[1] = -1;
			posix_spawn_file_actions_addopen(&fileActions, STDOUT_FILENO,
				"/dev/null", O_WRONLY, 0);
			posix_spawn_file_actions_adddup2(&fileActions, STDOUT_FILENO,
				STDERR_FILENO);
		}
	}

	// build argument array
	const char** args = (const char**)malloc(
		(service.arguments.size() + 1) * sizeof(char*));
	if (args == NULL)
		return ENOMEM;
	MemoryDeleter argsDeleter(args);

	for (size_t i = 0; i < service.arguments.size(); i++)
		args[i] = service.arguments[i].c_str();
	args[service.arguments.size()] = NULL;

	// spawn
	pid_t child;
	status = posix_spawn(&child, service.arguments[0].c_str(),
		&fileActions, &attr, (char* const*)args, NULL);

	if (outputPipe[1] != -1)
		close(outputPipe[1]);

	if (status != 0 || child < 0) {
		syslog(LOG_ERR, "Could not start service %s: %s",
			service.name.c_str(), strerror(status != 0 ? status : child));
		if (outputPipe[0] != -1)
			close(outputPipe[0]);
	} else {
		if (service.stand_alone) {
			service.process = child;
			service.started = system_time();
		}

		if (outputPipe[0] != -1) {
			service_output* output = new(std::nothrow) service_output;
			thread_id thread = -1;
			if (output != NULL) {
				output->fd = outputPipe[0];
				output->name = service.name;
				output->pid = child;
				thread = spawn_thread(service_output_reader,
					"service output", B_LOW_PRIORITY, output);
			}
			if (thread >= 0)
				resume_thread(thread);
			else {
				close(outputPipe[0]);
				delete output;
			}
		}

		service_child* waiter = new(std::nothrow) service_child;
		thread_id thread = -1;
		if (waiter != NULL) {
			waiter->name = service.name;
			waiter->serial = service.serial;
			waiter->pid = child;
			waiter->report = service.stand_alone;
			thread = spawn_thread(service_child_waiter, "service waiter",
				B_LOW_PRIORITY, waiter);
		}
		if (thread >= 0)
			resume_thread(thread);
		else
			delete waiter;
	}

	// the server does not need the socket anymore
	if (socket != -1)
		close(socket);

	return B_OK;
}


struct service*
Services::_FindService(const char* name, uint32 serial)
{
	if (name == NULL)
		return NULL;

	ServiceNameMap::iterator iterator = fNameMap.find(name);
	if (iterator == fNameMap.end() || iterator->second->serial != serial)
		return NULL;

	return iterator->second;
}


/*!	A stand-alone service process exited. Unless the service was stopped or
	replaced meanwhile, or it exited normally (like a daemon that forks into
	the background does), start it again after a delay.
*/
void
Services::_ServiceExited(const BMessage& message)
{
	BAutolock locker(fLock);

	pid_t pid = message.GetInt32("pid", -1);
	int status = message.GetInt32("status", 0);
	struct service* service = _FindService(message.GetString("name"),
		message.GetUInt32("serial", 0));
	if (service == NULL || service->process != pid)
		return;

	service->process = -1;

	if (WIFEXITED(status) && WEXITSTATUS(status) == 0) {
		syslog(LOG_INFO, "Service %s (%" B_PRId32 ") exited",
			service->name.c_str(), pid);
		return;
	}

	bigtime_t ran = system_time() - service->started;
	if (ran >= kMaxRestartDelay || service->restart_delay == 0)
		service->restart_delay = kMinRestartDelay;
	else {
		service->restart_delay = min_c(service->restart_delay * 2,
			kMaxRestartDelay);
	}

	if (WIFSIGNALED(status)) {
		syslog(LOG_WARNING, "Service %s (%" B_PRId32 ") was killed by signal "
			"%d, restarting it in %" B_PRIdBIGTIME " s", service->name.c_str(),
			pid, WTERMSIG(status), service->restart_delay / 1000000);
	} else {
		syslog(LOG_WARNING, "Service %s (%" B_PRId32 ") exited with status "
			"%d, restarting it in %" B_PRIdBIGTIME " s", service->name.c_str(),
			pid, WEXITSTATUS(status), service->restart_delay / 1000000);
	}

	BMessage restart(kMsgRestartService);
	restart.AddString("name", service->name.c_str());
	restart.AddUInt32("serial", service->serial);
	if (BMessageRunner::StartSending(BMessenger(this), &restart,
			service->restart_delay, 1) != B_OK) {
		syslog(LOG_ERR, "Could not schedule the restart of service %s",
			service->name.c_str());
	}
}


void
Services::_RestartService(const BMessage& message)
{
	BAutolock locker(fLock);

	struct service* service = _FindService(message.GetString("name"),
		message.GetUInt32("serial", 0));
	if (service == NULL || !service->stand_alone || service->process != -1)
		return;

	_LaunchService(*service, -1);
}


status_t
Services::_Listener()
{
	while (true) {
		fLock.Lock();
		fd_set set = fSet;
		fLock.Unlock();

		if (select(fMaxSocket, &set, NULL, NULL, NULL) < 0) {
			if (errno == EINTR)
				continue;
			// sleep a bit before trying again
			snooze(1000000LL);
		}

		if (FD_ISSET(fReadPipe, &set)) {
			char command;
			if (read(fReadPipe, &command, 1) == 1 && command == 'q')
				break;
		}

		BAutolock locker(fLock);

		for (int i = fMinSocket; i < fMaxSocket; i++) {
			if (!FD_ISSET(i, &set))
				continue;

			ServiceSocketMap::iterator iterator = fSocketMap.find(i);
			if (iterator == fSocketMap.end())
				continue;

			struct service_connection& connection = *iterator->second;
			int socket;

			if (connection.Type() == SOCK_STREAM) {
				// accept incoming connection
				int value = 1;
				ioctl(i, FIONBIO, &value, sizeof(value));
					// make sure we don't wait for the connection

				socket = accept(connection.socket, NULL, NULL);

				value = 0;
				ioctl(i, FIONBIO, &value, sizeof(value));

				if (socket < 0)
					continue;
			} else
				socket = connection.socket;

			// launch this service's handler

			_LaunchService(*connection.owner, socket);
		}
	}
	return B_OK;
}


/*static*/ status_t
Services::_Listener(void* _self)
{
	Services* self = (Services*)_self;
	return self->_Listener();
}
