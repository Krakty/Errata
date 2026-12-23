/*
 * Copyright 2026, Haiku, Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 *
 * SPDX-License-Identifier: MIT
 *
 * A SPICE agent: it speaks the vdagent protocol (spice-protocol's
 * vd_agent.h) with the SPICE client on the virtio-serial port
 * com.redhat.spice.0, for
 *	- sharing the clipboard (text) in both directions,
 *	- setting the screen to the size of the viewer window, and
 *	- the client mouse mode, where the client's pointer reaches the guest
 *	  through the agent (passed on to the input_server's vdagent device).
 *
 * The viewer's size requests come to the agent (MONITORS_CONFIG) when the
 * display device cannot take them; with virtio-gpu QEMU passes them on to the
 * device as display change events instead, which the agent watches as well.
 */


#include "VDAgent.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <syslog.h>
#include <unistd.h>

#include <Autolock.h>
#include <ByteOrder.h>
#include <Clipboard.h>
#include <Directory.h>
#include <Entry.h>
#include <File.h>
#include <FindDirectory.h>
#include <Path.h>
#include <Screen.h>
#include <View.h>

#include <vdagent_pointer.h>
#include <virtio_info.h>


static const char* kPortPath = "/dev/ports/virtio/com.redhat.spice.0";
static const char* kGraphicsPath = "/dev/graphics/virtio";
static const char* kSettingsName = "vdagent_settings";

static const uint32 kMaxMessageSize = 64 * 1024 * 1024;
static const uint32 kDefaultMaxClipboard = 16 * 1024 * 1024;

enum {
	kMsgAgentMessage	= 'vdam',
	kMsgPortOpened		= 'vdpo',
	kMsgPortClosed		= 'vdpc',
	kMsgHostDisplay		= 'vdhd',
};


// #pragma mark - protocol helpers


VDAgentStreamParser::VDAgentStreamParser()
	:
	fHeaderFill(0),
	fChunkLeft(0),
	fChunkPort(0)
{
}


void
VDAgentStreamParser::Reset()
{
	fHeaderFill = 0;
	fChunkLeft = 0;
	fMessages[0].clear();
	fMessages[1].clear();
	fComplete.clear();
}


void
VDAgentStreamParser::Add(const uint8* data, size_t length)
{
	while (length > 0) {
		if (fChunkLeft == 0) {
			// chunk header
			size_t take = std::min(length, sizeof(fHeader) - fHeaderFill);
			memcpy(fHeader + fHeaderFill, data, take);
			fHeaderFill += take;
			data += take;
			length -= take;
			if (fHeaderFill < sizeof(fHeader))
				return;
			fHeaderFill = 0;

			uint32 port;
			uint32 size;
			memcpy(&port, fHeader, 4);
			memcpy(&size, fHeader + 4, 4);
			fChunkPort = B_LENDIAN_TO_HOST_INT32(port);
			fChunkLeft = B_LENDIAN_TO_HOST_INT32(size);
			if (fChunkPort != VDP_CLIENT_PORT && fChunkPort != VDP_SERVER_PORT)
				fChunkPort = VDP_CLIENT_PORT;
			continue;
		}

		size_t take = std::min<size_t>(length, fChunkLeft);
		std::vector<uint8>& message = fMessages[fChunkPort - 1];
		message.insert(message.end(), data, data + take);
		data += take;
		length -= take;
		fChunkLeft -= take;

		_Extract(message);
	}
}


void
VDAgentStreamParser::_Extract(std::vector<uint8>& buffer)
{
	while (buffer.size() >= sizeof(VDAgentMessageHeader)) {
		VDAgentMessageHeader header;
		memcpy(&header, vector_data(buffer), sizeof(header));
		uint32 size = B_LENDIAN_TO_HOST_INT32(header.size);
		if (size > kMaxMessageSize) {
			// not something we can follow anymore
			buffer.clear();
			return;
		}
		if (buffer.size() < sizeof(header) + size)
			return;

		VDAgentParsedMessage message;
		message.protocol = B_LENDIAN_TO_HOST_INT32(header.protocol);
		message.type = B_LENDIAN_TO_HOST_INT32(header.type);
		message.opaque = B_LENDIAN_TO_HOST_INT64(header.opaque);
		message.data.assign(buffer.begin() + sizeof(header),
			buffer.begin() + sizeof(header) + size);
		fComplete.push_back(message);
		buffer.erase(buffer.begin(), buffer.begin() + sizeof(header) + size);
	}
}


