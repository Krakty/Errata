/*
 * Copyright 2026, Haiku, Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 *
 * SPDX-License-Identifier: MIT
 *
 * A guest agent for QEMU: it answers the QEMU guest agent protocol (JSON
 * commands, one response each) on the virtio-serial port
 * org.qemu.guest_agent.0, so that libvirt can ask the guest to shut down, and
 * learn its OS, host name, time and network addresses.
 *
 * Implemented commands: guest-sync, guest-sync-delimited, guest-ping,
 * guest-info, guest-shutdown, guest-get-osinfo, guest-get-host-name,
 * guest-get-time, guest-get-timezone, guest-get-vcpus,
 * guest-network-get-interfaces, guest-fsfreeze-status,
 * guest-fsfreeze-freeze, guest-fsfreeze-freeze-list and guest-fsfreeze-thaw.
 * Freezing works on the writable BFS volumes: BFS writes them back, empties
 * their logs and lets no write start until the thaw, or for at most
 * kFreezeTimeout, so that a snapshot of the disks is consistent.
 */


#include <arpa/inet.h>
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <net/if_dl.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/sockio.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <syslog.h>
#include <time.h>
#include <unistd.h>

#include <OS.h>
#include <fs_info.h>

#include "bfs_control.h"

#include <map>
#include <memory>
#include <string>
#include <vector>


static const char* kDefaultPortPath
	= "/dev/ports/virtio/org.qemu.guest_agent.0";
static const char* kVersion = "1.0";


// #pragma mark - JSON


struct JsonValue {
	enum Type { kNull, kBool, kNumber, kString, kArray, kObject };

	Type								type;
	bool								boolean;
	double								number;
	std::string							string;
	std::vector<JsonValue>				array;
	std::vector<std::pair<std::string, JsonValue> > object;

	JsonValue()
		:
		type(kNull),
		boolean(false),
		number(0)
	{
	}

	const JsonValue* Get(const char* key) const
	{
		if (type != kObject)
			return NULL;
		for (size_t i = 0; i < object.size(); i++) {
			if (object[i].first == key)
				return &object[i].second;
		}
		return NULL;
	}

	const char* GetString(const char* key, const char* fallback) const
	{
		const JsonValue* value = Get(key);
		return value != NULL && value->type == kString
			? value->string.c_str() : fallback;
	}
};


class JsonParser {
public:
	JsonParser(const char* text, size_t length)
		:
		fText(text),
		fEnd(text + length)
	{
	}

	bool Parse(JsonValue& value)
	{
		if (!_ParseValue(value, 0))
			return false;
		_SkipSpace();
		return fText == fEnd;
	}

private:
	void _SkipSpace()
	{
		while (fText < fEnd && (*fText == ' ' || *fText == '\t'
				|| *fText == '\n' || *fText == '\r')) {
			fText++;
		}
	}

	bool _Expect(const char* literal)
	{
		size_t length = strlen(literal);
		if ((size_t)(fEnd - fText) < length
			|| strncmp(fText, literal, length) != 0) {
			return false;
		}
		fText += length;
		return true;
	}

	static void _AppendUTF8(std::string& string, uint32 c)
	{
		if (c < 0x80)
			string += (char)c;
		else if (c < 0x800) {
			string += (char)(0xc0 | (c >> 6));
			string += (char)(0x80 | (c & 0x3f));
		} else if (c < 0x10000) {
			string += (char)(0xe0 | (c >> 12));
			string += (char)(0x80 | ((c >> 6) & 0x3f));
			string += (char)(0x80 | (c & 0x3f));
		} else {
			string += (char)(0xf0 | (c >> 18));
			string += (char)(0x80 | ((c >> 12) & 0x3f));
			string += (char)(0x80 | ((c >> 6) & 0x3f));
			string += (char)(0x80 | (c & 0x3f));
		}
	}

	bool _ParseHex4(uint32& value)
	{
		if (fEnd - fText < 4)
			return false;
		value = 0;
		for (int i = 0; i < 4; i++) {
			char c = *fText++;
			value <<= 4;
			if (c >= '0' && c <= '9')
				value |= c - '0';
			else if (c >= 'a' && c <= 'f')
				value |= c - 'a' + 10;
			else if (c >= 'A' && c <= 'F')
				value |= c - 'A' + 10;
			else
				return false;
		}
		return true;
	}

