// SPDX-License-Identifier: MIT
// teamstat: prints one line of resource use of a team (app_server unless
// a signature fragment is given) and of the system, for watching leaks
// and CPU use over time.
//   teamstat [name-fragment]
#include <OS.h>
#include <stdio.h>
#include <string.h>


int
main(int argc, char** argv)
{
	const char* name = argc > 1 ? argv[1] : "app_server";
	team_info team;
	int32 cookie = 0;
	bool found = false;
	while (get_next_team_info(&cookie, &team) == B_OK) {
		if (strstr(team.args, name) != NULL && team.team != getpid()) {
			found = true;
			break;
		}
	}
	if (!found) {
		printf("teamstat %s: not running\n", name);
		return 1;
	}

	team_usage_info usage;
	get_team_usage_info(team.team, B_TEAM_USAGE_SELF, &usage);
	area_info area;
	ssize_t areaCookie = 0;
	uint64 ram = 0, size = 0;
	int32 areas = 0;
	while (get_next_area_info(team.team, &areaCookie, &area) == B_OK) {
		ram += area.ram_size;
		size += area.size;
		areas++;
	}
	system_info system;
	get_system_info(&system);
	printf("teamstat %s team %d t %lld cpu_us %lld threads %d areas %d "
		"ram_kb %llu size_kb %llu sys_used_pages %llu sys_sems %u sys_ports %u "
		"sys_threads %u sys_teams %u\n", name, (int)team.team,
		(long long)system_time(), (long long)(usage.user_time
			+ usage.kernel_time), (int)team.thread_count, (int)areas,
		(unsigned long long)(ram / 1024), (unsigned long long)(size / 1024),
		(unsigned long long)system.used_pages, (unsigned)system.used_sems,
		(unsigned)system.used_ports, (unsigned)system.used_threads,
		(unsigned)system.used_teams);
	return 0;
}