bool
VDAgentStreamParser::Next(VDAgentParsedMessage& message)
{
	if (fComplete.empty())
		return false;
	message = fComplete.front();
	fComplete.pop_front();
	return true;
}


std::vector<uint8>
vdagent_encode_message(uint32 type, const void* data, size_t size)
{
	VDAgentMessageHeader header;
	header.protocol = B_HOST_TO_LENDIAN_INT32(VD_AGENT_PROTOCOL);
	header.type = B_HOST_TO_LENDIAN_INT32(type);
	header.opaque = 0;
	header.size = B_HOST_TO_LENDIAN_INT32((uint32)size);

	std::vector<uint8> message((const uint8*)&header,
		(const uint8*)&header + sizeof(header));
	message.insert(message.end(), (const uint8*)data, (const uint8*)data + size);

	// in chunks the size SPICE agents use
	std::vector<uint8> stream;
	for (size_t offset = 0; offset < message.size();
			offset += VD_AGENT_MAX_DATA_SIZE) {
		size_t chunk = std::min<size_t>(VD_AGENT_MAX_DATA_SIZE,
			message.size() - offset);
		uint32 chunkHeader[2] = {
			B_HOST_TO_LENDIAN_INT32(VDP_CLIENT_PORT),
			B_HOST_TO_LENDIAN_INT32((uint32)chunk)
		};
		stream.insert(stream.end(), (const uint8*)chunkHeader,
			(const uint8*)chunkHeader + sizeof(chunkHeader));
		stream.insert(stream.end(), message.begin() + offset,
			message.begin() + offset + chunk);
	}
	return stream;
}


void
vdagent_fill_display_mode(display_mode& mode, uint32 width, uint32 height)
{
	// CVT reduced blanking-like timing at 60 Hz: a virtual display only
	// needs it to be consistent.
	mode.virtual_width = width;
	mode.virtual_height = height;
	mode.h_display_start = 0;
	mode.v_display_start = 0;
	mode.space = B_RGB32;
	mode.flags = B_8_BIT_DAC | B_HARDWARE_CURSOR | B_PARALLEL_ACCESS
		| B_DPMS;
	mode.timing.h_display = width;
	mode.timing.h_sync_start = width + 48;
	mode.timing.h_sync_end = width + 80;
	mode.timing.h_total = width + 160;
	mode.timing.v_display = height;
	mode.timing.v_sync_start = height + 3;
	mode.timing.v_sync_end = height + 9;
	mode.timing.v_total = height + 30;
	mode.timing.pixel_clock = (uint32)((uint64)mode.timing.h_total
		* mode.timing.v_total * 60 / 1000);
	mode.timing.flags = B_POSITIVE_HSYNC;
}


/*!	Brings a size a client or the host asks for to one the screen can
	take: at least what app_server takes, and at most what the virtio_gpu
	framebuffer holds, by the driver's own rule. A wide window fits by its
	pixels (5120 x 1440); one with too many is made smaller in its own
	shape, as the driver does with a host display that is too large.
*/
void
vdagent_fit_screen_size(uint32& width, uint32& height)
{
	virtio_gpu_shrink_to_fit(width, height, VIRTIO_GPU_PAGE_WIDTH,
		VIRTIO_GPU_PAGE_HEIGHT);
	width = std::max<uint32>(320, width);
	height = std::max<uint32>(200, height);
}


/*!	Returns the index of the largest mode of \a modes within \a width x
	\a height, preferring \a space, or -1 if none fits.
*/
int32
vdagent_best_fitting_mode(const display_mode* modes, uint32 count,
	uint32 width, uint32 height, color_space space)
{
	int32 best = -1;
	uint64 bestArea = 0;
	bool bestSpace = false;
	for (uint32 i = 0; i < count; i++) {
		const display_mode& mode = modes[i];
		if (mode.virtual_width > width || mode.virtual_height > height)
			continue;
		uint64 area = (uint64)mode.virtual_width * mode.virtual_height;
		bool sameSpace = mode.space == (uint32)space;
		if (best < 0 || area > bestArea
			|| (area == bestArea && sameSpace && !bestSpace)) {
			best = i;
			bestArea = area;
			bestSpace = sameSpace;
		}
	}
	return best;
}