	bool _ParseString(std::string& string)
	{
		if (fText >= fEnd || *fText != '"')
			return false;
		fText++;
		while (fText < fEnd) {
			char c = *fText++;
			if (c == '"')
				return true;
			if (c != '\\') {
				string += c;
				continue;
			}
			if (fText >= fEnd)
				return false;
			c = *fText++;
			switch (c) {
				case '"': string += '"'; break;
				case '\\': string += '\\'; break;
				case '/': string += '/'; break;
				case 'b': string += '\b'; break;
				case 'f': string += '\f'; break;
				case 'n': string += '\n'; break;
				case 'r': string += '\r'; break;
				case 't': string += '\t'; break;
				case 'u':
				{
					uint32 code;
					if (!_ParseHex4(code))
						return false;
					if (code >= 0xd800 && code < 0xdc00 && fEnd - fText >= 6
						&& fText[0] == '\\' && fText[1] == 'u') {
						fText += 2;
						uint32 low;
						if (!_ParseHex4(low))
							return false;
						code = 0x10000 + ((code - 0xd800) << 10)
							+ (low - 0xdc00);
					}
					_AppendUTF8(string, code);
					break;
				}
				default:
					return false;
			}
		}
		return false;
	}

	bool _ParseValue(JsonValue& value, int depth)
	{
		if (depth > 32)
			return false;
		_SkipSpace();
		if (fText >= fEnd)
			return false;

		switch (*fText) {
			case '{':
			{
				value.type = JsonValue::kObject;
				fText++;
				_SkipSpace();
				if (fText < fEnd && *fText == '}') {
					fText++;
					return true;
				}
				while (true) {
					_SkipSpace();
					std::string key;
					if (!_ParseString(key))
						return false;
					_SkipSpace();
					if (fText >= fEnd || *fText++ != ':')
						return false;
					JsonValue member;
					if (!_ParseValue(member, depth + 1))
						return false;
					value.object.push_back(std::make_pair(key, member));
					_SkipSpace();
					if (fText >= fEnd)
						return false;
					if (*fText == ',') {
						fText++;
						continue;
					}
					if (*fText++ == '}')
						return true;
					return false;
				}
			}
			case '[':
			{
				value.type = JsonValue::kArray;
				fText++;
				_SkipSpace();
				if (fText < fEnd && *fText == ']') {
					fText++;
					return true;
				}
				while (true) {
					JsonValue element;
					if (!_ParseValue(element, depth + 1))
						return false;
					value.array.push_back(element);
					_SkipSpace();
					if (fText >= fEnd)
						return false;
					if (*fText == ',') {
						fText++;
						continue;
					}
					if (*fText++ == ']')
						return true;
					return false;
				}
			}
			case '"':
				value.type = JsonValue::kString;
				return _ParseString(value.string);
			case 't':
				value.type = JsonValue::kBool;
				value.boolean = true;
				return _Expect("true");
			case 'f':
				value.type = JsonValue::kBool;
				return _Expect("false");
			case 'n':
				return _Expect("null");
			default:
			{
				char* end;
				std::string number(fText, std::min<size_t>(fEnd - fText, 64));
				value.number = strtod(number.c_str(), &end);
				if (end == number.c_str())
					return false;
				value.type = JsonValue::kNumber;
				// Keep the text: ids are 64 bit integers, which a double
				// cannot hold exactly.
				value.string.assign(fText, end - number.c_str());
				fText += end - number.c_str();
				return true;
			}
		}
	}

private:
	const char*	fText;
	const char*	fEnd;
};


static std::string
json_string(const std::string& string)
{
	std::string result = "\"";
	for (size_t i = 0; i < string.size(); i++) {
		unsigned char c = string[i];
		switch (c) {
			case '"': result += "\\\""; break;
			case '\\': result += "\\\\"; break;
			case '\n': result += "\\n"; break;
			case '\r': result += "\\r"; break;
			case '\t': result += "\\t"; break;
			default:
				if (c < 0x20) {
					char escape[8];
					snprintf(escape, sizeof(escape), "\\u%04x", c);
					result += escape;
				} else
					result += (char)c;
				break;
		}
	}
	return result + "\"";
}


static std::string
json_number(double value)
{
	char buffer[64];
	if (value == (double)(int64)value)
		snprintf(buffer, sizeof(buffer), "%" B_PRId64, (int64)value);
	else
		snprintf(buffer, sizeof(buffer), "%.17g", value);
	return buffer;
}


/*!	Writes a JSON value back, for the ids echoed by the protocol. */
static std::string
json_write(const JsonValue& value)
{
	switch (value.type) {
		case JsonValue::kNull:
			return "null";
		case JsonValue::kBool:
			return value.boolean ? "true" : "false";
		case JsonValue::kNumber:
			return value.string.empty()
				? json_number(value.number) : value.string;
		case JsonValue::kString:
			return json_string(value.string);
		case JsonValue::kArray:
		{
			std::string result = "[";
			for (size_t i = 0; i < value.array.size(); i++) {
				if (i > 0)
					result += ",";
				result += json_write(value.array[i]);
			}
			return result + "]";
		}
		case JsonValue::kObject:
		{
			std::string result = "{";
			for (size_t i = 0; i < value.object.size(); i++) {
				if (i > 0)
					result += ",";
				result += json_string(value.object[i].first) + ":"
					+ json_write(value.object[i].second);
			}
			return result + "}";
		}
	}
	return "null";
}


// #pragma mark - commands


