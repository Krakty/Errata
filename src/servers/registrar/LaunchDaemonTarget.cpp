/*
 * Copyright 2026, Errata contributors.
 * SPDX-License-Identifier: MIT
 */


#include "LaunchDaemonTarget.h"

#include <string.h>
#include <sys/stat.h>

#include <FindDirectory.h>
#include <image.h>
#include <LaunchDaemonDefs.h>
#include <Path.h>


using namespace BPrivate;


/*!	Whether \a team runs the launch_daemon of this system: the program of
	the system launch_daemon and of the one of every session.
*/
static bool
is_launch_daemon_team(team_id team)
{
	BPath path;
	struct stat st;
	if (find_directory(B_SYSTEM_SERVERS_DIRECTORY, &path) != B_OK
		|| path.Append("launch_daemon") != B_OK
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


/*!	Whether \a port is one a launch_daemon reads from, or one it owns.

	What the registrar writes to a port arrives there as a message of the
	registrar, which runs as root and whose reports about teams and
	applications the launch_daemon acts on. The registrar therefore does not
	send there what somebody else has asked it to send: the message of a
	message runner, or a broadcast.

	The ports the launch_daemons read their requests from are known by
	their names, which nobody can change (who owns a port can be changed by
	any team, see set_port_owner()). The other ports of a launch_daemon are
	known by their owner only: the ones it waits for a reply at, and the
	ones it has made for a job that it has not handed over yet.
	\param _owner If not \c NULL, set to the team that owns the port now,
		or to -1.
	\return \c false also if there is no such port.
*/
bool
is_launch_daemon_port(port_id port, team_id* _owner)
{
	if (_owner != NULL)
		*_owner = -1;

	port_info info;
	if (port < 0 || get_port_info(port, &info) != B_OK)
		return false;

	if (_owner != NULL)
		*_owner = info.team;

	if (strcmp(info.name, B_LAUNCH_DAEMON_PORT_NAME) == 0
		|| strcmp(info.name, B_SESSION_LAUNCH_DAEMON_PORT_NAME) == 0) {
		return true;
	}

	return is_launch_daemon_team(info.team);
}