// #pragma mark - VDAgent


VDAgent::VDAgent()
	:
	BApplication(VDAGENT_SIGNATURE),
	fPortFD(-1),
	fWriteLock("vdagent write"),
	fReader(-1),
	fDisplayWatcher(-1),
	fQuitting(false),
	fClientCapsKnown(false),
	fMaxClipboard(kDefaultMaxClipboard),
	fGuestOwnsClipboard(false),
	fOwnClipboardCount(-1),
	fPointerPort(-1),
	fLastButtons(0),
	fAutoResize(true),
	fRequestedWidth(0),
	fRequestedHeight(0)
{
	memset(fClientCaps, 0, sizeof(fClientCaps));
	_LoadSettings();
}


VDAgent::~VDAgent()
{
}


void
VDAgent::ReadyToRun()
{
	be_clipboard->StartWatching(be_app_messenger);

	fReader = spawn_thread(_ReaderEntry, "vdagent reader", B_NORMAL_PRIORITY,
		this);
	if (fReader >= 0)
		resume_thread(fReader);

	fDisplayWatcher = spawn_thread(_DisplayWatcherEntry,
		"vdagent display watcher", B_NORMAL_PRIORITY, this);
	if (fDisplayWatcher >= 0)
		resume_thread(fDisplayWatcher);
}


bool
VDAgent::QuitRequested()
{
	fQuitting = true;
	be_clipboard->StopWatching(be_app_messenger);

	BAutolock _(fWriteLock);
	if (fPortFD >= 0) {
		close(fPortFD);
		fPortFD = -1;
	}
	return true;
}


void
VDAgent::MessageReceived(BMessage* message)
{
	switch (message->what) {
		case kMsgPortOpened:
			_ResetClientState();
			_AnnounceCapabilities(true);
			break;

		case kMsgPortClosed:
			_ResetClientState();
			break;

		case kMsgAgentMessage:
		{
			uint32 type;
			const void* data;
			ssize_t size;
			if (message->FindUInt32("type", &type) != B_OK
				|| message->FindData("data", B_RAW_TYPE, &data, &size)
					!= B_OK) {
				break;
			}
			_HandleAgentMessage(type, (const uint8*)data, size);
			break;
		}

		case kMsgHostDisplay:
		{
			uint32 width;
			uint32 height;
			if (message->FindUInt32("width", &width) == B_OK
				&& message->FindUInt32("height", &height) == B_OK) {
				syslog(LOG_INFO, "vdagent: the display asks for %" B_PRIu32
					" x %" B_PRIu32, width, height);
				_ScreenSizeRequested(width, height, false);
			}
			break;
		}

		case VDAGENT_GET_AUTO_RESIZE:
		case VDAGENT_SET_AUTO_RESIZE:
		{
			bool enabled;
			if (message->what == VDAGENT_SET_AUTO_RESIZE
				&& message->FindBool("enabled", &enabled) == B_OK
				&& enabled != fAutoResize) {
				fAutoResize = enabled;
				_SaveSettings();
				syslog(LOG_INFO, "vdagent: resizing with the viewer window "
					"turned %s", enabled ? "on" : "off");
				// back to the size of the window right away
				if (enabled && fRequestedWidth > 0 && fRequestedHeight > 0)
					_SetScreenSize(fRequestedWidth, fRequestedHeight);
			}
			BMessage reply(B_REPLY);
			reply.AddBool("enabled", fAutoResize);
			message->SendReply(&reply);
			break;
		}

		case B_CLIPBOARD_CHANGED:
			_GuestClipboardChanged();
			break;

		default:
			BApplication::MessageReceived(message);
			break;
	}
}


// #pragma mark - port


status_t
VDAgent::_ReaderEntry(void* data)
{
	((VDAgent*)data)->_Reader();
	return B_OK;
}