struct CommandError {
	std::string	errorClass;
	std::string	description;
};

typedef std::string (*CommandHook)(const JsonValue* arguments,
	CommandError& error, bool& respond);

struct Command {
	const char*	name;
	CommandHook	hook;
	bool		successResponse;
};


static std::string
command_ping(const JsonValue*, CommandError&, bool&)
{
	return "{}";
}


static std::string command_info(const JsonValue*, CommandError&, bool&);


static std::string
command_sync(const JsonValue* arguments, CommandError& error, bool&)
{
	const JsonValue* id = arguments != NULL ? arguments->Get("id") : NULL;
	if (id == NULL || id->type != JsonValue::kNumber) {
		error.errorClass = "GenericError";
		error.description = "Parameter 'id' is missing";
		return "";
	}
	return json_write(*id);
}


static void
run_shutdown(bool reboot)
{
	pid_t child = fork();
	if (child < 0) {
		syslog(LOG_ERR, "guest_agent: fork failed: %s", strerror(errno));
		return;
	}
	if (child == 0) {
		// The roster asks the applications to quit, as the Deskbar's
		// shutdown does.
		if (reboot)
			execl("/bin/shutdown", "shutdown", "-r", (char*)NULL);
		else
			execl("/bin/shutdown", "shutdown", (char*)NULL);
		_exit(127);
	}
}


static std::string
command_shutdown(const JsonValue* arguments, CommandError& error,
	bool& respond)
{
	const char* mode = arguments != NULL
		? arguments->GetString("mode", "powerdown") : "powerdown";
	bool reboot;
	if (strcmp(mode, "powerdown") == 0 || strcmp(mode, "halt") == 0)
		reboot = false;
	else if (strcmp(mode, "reboot") == 0)
		reboot = true;
	else {
		error.errorClass = "GenericError";
		error.description = std::string("Invalid parameter 'mode': ") + mode;
		return "";
	}

	syslog(LOG_NOTICE, "guest_agent: %s requested by the host",
		reboot ? "reboot" : "shutdown");
	run_shutdown(reboot);

	// qemu-ga does not answer a successful shutdown.
	respond = false;
	return "";
}


static std::string
command_get_osinfo(const JsonValue*, CommandError&, bool&)
{
	struct utsname name;
	uname(&name);

	std::string result = "{";
	result += "\"id\":\"renkuos\",";
	result += "\"name\":\"RenkuOS\",";
	result += "\"pretty-name\":" + json_string(std::string("RenkuOS ")
		+ name.release) + ",";
	result += "\"version\":" + json_string(name.release) + ",";
	result += "\"version-id\":" + json_string(name.release) + ",";
	result += "\"kernel-release\":" + json_string(name.release) + ",";
	result += "\"kernel-version\":" + json_string(name.version) + ",";
	result += "\"machine\":" + json_string(name.machine);
	return result + "}";
}


static std::string
command_get_host_name(const JsonValue*, CommandError& error, bool&)
{
	char hostName[256];
	if (gethostname(hostName, sizeof(hostName)) != 0) {
		error.errorClass = "GenericError";
		error.description = strerror(errno);
		return "";
	}
	hostName[sizeof(hostName) - 1] = '\0';
	return std::string("{\"host-name\":") + json_string(hostName) + "}";
}


static std::string
command_get_time(const JsonValue*, CommandError&, bool&)
{
	struct timespec now;
	clock_gettime(CLOCK_REALTIME, &now);
	char buffer[64];
	snprintf(buffer, sizeof(buffer), "%" B_PRId64,
		(int64)((int64)now.tv_sec * 1000000000LL + now.tv_nsec));
	return buffer;
}


static std::string
command_get_timezone(const JsonValue*, CommandError&, bool&)
{
	tzset();
	time_t now = time(NULL);
	struct tm local;
	localtime_r(&now, &local);

	std::string result = "{\"offset\":" + json_number(local.tm_gmtoff);
	if (local.tm_zone != NULL)
		result += std::string(",\"zone\":") + json_string(local.tm_zone);
	return result + "}";
}


static std::string
command_get_vcpus(const JsonValue*, CommandError&, bool&)
{
	system_info info;
	get_system_info(&info);

	std::string result = "[";
	for (uint32 i = 0; i < info.cpu_count; i++) {
		if (i > 0)
			result += ",";
		result += "{\"logical-id\":" + json_number(i)
			+ ",\"online\":true,\"can-offline\":false}";
	}
	return result + "]";
}


static int
prefix_length(const sockaddr* mask)
{
	const uint8* bytes;
	size_t length;
	if (mask == NULL)
		return 0;
	if (mask->sa_family == AF_INET) {
		bytes = (const uint8*)&((const sockaddr_in*)mask)->sin_addr;
		length = 4;
	} else if (mask->sa_family == AF_INET6) {
		bytes = (const uint8*)&((const sockaddr_in6*)mask)->sin6_addr;
		length = 16;
	} else
		return 0;

	int prefix = 0;
	for (size_t i = 0; i < length; i++) {
		for (int bit = 7; bit >= 0; bit--) {
			if ((bytes[i] & (1 << bit)) == 0)
				return prefix;
			prefix++;
		}
	}
	return prefix;
}


