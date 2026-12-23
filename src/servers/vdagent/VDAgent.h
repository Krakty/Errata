/*
 * Copyright 2026, Haiku, Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 *
 * SPDX-License-Identifier: MIT AND BSD-3-Clause
 *
 * The protocol constants and message structures follow spice-protocol's
 * vd_agent.h:
 *
 * Copyright (C) 2009 Red Hat, Inc.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions are
 * met:
 *
 *     * Redistributions of source code must retain the above copyright
 *       notice, this list of conditions and the following disclaimer.
 *     * Redistributions in binary form must reproduce the above copyright
 *       notice, this list of conditions and the following disclaimer in
 *       the documentation and/or other materials provided with the
 *       distribution.
 *     * Neither the name of the copyright holder nor the names of its
 *       contributors may be used to endorse or promote products derived
 *       from this software without specific prior written permission.
 *
 * THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDER AND CONTRIBUTORS "AS
 * IS" AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED
 * TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A
 * PARTICULAR PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT
 * HOLDER OR CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL,
 * SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT
 * LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE,
 * DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY
 * THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
 * (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE
 * OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
 */
#ifndef VDAGENT_H
#define VDAGENT_H


#include <deque>
#include <vector>

#include <Accelerant.h>
#include <Application.h>
#include <Locker.h>
#include <Screen.h>

#include <VDAgentSettings.h>


/*!	The first element of \a vector, or NULL when it is empty: a stand-in for
	std::vector::data(), which gcc 2's library does not have.
*/
template<typename Type>
static inline Type*
vector_data(std::vector<Type>& vector)
{
	return vector.empty() ? NULL : &vector[0];
}


template<typename Type>
static inline const Type*
vector_data(const std::vector<Type>& vector)
{
	return vector.empty() ? NULL : &vector[0];
}


// The SPICE agent protocol, as spice-protocol's vd_agent.h defines it. All
// values are little endian.

enum {
	VDP_CLIENT_PORT = 1,
	VDP_SERVER_PORT = 2,
};

#define VD_AGENT_PROTOCOL		1
#define VD_AGENT_MAX_DATA_SIZE	2048

enum {
	VD_AGENT_MOUSE_STATE = 1,
	VD_AGENT_MONITORS_CONFIG,
	VD_AGENT_REPLY,
	VD_AGENT_CLIPBOARD,
	VD_AGENT_DISPLAY_CONFIG,
	VD_AGENT_ANNOUNCE_CAPABILITIES,
	VD_AGENT_CLIPBOARD_GRAB,
	VD_AGENT_CLIPBOARD_REQUEST,
	VD_AGENT_CLIPBOARD_RELEASE,
	VD_AGENT_FILE_XFER_START,
	VD_AGENT_FILE_XFER_STATUS,
	VD_AGENT_FILE_XFER_DATA,
	VD_AGENT_CLIENT_DISCONNECTED,
	VD_AGENT_MAX_CLIPBOARD,
};

enum {
	VD_AGENT_CAP_MOUSE_STATE = 0,
	VD_AGENT_CAP_MONITORS_CONFIG = 1,
	VD_AGENT_CAP_REPLY = 2,
	VD_AGENT_CAP_CLIPBOARD = 3,
	VD_AGENT_CAP_DISPLAY_CONFIG = 4,
	VD_AGENT_CAP_CLIPBOARD_BY_DEMAND = 5,
	VD_AGENT_CAP_CLIPBOARD_SELECTION = 6,
	VD_AGENT_CAP_SPARSE_MONITORS_CONFIG = 7,
	VD_AGENT_CAP_GUEST_LINEEND_LF = 8,
	VD_AGENT_CAP_GUEST_LINEEND_CRLF = 9,
	VD_AGENT_CAP_MAX_CLIPBOARD = 10,
};

enum {
	VD_AGENT_CLIPBOARD_NONE = 0,
	VD_AGENT_CLIPBOARD_UTF8_TEXT = 1,
};

enum {
	VD_AGENT_SUCCESS = 1,
	VD_AGENT_ERROR = 2,
};