void
VDAgent::_Reader()
{
	bool reported = false;
	while (!fQuitting) {
		int fd = open(kPortPath, O_RDWR);
		if (fd < 0) {
			if (!reported && errno != ENOENT) {
				syslog(LOG_ERR, "vdagent: opening %s failed: %s", kPortPath,
					strerror(errno));
				reported = true;
			}
			// the host may add the port at any time
			snooze(2000000);
			continue;
		}
		reported = false;

		{
			BAutolock _(fWriteLock);
			fPortFD = fd;
		}
		syslog(LOG_INFO, "vdagent: serving %s", kPortPath);
		PostMessage(kMsgPortOpened);

		VDAgentStreamParser parser;
		uint8 buffer[16384];
		while (!fQuitting) {
			ssize_t bytesRead = read(fd, buffer, sizeof(buffer));
			if (bytesRead < 0 && errno == EINTR)
				continue;
			if (bytesRead <= 0)
				break;

			parser.Add(buffer, bytesRead);
			VDAgentParsedMessage parsed;
			while (parser.Next(parsed)) {
				BMessage message(kMsgAgentMessage);
				message.AddUInt32("type", parsed.type);
				message.AddData("data", B_RAW_TYPE, vector_data(parsed.data),
					parsed.data.size(), false);
				PostMessage(&message);
			}
		}

		{
			BAutolock _(fWriteLock);
			if (fPortFD == fd)
				fPortFD = -1;
		}
		close(fd);
		if (fQuitting)
			break;
		syslog(LOG_INFO, "vdagent: %s closed", kPortPath);
		PostMessage(kMsgPortClosed);
		snooze(1000000);
	}
}


status_t
VDAgent::_Send(uint32 type, const void* data, size_t size)
{
	std::vector<uint8> stream = vdagent_encode_message(type, data, size);

	BAutolock _(fWriteLock);
	if (fPortFD < 0)
		return B_NOT_INITIALIZED;

	const uint8* bytes = vector_data(stream);
	size_t left = stream.size();
	while (left > 0) {
		ssize_t written = write(fPortFD, bytes, left);
		if (written < 0) {
			if (errno == EINTR)
				continue;
			return errno;
		}
		bytes += written;
		left -= written;
	}
	return B_OK;
}


// #pragma mark - messages


void
VDAgent::_ResetClientState()
{
	fClientCapsKnown = false;
	memset(fClientCaps, 0, sizeof(fClientCaps));
	fMaxClipboard = kDefaultMaxClipboard;
	fGuestOwnsClipboard = false;
	fLastButtons = 0;
}


bool
VDAgent::_ClientHas(uint32 capability) const
{
	uint32 index = capability / 32;
	if (index >= sizeof(fClientCaps) / sizeof(fClientCaps[0]))
		return false;
	return (fClientCaps[index] & (1U << (capability % 32))) != 0;
}


void
VDAgent::_AnnounceCapabilities(bool request)
{
	uint32 caps = (1U << VD_AGENT_CAP_MOUSE_STATE)
		| (1U << VD_AGENT_CAP_MONITORS_CONFIG)
		| (1U << VD_AGENT_CAP_REPLY)
		| (1U << VD_AGENT_CAP_CLIPBOARD_BY_DEMAND)
		| (1U << VD_AGENT_CAP_SPARSE_MONITORS_CONFIG)
		| (1U << VD_AGENT_CAP_GUEST_LINEEND_LF)
		| (1U << VD_AGENT_CAP_MAX_CLIPBOARD);
	uint32 data[2] = {
		B_HOST_TO_LENDIAN_INT32(request ? 1 : 0),
		B_HOST_TO_LENDIAN_INT32(caps)
	};
	_Send(VD_AGENT_ANNOUNCE_CAPABILITIES, data, sizeof(data));
}