/*!	Turns a RenkuOS interface name, the path of its device such as
	/dev/net/virtio/0, into a conventional short one: the driver and the
	unit, "virtio0" ("ipro1000_0" when the driver ends in a digit). Other
	names, such as "loop", stay.
*/
static std::string
interface_short_name(const std::string& name)
{
	static const char kPrefix[] = "/dev/net/";
	if (strncmp(name.c_str(), kPrefix, sizeof(kPrefix) - 1) != 0)
		return name;

	std::string rest = name.substr(sizeof(kPrefix) - 1);
	size_t slash = rest.rfind('/');
	if (slash == std::string::npos || slash == 0 || slash + 1 >= rest.size())
		return name;

	std::string driver = rest.substr(0, slash);
	std::string unit = rest.substr(slash + 1);
	for (size_t i = 0; i < driver.size(); i++) {
		if (driver[i] == '/')
			driver[i] = '_';
	}
	if (isdigit((unsigned char)driver[driver.size() - 1]))
		driver += '_';
	return driver + unit;
}


struct InterfaceInfo {
	std::string					name;
	std::string					hardwareAddress;
	std::vector<std::string>	addresses;
};


static InterfaceInfo&
find_interface(std::vector<InterfaceInfo>& interfaces, const char* name)
{
	for (size_t i = 0; i < interfaces.size(); i++) {
		if (interfaces[i].name == name)
			return interfaces[i];
	}
	interfaces.push_back(InterfaceInfo());
	interfaces.back().name = name;
	return interfaces.back();
}


static std::string
command_network_get_interfaces(const JsonValue*, CommandError& error, bool&)
{
	struct ifaddrs* list;
	if (getifaddrs(&list) != 0) {
		error.errorClass = "GenericError";
		error.description = strerror(errno);
		return "";
	}

	std::vector<InterfaceInfo> interfaces;
	for (struct ifaddrs* entry = list; entry != NULL;
			entry = entry->ifa_next) {
		if (entry->ifa_name == NULL || entry->ifa_addr == NULL)
			continue;
		InterfaceInfo& info = find_interface(interfaces, entry->ifa_name);
		int family = entry->ifa_addr->sa_family;

		if (family == AF_LINK) {
			const sockaddr_dl* link = (const sockaddr_dl*)entry->ifa_addr;
			if (link->sdl_alen == 6) {
				const uint8* mac = (const uint8*)LLADDR(link);
				char buffer[32];
				snprintf(buffer, sizeof(buffer),
					"%02x:%02x:%02x:%02x:%02x:%02x", mac[0], mac[1], mac[2],
					mac[3], mac[4], mac[5]);
				info.hardwareAddress = buffer;
			}
			continue;
		}

		char address[INET6_ADDRSTRLEN];
		const void* raw;
		const char* type;
		if (family == AF_INET) {
			raw = &((const sockaddr_in*)entry->ifa_addr)->sin_addr;
			type = "ipv4";
		} else if (family == AF_INET6) {
			raw = &((const sockaddr_in6*)entry->ifa_addr)->sin6_addr;
			type = "ipv6";
		} else
			continue;
		if (inet_ntop(family, raw, address, sizeof(address)) == NULL)
			continue;

		info.addresses.push_back(std::string("{\"ip-address-type\":\"")
			+ type + "\",\"ip-address\":" + json_string(address)
			+ ",\"prefix\":" + json_number(prefix_length(entry->ifa_netmask))
			+ "}");
	}
	freeifaddrs(list);

	int socket = ::socket(AF_INET, SOCK_DGRAM, 0);

	std::string result = "[";
	for (size_t i = 0; i < interfaces.size(); i++) {
		const InterfaceInfo& info = interfaces[i];
		if (i > 0)
			result += ",";
		// The short name other systems' tools show, with RenkuOS's own
		// name, the device path, beside it.
		std::string shortName = interface_short_name(info.name);
		result += "{\"name\":" + json_string(shortName);
		if (shortName != info.name)
			result += ",\"x-device-path\":" + json_string(info.name);
		if (!info.hardwareAddress.empty()) {
			result += ",\"hardware-address\":"
				+ json_string(info.hardwareAddress);
		}
		result += ",\"ip-addresses\":[";
		for (size_t j = 0; j < info.addresses.size(); j++) {
			if (j > 0)
				result += ",";
			result += info.addresses[j];
		}
		result += "]";

		struct ifreq request;
		memset(&request, 0, sizeof(request));
		strlcpy(request.ifr_name, info.name.c_str(), sizeof(request.ifr_name));
		if (socket >= 0 && ioctl(socket, SIOCGIFSTATS, &request,
				sizeof(request)) == 0) {
			const ifreq_stats& stats = request.ifr_stats;
			result += ",\"statistics\":{";
			result += "\"rx-bytes\":" + json_number(stats.receive.bytes);
			result += ",\"rx-packets\":" + json_number(stats.receive.packets);
			result += ",\"rx-errs\":" + json_number(stats.receive.errors);
			result += ",\"rx-dropped\":" + json_number(stats.receive.dropped);
			result += ",\"tx-bytes\":" + json_number(stats.send.bytes);
			result += ",\"tx-packets\":" + json_number(stats.send.packets);
			result += ",\"tx-errs\":" + json_number(stats.send.errors);
			result += ",\"tx-dropped\":" + json_number(stats.send.dropped);
			result += "}";
		}
		result += "}";
	}
	if (socket >= 0)
		close(socket);
	return result + "]";
}


