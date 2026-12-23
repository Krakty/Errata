/*
 * Copyright 2015, Axel Dörfler, axeld@pinc-software.de.
 * Distributed under the terms of the MIT License.
 */


#include <launch.h>

#include <TokenSpace.h>
#include <util/KMessage.h>


// Several threads may look these up at the same time. The team is
// published before the port, and read after it: who sees the port sees
// the team that belongs to it (atomic_set() and atomic_get() don't let
// the compiler or the CPU change that order).
static int32 sLaunchDaemonPort = -1;
static int32 sLaunchDaemonTeam = -1;


port_id
BPrivate::get_launch_daemon_port()
{
	port_id port = atomic_get(&sLaunchDaemonPort);
	if (port < 0) {
		port = find_port(B_LAUNCH_DAEMON_PORT_NAME);

		port_info info;
		if (get_port_info(port, &info) != B_OK)
			return -1;

		atomic_set(&sLaunchDaemonTeam, info.team);
		atomic_set(&sLaunchDaemonPort, port);
	}

	// Make sure that the launch_daemon doesn't wait on itself: its main
	// thread reads the port. This has to be checked every time, as another
	// thread of the launch_daemon may have asked for the port before.
	if (atomic_get(&sLaunchDaemonTeam) == find_thread(NULL))
		return -1;

	return port;
}


status_t
BPrivate::send_request_to_launch_daemon(KMessage& request, KMessage& reply)
{
	status_t status = request.SendTo(get_launch_daemon_port(),
		B_PREFERRED_TOKEN, &reply);
	if (status != B_OK)
		return status;

	return (status_t)reply.What();
}


status_t
BPrivate::get_launch_data(const char* signature, KMessage& data)
{
	BPrivate::KMessage request(B_GET_LAUNCH_DATA);
	request.AddString("name", signature);

	return BPrivate::send_request_to_launch_daemon(request, data);
}