void
VDAgent::_HandleAgentMessage(uint32 type, const uint8* data, size_t size)
{
	switch (type) {
		case VD_AGENT_ANNOUNCE_CAPABILITIES:
		{
			if (size < 4)
				break;
			uint32 request;
			memcpy(&request, data, 4);
			memset(fClientCaps, 0, sizeof(fClientCaps));
			size_t count = std::min<size_t>((size - 4) / 4,
				sizeof(fClientCaps) / sizeof(fClientCaps[0]));
			for (size_t i = 0; i < count; i++) {
				uint32 word;
				memcpy(&word, data + 4 + i * 4, 4);
				fClientCaps[i] = B_LENDIAN_TO_HOST_INT32(word);
			}
			fClientCapsKnown = true;
			syslog(LOG_INFO, "vdagent: client capabilities %#" B_PRIx32,
				fClientCaps[0]);
			if (B_LENDIAN_TO_HOST_INT32(request) != 0)
				_AnnounceCapabilities(false);
			// offer what the guest already has
			_GuestClipboardChanged();
			break;
		}

		case VD_AGENT_MOUSE_STATE:
			if (size >= sizeof(VDAgentMouseStateData))
				_HandleMouse(*(const VDAgentMouseStateData*)data);
			break;

		case VD_AGENT_MONITORS_CONFIG:
			_HandleMonitorsConfig(data, size);
			break;

		case VD_AGENT_CLIPBOARD_GRAB:
			_HandleClipboardGrab(data, size);
			break;

		case VD_AGENT_CLIPBOARD_REQUEST:
		{
			if (size < 4)
				break;
			uint32 clipboardType;
			memcpy(&clipboardType, data, 4);
			_HandleClipboardRequest(B_LENDIAN_TO_HOST_INT32(clipboardType));
			break;
		}

		case VD_AGENT_CLIPBOARD:
			_HandleClipboardData(data, size);
			break;

		case VD_AGENT_CLIPBOARD_RELEASE:
			// The guest keeps the last text it received: Haiku's clipboard
			// holds data, not a promise to deliver it.
			break;

		case VD_AGENT_MAX_CLIPBOARD:
		{
			if (size < 4)
				break;
			int32 max;
			memcpy(&max, data, 4);
			max = B_LENDIAN_TO_HOST_INT32(max);
			fMaxClipboard = max < 0 ? kDefaultMaxClipboard : (uint32)max;
			break;
		}

		case VD_AGENT_CLIENT_DISCONNECTED:
			syslog(LOG_INFO, "vdagent: the client disconnected");
			_ResetClientState();
			break;

		case VD_AGENT_DISPLAY_CONFIG:
		case VD_AGENT_REPLY:
		default:
			break;
	}
}


// #pragma mark - pointer


void
VDAgent::_HandleMouse(const VDAgentMouseStateData& state)
{
	uint32 x = B_LENDIAN_TO_HOST_INT32(state.x);
	uint32 y = B_LENDIAN_TO_HOST_INT32(state.y);
	uint32 buttons = B_LENDIAN_TO_HOST_INT32(state.buttons);

	BScreen screen;
	BRect frame = screen.Frame();
	float width = std::max(1.0f, frame.Width());
	float height = std::max(1.0f, frame.Height());

	vdagent_pointer_event event;
	event.x = x / width;
	event.y = y / height;
	event.buttons = 0;
	if ((buttons & VD_AGENT_LBUTTON_MASK) != 0)
		event.buttons |= B_PRIMARY_MOUSE_BUTTON;
	if ((buttons & VD_AGENT_RBUTTON_MASK) != 0)
		event.buttons |= B_SECONDARY_MOUSE_BUTTON;
	if ((buttons & VD_AGENT_MBUTTON_MASK) != 0)
		event.buttons |= B_TERTIARY_MOUSE_BUTTON;

	// The wheel comes as presses of "buttons": up and down, and side and
	// extra for left and right, as the SPICE clients send horizontal
	// scrolling.
	event.wheel_y = 0;
	event.wheel_x = 0;
	uint32 pressed = buttons & ~fLastButtons;
	if ((pressed & VD_AGENT_UBUTTON_MASK) != 0)
		event.wheel_y--;
	if ((pressed & VD_AGENT_DBUTTON_MASK) != 0)
		event.wheel_y++;
	if ((pressed & VD_AGENT_SBUTTON_MASK) != 0)
		event.wheel_x--;
	if ((pressed & VD_AGENT_EBUTTON_MASK) != 0)
		event.wheel_x++;
	fLastButtons = buttons;

	for (int attempt = 0; attempt < 2; attempt++) {
		if (fPointerPort < 0)
			fPointerPort = find_port(VDAGENT_POINTER_PORT_NAME);
		if (fPointerPort < 0)
			return;
		status_t status = write_port_etc(fPointerPort, VDAGENT_POINTER_EVENT,
			&event, sizeof(event), B_RELATIVE_TIMEOUT, 100000);
		if (status != B_BAD_PORT_ID)
			return;
		// the input_server was restarted
		fPointerPort = -1;
	}
}