// The longest a freeze lasts without a thaw: then BFS thaws by itself.
static const uint32 kFreezeTimeout = 300;


struct FreezableVolume {
	dev_t						device;
	std::string					mountPoint;
	std::vector<std::string>	aliases;
		// every path in "/" the volume is mounted at, such as "/boot" and
		// one with the volume's name
};


//!	The mounted, writable BFS volumes, which can be frozen.
static std::vector<FreezableVolume>
freezable_volumes()
{
	std::vector<FreezableVolume> volumes;
	int32 cookie = 0;
	dev_t device;
	while ((device = next_dev(&cookie)) >= 0) {
		fs_info info;
		if (fs_stat_dev(device, &info) != 0
			|| strcmp(info.fsh_name, "bfs") != 0
			|| (info.flags & B_FS_IS_READONLY) != 0) {
			continue;
		}

		// the mount points are the paths of the volume's root directory
		FreezableVolume volume;
		volume.device = device;
		DIR* root = opendir("/");
		if (root != NULL) {
			while (struct dirent* entry = readdir(root)) {
				if (!strcmp(entry->d_name, ".") || !strcmp(entry->d_name, ".."))
					continue;
				std::string path = std::string("/") + entry->d_name;
				struct stat st;
				if (lstat(path.c_str(), &st) == 0 && S_ISDIR(st.st_mode)
					&& st.st_dev == device && st.st_ino == info.root) {
					volume.aliases.push_back(path);
				}
			}
			closedir(root);
		}
		if (volume.aliases.empty())
			continue;
		volume.mountPoint = volume.aliases[0];
		for (size_t i = 0; i < volume.aliases.size(); i++) {
			if (volume.aliases[i] == "/boot")
				volume.mountPoint = volume.aliases[i];
		}
		volumes.push_back(volume);
	}
	return volumes;
}


//!	Runs a BFS freeze ioctl on the volume at \a mountPoint.
static status_t
volume_control(const std::string& mountPoint, uint32 op, void* data = NULL)
{
	int fd = open(mountPoint.c_str(), O_RDONLY);
	if (fd < 0)
		return errno;
	int result = ioctl(fd, op, data, data != NULL ? sizeof(bfs_freeze) : 0);
	status_t status = result < 0 ? errno : result;
	close(fd);
	return status;
}


static bool
volume_frozen(const std::string& mountPoint)
{
	return volume_control(mountPoint, BFS_IOCTL_FREEZE_STATUS) == 1;
}


static std::string
command_fsfreeze_status(const JsonValue*, CommandError&, bool&)
{
	std::vector<FreezableVolume> volumes = freezable_volumes();
	for (size_t i = 0; i < volumes.size(); i++) {
		if (volume_frozen(volumes[i].mountPoint))
			return "\"frozen\"";
	}
	return "\"thawed\"";
}


static int
thaw_volumes()
{
	int thawed = 0;
	std::vector<FreezableVolume> volumes = freezable_volumes();
	for (size_t i = 0; i < volumes.size(); i++) {
		const FreezableVolume& volume = volumes[i];
		if (volume_frozen(volume.mountPoint)
			&& volume_control(volume.mountPoint, BFS_IOCTL_THAW) == B_OK) {
			thawed++;
		}
	}
	return thawed;
}