#define VD_AGENT_LBUTTON_MASK (1 << 1)
#define VD_AGENT_MBUTTON_MASK (1 << 2)
#define VD_AGENT_RBUTTON_MASK (1 << 3)
#define VD_AGENT_UBUTTON_MASK (1 << 4)
#define VD_AGENT_DBUTTON_MASK (1 << 5)
#define VD_AGENT_SBUTTON_MASK (1 << 6)
#define VD_AGENT_EBUTTON_MASK (1 << 7)

struct VDAgentMessageHeader {
	uint32	protocol;
	uint32	type;
	uint64	opaque;
	uint32	size;
} _PACKED;

struct VDAgentMouseStateData {
	uint32	x;
	uint32	y;
	uint32	buttons;
	uint8	display_id;
} _PACKED;

struct VDAgentReplyData {
	uint32	type;
	uint32	error;
} _PACKED;


struct VDAgentParsedMessage {
	uint32				protocol;
	uint32				type;
	uint64				opaque;
	std::vector<uint8>	data;
};


/*!	Reassembles agent messages from the byte stream of the port: chunks of up
	to VD_AGENT_MAX_DATA_SIZE bytes, each with a port and size header, carry
	the messages of the client and of the server interleaved.
*/
class VDAgentStreamParser {
public:
								VDAgentStreamParser();

			void				Reset();
			void				Add(const uint8* data, size_t length);
			bool				Next(VDAgentParsedMessage& message);

private:
			void				_Extract(std::vector<uint8>& buffer);

private:
			uint8				fHeader[8];
			size_t				fHeaderFill;
			uint32				fChunkLeft;
			uint32				fChunkPort;
			std::vector<uint8>	fMessages[2];
			std::deque<VDAgentParsedMessage> fComplete;
};


std::vector<uint8> vdagent_encode_message(uint32 type, const void* data,
	size_t size);
void vdagent_fill_display_mode(display_mode& mode, uint32 width,
	uint32 height);
void vdagent_fit_screen_size(uint32& width, uint32& height);
int32 vdagent_best_fitting_mode(const display_mode* modes, uint32 count,
	uint32 width, uint32 height, color_space space);
int vdagent_run_tests();


class VDAgent : public BApplication {
public:
								VDAgent();
	virtual						~VDAgent();

	virtual	void				ReadyToRun();
	virtual	bool				QuitRequested();
	virtual	void				MessageReceived(BMessage* message);

private:
	static	status_t			_ReaderEntry(void* data);
			void				_Reader();
	static	status_t			_DisplayWatcherEntry(void* data);
			void				_DisplayWatcher();

			status_t			_Send(uint32 type, const void* data,
									size_t size);
			void				_ResetClientState();
			bool				_ClientHas(uint32 capability) const;
			void				_AnnounceCapabilities(bool request);
			void				_HandleAgentMessage(uint32 type,
									const uint8* data, size_t size);
			void				_HandleMouse(
									const VDAgentMouseStateData& state);
			void				_HandleMonitorsConfig(const uint8* data,
									size_t size);
			status_t			_SetScreenSize(uint32 width, uint32 height);
			void				_SetOtherWorkspaces(BScreen& screen,
									const display_mode& mode);
			void				_ScreenSizeRequested(uint32 width,
									uint32 height, bool fromClient);
			void				_LoadSettings();
			void				_SaveSettings();
			void				_GuestClipboardChanged();
			void				_HandleClipboardRequest(uint32 type);
			void				_HandleClipboardGrab(const uint8* data,
									size_t size);
			void				_HandleClipboardData(const uint8* data,
									size_t size);

private:
			int					fPortFD;
			BLocker				fWriteLock;
			thread_id			fReader;
			thread_id			fDisplayWatcher;
	volatile bool				fQuitting;

			bool				fClientCapsKnown;
			uint32				fClientCaps[4];
			uint32				fMaxClipboard;
			bool				fGuestOwnsClipboard;
			int32				fOwnClipboardCount;

			port_id				fPointerPort;
			uint32				fLastButtons;

			bool				fAutoResize;
			uint32				fRequestedWidth;
			uint32				fRequestedHeight;
};


#endif	// VDAGENT_H