// #pragma mark - display


void
VDAgent::_HandleMonitorsConfig(const uint8* data, size_t size)
{
	VDAgentReplyData reply;
	reply.type = B_HOST_TO_LENDIAN_INT32(VD_AGENT_MONITORS_CONFIG);
	reply.error = B_HOST_TO_LENDIAN_INT32(VD_AGENT_ERROR);

	uint32 count = 0;
	if (size >= 8) {
		memcpy(&count, data, 4);
		count = B_LENDIAN_TO_HOST_INT32(count);
	}

	// The first monitor with a size is ours: there is one screen.
	for (uint32 i = 0; i < count && 8 + (i + 1) * 20 <= size; i++) {
		uint32 config[5];
		memcpy(config, data + 8 + i * 20, sizeof(config));
		uint32 height = B_LENDIAN_TO_HOST_INT32(config[0]);
		uint32 width = B_LENDIAN_TO_HOST_INT32(config[1]);
		if (width == 0 || height == 0)
			continue;

		syslog(LOG_INFO, "vdagent: the client asks for %" B_PRIu32 " x %"
			B_PRIu32, width, height);
		fRequestedWidth = width;
		fRequestedHeight = height;
		if (!fAutoResize) {
			syslog(LOG_INFO, "vdagent: keeping the resolution the user "
				"chose");
		} else if (_SetScreenSize(width, height) == B_OK)
			reply.error = B_HOST_TO_LENDIAN_INT32(VD_AGENT_SUCCESS);
		break;
	}

	_Send(VD_AGENT_REPLY, &reply, sizeof(reply));
}


status_t
VDAgent::_SetScreenSize(uint32 width, uint32 height)
{
	vdagent_fit_screen_size(width, height);

	BScreen screen;
	display_mode current;
	if (screen.GetMode(&current) == B_OK && current.virtual_width == width
		&& current.virtual_height == height) {
		_SetOtherWorkspaces(screen, current);
		return B_OK;
	}

	display_mode mode = current;
	vdagent_fill_display_mode(mode, width, height);
	status_t status = screen.SetMode(&mode, false);
	if (status == B_OK) {
		syslog(LOG_INFO, "vdagent: screen set to %" B_PRIu32 " x %" B_PRIu32,
			width, height);
		_SetOtherWorkspaces(screen, mode);
		return B_OK;
	}

	// A driver with fixed modes (VESA, say): take the largest that fits the
	// window.
	display_mode* modes;
	uint32 count;
	if (screen.GetModeList(&modes, &count) != B_OK) {
		syslog(LOG_ERR, "vdagent: setting %" B_PRIu32 " x %" B_PRIu32
			" failed: %s", width, height, strerror(status));
		return status;
	}
	int32 best = vdagent_best_fitting_mode(modes, count, width, height,
		(color_space)current.space);
	if (best >= 0) {
		mode = modes[best];
		status = screen.SetMode(&mode, false);
	}
	free(modes);
	if (best < 0 || status != B_OK) {
		syslog(LOG_ERR, "vdagent: setting %" B_PRIu32 " x %" B_PRIu32
			" failed, and no listed mode fits it", width, height);
		return best < 0 ? B_BAD_VALUE : status;
	}
	syslog(LOG_INFO, "vdagent: screen set to %u x %u, the largest mode in "
		"%" B_PRIu32 " x %" B_PRIu32, mode.virtual_width, mode.virtual_height,
		width, height);
	_SetOtherWorkspaces(screen, mode);
	return B_OK;
}