/*!	Freezes the volumes at the given mount points, or all freezable ones,
	and returns how many. When one fails, the frozen ones thaw again.
	Nothing may write to a frozen volume from here on, not even syslog(),
	whose daemon would wait for the thaw, until the thaw command.
*/
static std::string
freeze_volumes(const JsonValue* mountPoints, CommandError& error)
{
	std::vector<FreezableVolume> volumes = freezable_volumes();
	if (mountPoints != NULL) {
		std::vector<FreezableVolume> chosen;
		for (size_t m = 0; m < mountPoints->array.size(); m++) {
			const JsonValue& mountPoint = mountPoints->array[m];
			bool found = false;
			for (size_t v = 0; v < volumes.size(); v++) {
				const FreezableVolume& volume = volumes[v];
				for (size_t a = 0; a < volume.aliases.size(); a++) {
					if (mountPoint.type == JsonValue::kString
						&& volume.aliases[a] == mountPoint.string) {
						found = true;
						break;
					}
				}
				if (found) {
					bool listed = false;
					for (size_t c = 0; c < chosen.size(); c++)
						listed |= chosen[c].device == volume.device;
					if (!listed)
						chosen.push_back(volume);
					break;
				}
			}
			if (!found) {
				error.errorClass = "GenericError";
				error.description = "No freezable file system is mounted at "
					+ (mountPoint.type == JsonValue::kString
						? mountPoint.string : std::string("?"));
				return "";
			}
		}
		volumes = chosen;
	}

	for (size_t i = 0; i < volumes.size(); i++) {
		if (volume_frozen(volumes[i].mountPoint)) {
			error.errorClass = "GenericError";
			error.description = "The file systems are frozen already";
			return "";
		}
	}

	syslog(LOG_INFO, "guest_agent: freezing %d file systems",
		(int)volumes.size());
	sync();

	int frozen = 0;
	for (size_t i = 0; i < volumes.size(); i++) {
		const FreezableVolume& volume = volumes[i];
		bfs_freeze freeze = { kFreezeTimeout };
		status_t status = volume_control(volume.mountPoint, BFS_IOCTL_FREEZE,
			&freeze);
		if (status != B_OK) {
			thaw_volumes();
			error.errorClass = "GenericError";
			error.description = "Freezing " + volume.mountPoint + " failed: "
				+ strerror(status);
			return "";
		}
		frozen++;
	}
	return json_number(frozen);
}


static std::string
command_fsfreeze_freeze(const JsonValue*, CommandError& error, bool&)
{
	return freeze_volumes(NULL, error);
}


static std::string
command_fsfreeze_freeze_list(const JsonValue* arguments, CommandError& error,
	bool&)
{
	const JsonValue* mountPoints = arguments != NULL
		? arguments->Get("mountpoints") : NULL;
	if (mountPoints != NULL && mountPoints->type != JsonValue::kArray) {
		error.errorClass = "GenericError";
		error.description = "Invalid parameter type for 'mountpoints', "
			"expected: array";
		return "";
	}
	return freeze_volumes(mountPoints, error);
}


static std::string
command_fsfreeze_thaw(const JsonValue*, CommandError&, bool&)
{
	// Callers thaw after a failed freeze too: then nothing was thawed.
	int thawed = thaw_volumes();
	if (thawed > 0)
		syslog(LOG_INFO, "guest_agent: thawed %d file systems", thawed);
	return json_number(thawed);
}


static const Command kCommands[] = {
	{ "guest-sync-delimited", command_sync, true },
	{ "guest-sync", command_sync, true },
	{ "guest-ping", command_ping, true },
	{ "guest-info", command_info, true },
	{ "guest-shutdown", command_shutdown, false },
	{ "guest-get-osinfo", command_get_osinfo, true },
	{ "guest-get-host-name", command_get_host_name, true },
	{ "guest-get-time", command_get_time, true },
	{ "guest-get-timezone", command_get_timezone, true },
	{ "guest-get-vcpus", command_get_vcpus, true },
	{ "guest-network-get-interfaces", command_network_get_interfaces, true },
	{ "guest-fsfreeze-status", command_fsfreeze_status, true },
	{ "guest-fsfreeze-freeze", command_fsfreeze_freeze, true },
	{ "guest-fsfreeze-freeze-list", command_fsfreeze_freeze_list, true },
	{ "guest-fsfreeze-thaw", command_fsfreeze_thaw, true },
};


static std::string
command_info(const JsonValue*, CommandError&, bool&)
{
	std::string result = std::string("{\"version\":") + json_string(kVersion)
		+ ",\"supported_commands\":[";
	for (size_t i = 0; i < sizeof(kCommands) / sizeof(kCommands[0]); i++) {
		if (i > 0)
			result += ",";
		result += std::string("{\"name\":") + json_string(kCommands[i].name)
			+ ",\"enabled\":true,\"success-response\":"
			+ (kCommands[i].successResponse ? "true" : "false") + "}";
	}
	return result + "]}";
}


// #pragma mark - protocol


/*!	Handles one request, returns the response to send (empty for none). */
static std::string
handle_request(const char* text, size_t length, bool& delimit)
{
	delimit = false;

	JsonValue request;
	JsonParser parser(text, length);
	if (!parser.Parse(request) || request.type != JsonValue::kObject) {
		return "{\"error\":{\"class\":\"GenericError\",\"desc\":"
			"\"Invalid JSON syntax\"}}";
	}

	const JsonValue* id = request.Get("id");
	const char* name = request.GetString("execute", NULL);
	std::string idSuffix;
	if (id != NULL)
		idSuffix = ",\"id\":" + json_write(*id);

	if (name == NULL) {
		return "{\"error\":{\"class\":\"GenericError\",\"desc\":"
			"\"Expected 'execute' in the request\"}" + idSuffix + "}";
	}

	for (size_t i = 0; i < sizeof(kCommands) / sizeof(kCommands[0]); i++) {
		const Command& command = kCommands[i];
		if (strcmp(command.name, name) != 0)
			continue;

		CommandError error;
		bool respond = true;
		std::string result = command.hook(request.Get("arguments"), error,
			respond);
		if (!error.errorClass.empty()) {
			return "{\"error\":{\"class\":" + json_string(error.errorClass)
				+ ",\"desc\":" + json_string(error.description) + "}"
				+ idSuffix + "}";
		}
		if (!respond)
			return "";
		delimit = strcmp(name, "guest-sync-delimited") == 0;
		return "{\"return\":" + result + idSuffix + "}";
	}

	return "{\"error\":{\"class\":\"CommandNotFound\",\"desc\":"
		+ json_string(std::string("The command ") + name
			+ " has not been found") + "}" + idSuffix + "}";
}


static bool
write_all(int fd, const void* data, size_t length)
{
	const uint8* bytes = (const uint8*)data;
	while (length > 0) {
		ssize_t written = write(fd, bytes, length);
		if (written < 0) {
			if (errno == EINTR)
				continue;
			return false;
		}
		bytes += written;
		length -= written;
	}
	return true;
}


/*!	Splits the input into JSON objects: they are not separated by anything
	but optional white space. A 0xff byte resets the parser, as the
	delimited guest-sync of the protocol asks for.
*/
class RequestSplitter {
public:
	RequestSplitter()
		:
		fDepth(0),
		fInString(false),
		fEscaped(false)
	{
	}

	void Add(const uint8* data, size_t length)
	{
		for (size_t i = 0; i < length; i++)
			_Add(data[i]);
	}

	bool Next(std::string& request)
	{
		if (fComplete.empty())
			return false;
		request = fComplete.front();
		fComplete.erase(fComplete.begin());
		return true;
	}

private:
	void _Add(uint8 c)
	{
		if (c == 0xff) {
			_Reset();
			return;
		}
		if (fDepth == 0 && fCurrent.empty()
			&& (c == ' ' || c == '\t' || c == '\n' || c == '\r')) {
			return;
		}
		if (fCurrent.size() > 1024 * 1024) {
			// nothing sane is that large
			_Reset();
			return;
		}

		fCurrent += (char)c;
		if (fInString) {
			if (fEscaped)
				fEscaped = false;
			else if (c == '\\')
				fEscaped = true;
			else if (c == '"')
				fInString = false;
			return;
		}

		if (c == '"')
			fInString = true;
		else if (c == '{' || c == '[')
			fDepth++;
		else if (c == '}' || c == ']') {
			if (--fDepth <= 0) {
				fComplete.push_back(fCurrent);
				_Reset();
			}
		} else if (fDepth == 0) {
			// not an object: let the parser report it
			fComplete.push_back(fCurrent);
			_Reset();
		}
	}

	void _Reset()
	{
		fCurrent.clear();
		fDepth = 0;
		fInString = false;
		fEscaped = false;
	}

private:
	std::string					fCurrent;
	int							fDepth;
	bool						fInString;
	bool						fEscaped;
	std::vector<std::string>	fComplete;
};


static void
serve(int fd)
{
	RequestSplitter splitter;
	uint8 buffer[4096];

	while (true) {
		ssize_t bytesRead = read(fd, buffer, sizeof(buffer));
		if (bytesRead < 0) {
			if (errno == EINTR)
				continue;
			syslog(LOG_ERR, "guest_agent: reading failed: %s",
				strerror(errno));
			return;
		}
		if (bytesRead == 0) {
			// the port went away
			return;
		}

		splitter.Add(buffer, bytesRead);
		std::string request;
		while (splitter.Next(request)) {
			bool delimit;
			std::string response = handle_request(request.c_str(),
				request.size(), delimit);
			if (response.empty())
				continue;
			response += "\n";
			if (delimit) {
				uint8 delimiter = 0xff;
				if (!write_all(fd, &delimiter, 1))
					return;
			}
			if (!write_all(fd, response.c_str(), response.size()))
				return;
		}
	}
}