/*!	The viewer window is the same on every workspace: they all get the mode
	set for the current one, as Screen preferences set "All workspaces".
*/
void
VDAgent::_SetOtherWorkspaces(BScreen& screen, const display_mode& mode)
{
	int32 current = current_workspace();
	int32 count = count_workspaces();
	for (int32 workspace = 0; workspace < count; workspace++) {
		if (workspace == current)
			continue;
		display_mode other;
		if (screen.GetMode(workspace, &other) == B_OK
			&& memcmp(&other, &mode, sizeof(mode)) == 0) {
			continue;
		}
		display_mode copy = mode;
		status_t status = screen.SetMode(workspace, &copy, false);
		if (status != B_OK) {
			syslog(LOG_ERR, "vdagent: setting the mode of workspace %" B_PRId32
				" failed: %s", workspace, strerror(status));
		}
	}
}


void
VDAgent::_ScreenSizeRequested(uint32 width, uint32 height, bool fromClient)
{
	fRequestedWidth = width;
	fRequestedHeight = height;
	if (!fAutoResize) {
		syslog(LOG_INFO, "vdagent: keeping the resolution the user chose");
		return;
	}
	_SetScreenSize(width, height);
}


void
VDAgent::_LoadSettings()
{
	BPath path;
	if (find_directory(B_USER_SETTINGS_DIRECTORY, &path) != B_OK
		|| path.Append(kSettingsName) != B_OK) {
		return;
	}
	BFile file(path.Path(), B_READ_ONLY);
	BMessage settings;
	if (file.InitCheck() != B_OK || settings.Unflatten(&file) != B_OK)
		return;
	bool enabled;
	if (settings.FindBool("auto_resize", &enabled) == B_OK)
		fAutoResize = enabled;
}


void
VDAgent::_SaveSettings()
{
	BPath path;
	if (find_directory(B_USER_SETTINGS_DIRECTORY, &path) != B_OK
		|| path.Append(kSettingsName) != B_OK) {
		return;
	}
	BFile file(path.Path(), B_WRITE_ONLY | B_CREATE_FILE | B_ERASE_FILE);
	BMessage settings;
	settings.AddBool("auto_resize", fAutoResize);
	if (file.InitCheck() == B_OK)
		settings.Flatten(&file);
}


status_t
VDAgent::_DisplayWatcherEntry(void* data)
{
	((VDAgent*)data)->_DisplayWatcher();
	return B_OK;
}


void
VDAgent::_DisplayWatcher()
{
	// Find a virtio_gpu display: the host tells it about window size changes
	// (QEMU passes the SPICE client's requests on to it).
	int fd = -1;
	BDirectory directory(kGraphicsPath);
	BEntry entry;
	while (fd < 0 && directory.GetNextEntry(&entry) == B_OK) {
		BPath path;
		if (entry.GetPath(&path) == B_OK)
			fd = open(path.Path(), O_RDWR);
	}
	if (fd < 0)
		return;

	virtio_gpu_host_display display;
	memset(&display, 0, sizeof(display));
	if (ioctl(fd, VIRTIO_GPU_WAIT_FOR_HOST_DISPLAY, &display, sizeof(display))
			!= 0) {
		// a driver without the call
		close(fd);
		return;
	}

	// The driver counts from 1: a higher count means that the host changed
	// the size before we got here, and nobody followed it yet.
	bool pending = display.count > 1;
	while (!fQuitting) {
		if (pending && display.enabled && display.width > 0
			&& display.height > 0) {
			BMessage message(kMsgHostDisplay);
			message.AddUInt32("width", display.width);
			message.AddUInt32("height", display.height);
			PostMessage(&message);
		}

		uint32 last = display.count;
		display.timeout = 5000000;
		if (ioctl(fd, VIRTIO_GPU_WAIT_FOR_HOST_DISPLAY, &display,
				sizeof(display)) != 0) {
			if (errno == B_INTERRUPTED)
				continue;
			break;
		}
		pending = display.count != last;
	}
	close(fd);
}


// #pragma mark - clipboard


void
VDAgent::_GuestClipboardChanged()
{
	if (!fClientCapsKnown
		|| !_ClientHas(VD_AGENT_CAP_CLIPBOARD_BY_DEMAND)) {
		return;
	}

	if (!be_clipboard->Lock())
		return;
	int32 count = be_clipboard->SystemCount();
	bool hasText = false;
	BMessage* clip = be_clipboard->Data();
	if (clip != NULL) {
		const void* text;
		ssize_t length;
		hasText = clip->FindData("text/plain", B_MIME_TYPE, &text, &length)
			== B_OK && length > 0;
	}
	be_clipboard->Unlock();

	if (count == fOwnClipboardCount) {
		// what we put there for the client
		return;
	}

	if (hasText) {
		uint32 types[1] = { B_HOST_TO_LENDIAN_INT32(VD_AGENT_CLIPBOARD_UTF8_TEXT) };
		if (_Send(VD_AGENT_CLIPBOARD_GRAB, types, sizeof(types)) == B_OK)
			fGuestOwnsClipboard = true;
	} else if (fGuestOwnsClipboard) {
		_Send(VD_AGENT_CLIPBOARD_RELEASE, NULL, 0);
		fGuestOwnsClipboard = false;
	}
}


void
VDAgent::_HandleClipboardRequest(uint32 type)
{
	std::vector<uint8> data(4);
	uint32 replyType = VD_AGENT_CLIPBOARD_NONE;

	if (type == VD_AGENT_CLIPBOARD_UTF8_TEXT && be_clipboard->Lock()) {
		BMessage* clip = be_clipboard->Data();
		const void* text;
		ssize_t length;
		if (clip != NULL && clip->FindData("text/plain", B_MIME_TYPE, &text,
				&length) == B_OK) {
			size_t size = std::min<size_t>(length, fMaxClipboard);
			data.insert(data.end(), (const uint8*)text,
				(const uint8*)text + size);
			replyType = VD_AGENT_CLIPBOARD_UTF8_TEXT;
		}
		be_clipboard->Unlock();
	}

	uint32 littleType = B_HOST_TO_LENDIAN_INT32(replyType);
	memcpy(vector_data(data), &littleType, 4);
	_Send(VD_AGENT_CLIPBOARD, vector_data(data), data.size());
}


void
VDAgent::_HandleClipboardGrab(const uint8* data, size_t size)
{
	// The client has new data: fetch the text right away, the clipboard
	// keeps data only.
	fGuestOwnsClipboard = false;
	for (size_t offset = 0; offset + 4 <= size; offset += 4) {
		uint32 type;
		memcpy(&type, data + offset, 4);
		if (B_LENDIAN_TO_HOST_INT32(type) == VD_AGENT_CLIPBOARD_UTF8_TEXT) {
			uint32 request = B_HOST_TO_LENDIAN_INT32(
				VD_AGENT_CLIPBOARD_UTF8_TEXT);
			_Send(VD_AGENT_CLIPBOARD_REQUEST, &request, sizeof(request));
			return;
		}
	}
}


void
VDAgent::_HandleClipboardData(const uint8* data, size_t size)
{
	if (size < 4)
		return;
	uint32 type;
	memcpy(&type, data, 4);
	if (B_LENDIAN_TO_HOST_INT32(type) != VD_AGENT_CLIPBOARD_UTF8_TEXT)
		return;

	const char* text = (const char*)data + 4;
	size_t length = size - 4;
	while (length > 0 && text[length - 1] == '\0')
		length--;

	if (!be_clipboard->Lock())
		return;
	be_clipboard->Clear();
	BMessage* clip = be_clipboard->Data();
	if (clip != NULL) {
		clip->AddData("text/plain", B_MIME_TYPE, text, length);
		if (be_clipboard->Commit() == B_OK)
			fOwnClipboardCount = be_clipboard->SystemCount();
	}
	be_clipboard->Unlock();
	syslog(LOG_INFO, "vdagent: %" B_PRIuSIZE " bytes of text from the client",
		length);
}


// #pragma mark -


int
main(int argc, char** argv)
{
	if (argc > 1 && strcmp(argv[1], "--test") == 0)
		return vdagent_run_tests();

	VDAgent agent;
	agent.Run();
	return 0;
}