static int
run_tests()
{
	// Self test of the protocol handling, without a port.
	struct Test {
		const char* request;
		const char* expected;
	} tests[] = {
		{ "{\"execute\":\"guest-ping\"}", "{\"return\":{}}" },
		{ "{\"execute\":\"guest-sync\",\"arguments\":{\"id\":1234567}}",
			"{\"return\":1234567}" },
		{ "{\"execute\":\"guest-sync\",\"arguments\":"
			"{\"id\":18446744073709551557}}",
			"{\"return\":18446744073709551557}" },
		{ "{\"execute\":\"guest-ping\",\"id\":\"x\\\"y\"}",
			"{\"return\":{},\"id\":\"x\\\"y\"}" },
		{ "{\"execute\":\"guest-nonsense\"}", "{\"error\":{\"class\":"
			"\"CommandNotFound\",\"desc\":\"The command guest-nonsense has not "
			"been found\"}}" },
		{ "{\"execute\":\"guest-fsfreeze-status\"}", "{\"return\":\"thawed\"}" },
		{ "{\"execute\":\"guest-fsfreeze-thaw\"}", "{\"return\":0}" },
		{ "{\"execute\":", "{\"error\":{\"class\":\"GenericError\","
			"\"desc\":\"Invalid JSON syntax\"}}" },
	};

	int failures = 0;
	for (size_t i = 0; i < sizeof(tests) / sizeof(tests[0]); i++) {
		const struct Test& test = tests[i];
		bool delimit;
		std::string response = handle_request(test.request,
			strlen(test.request), delimit);
		bool ok = response == test.expected;
		printf("%s: %s -> %s\n", ok ? "PASS" : "FAIL", test.request,
			response.c_str());
		if (!ok)
			failures++;
	}

	// conventional interface names
	bool namesOk = true;
	{
		const char* names[][2] = {
			{ "/dev/net/virtio/0", "virtio0" },
			{ "/dev/net/ipro1000/1", "ipro1000_1" },
			{ "/dev/net/usb_ecm/usb/0", "usb_ecm_usb0" },
			{ "loop", "loop" },
			{ "/dev/net/", "/dev/net/" },
		};
		for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
			const char* const* pair = names[i];
			if (interface_short_name(pair[0]) != pair[1]) {
				printf("FAIL: %s -> %s\n", pair[0],
					interface_short_name(pair[0]).c_str());
				namesOk = false;
			}
		}
	}
	printf("%s: interface short names\n", namesOk ? "PASS" : "FAIL");
	if (!namesOk)
		failures++;

	// splitting: two requests and garbage reset by 0xff
	RequestSplitter splitter;
	const char* input = "{\"a\":\"}\"} \n{\"execute\":\"x\"}{\"broken";
	splitter.Add((const uint8*)input, strlen(input));
	uint8 reset = 0xff;
	splitter.Add(&reset, 1);
	const char* last = "{\"b\":[1,{}]}";
	splitter.Add((const uint8*)last, strlen(last));
	std::vector<std::string> requests;
	std::string request;
	while (splitter.Next(request))
		requests.push_back(request);
	bool ok = requests.size() == 3 && requests[0] == "{\"a\":\"}\"}"
		&& requests[1] == "{\"execute\":\"x\"}" && requests[2] == last;
	printf("%s: request splitting\n", ok ? "PASS" : "FAIL");
	if (!ok)
		failures++;

	// the dynamic commands answer with valid JSON
	const char* commands[] = { "guest-info", "guest-get-osinfo",
		"guest-get-host-name", "guest-get-time", "guest-get-timezone",
		"guest-get-vcpus", "guest-network-get-interfaces" };
	for (size_t i = 0; i < sizeof(commands) / sizeof(commands[0]); i++) {
		const char* command = commands[i];
		std::string text = std::string("{\"execute\":\"") + command + "\"}";
		bool delimit;
		std::string response = handle_request(text.c_str(), text.size(),
			delimit);
		JsonValue value;
		JsonParser parser(response.c_str(), response.size());
		ok = parser.Parse(value) && value.Get("return") != NULL;
		printf("%s: %s -> %.200s\n", ok ? "PASS" : "FAIL", command,
			response.c_str());
		if (!ok)
			failures++;
	}

	printf("%s\n", failures == 0 ? "all checks passed" : "checks FAILED");
	return failures == 0 ? 0 : 1;
}


int
main(int argc, char** argv)
{
	const char* path = kDefaultPortPath;
	for (int i = 1; i < argc; i++) {
		if (strcmp(argv[i], "--test") == 0)
			return run_tests();
		if (strcmp(argv[i], "--port") == 0 && i + 1 < argc)
			path = argv[++i];
		else {
			fprintf(stderr, "usage: %s [--port <device>] [--test]\n",
				argv[0]);
			return 1;
		}
	}

	signal(SIGPIPE, SIG_IGN);
	signal(SIGCHLD, SIG_IGN);
		// the shutdown child is not waited for

	bool reported = false;
	while (true) {
		int fd = open(path, O_RDWR);
		if (fd < 0) {
			// No port (yet): the host may add one at any time.
			if (!reported && errno != ENOENT) {
				syslog(LOG_ERR, "guest_agent: opening %s failed: %s", path,
					strerror(errno));
				reported = true;
			}
			sleep(2);
			continue;
		}
		reported = false;

		syslog(LOG_INFO, "guest_agent: serving %s", path);
		serve(fd);
		close(fd);
		syslog(LOG_INFO, "guest_agent: %s closed", path);
		sleep(1);
	}
	return 0;
}
