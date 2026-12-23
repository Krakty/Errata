/*
 * Copyright 2026, Haiku, Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 *
 * SPDX-License-Identifier: MIT
 *
 * Self test of the protocol code of the SPICE agent ("vdagent --test"): it
 * needs no port, no SPICE client and no display.
 */


#include "VDAgent.h"

#include <stdio.h>
#include <string.h>


static int sFailures = 0;


static void
check(bool ok, const char* what)
{
	printf("%s: %s\n", ok ? "PASS" : "FAIL", what);
	if (!ok)
		sFailures++;
}


int
vdagent_run_tests()
{
	// a small message survives encoding and parsing
	{
		const char text[] = "hello";
		std::vector<uint8> stream = vdagent_encode_message(
			VD_AGENT_CLIPBOARD, text, sizeof(text) - 1);
		check(stream.size() == 8 + sizeof(VDAgentMessageHeader) + 5,
			"one chunk for a small message");

		VDAgentStreamParser parser;
		// byte by byte, as a port may hand it out
		for (size_t i = 0; i < stream.size(); i++)
			parser.Add(&stream[i], 1);
		VDAgentParsedMessage message;
		check(parser.Next(message) && message.type == VD_AGENT_CLIPBOARD
				&& message.protocol == VD_AGENT_PROTOCOL
				&& message.data.size() == 5
				&& memcmp(vector_data(message.data), text, 5) == 0,
			"byte by byte parsing");
		check(!parser.Next(message), "no extra message");
	}

	// a large message is split into chunks and put together again
	{
		std::vector<uint8> data(10000);
		for (size_t i = 0; i < data.size(); i++)
			data[i] = (uint8)(i * 7);
		std::vector<uint8> stream = vdagent_encode_message(
			VD_AGENT_CLIPBOARD, vector_data(data), data.size());
		size_t total = sizeof(VDAgentMessageHeader) + data.size();
		size_t chunks = (total + VD_AGENT_MAX_DATA_SIZE - 1)
			/ VD_AGENT_MAX_DATA_SIZE;
		check(stream.size() == total + 8 * chunks, "chunked encoding");

		// two messages in one read, split at odd places
		std::vector<uint8> twice = stream;
		twice.insert(twice.end(), stream.begin(), stream.end());
		VDAgentStreamParser parser;
		size_t offset = 0;
		size_t step = 1;
		while (offset < twice.size()) {
			size_t take = std::min(step, twice.size() - offset);
			parser.Add(vector_data(twice) + offset, take);
			offset += take;
			step = step * 3 + 1;
		}
		VDAgentParsedMessage first;
		VDAgentParsedMessage second;
		check(parser.Next(first) && first.data == data
				&& parser.Next(second) && second.data == data,
			"chunked messages reassembled");
	}

	// client and server chunks interleaved
	{
		std::vector<uint8> client = vdagent_encode_message(VD_AGENT_CLIPBOARD,
			"abcdef", 6);
		VDAgentMessageHeader header = {};
		header.protocol = VD_AGENT_PROTOCOL;
		header.type = VD_AGENT_CLIENT_DISCONNECTED;
		header.size = 0;
		uint32 serverChunk[2] = { VDP_SERVER_PORT, sizeof(header) };

		// the client message's chunk cut into two chunks around a server one
		size_t firstPart = 8 + 10;
		std::vector<uint8> stream;
		uint32 chunk1[2] = { VDP_CLIENT_PORT, (uint32)(firstPart - 8) };
		stream.insert(stream.end(), (uint8*)chunk1, (uint8*)chunk1 + 8);
		stream.insert(stream.end(), client.begin() + 8,
			client.begin() + firstPart);
		stream.insert(stream.end(), (uint8*)serverChunk,
			(uint8*)serverChunk + 8);
		stream.insert(stream.end(), (uint8*)&header,
			(uint8*)&header + sizeof(header));
		uint32 chunk2[2] = { VDP_CLIENT_PORT,
			(uint32)(client.size() - firstPart) };
		stream.insert(stream.end(), (uint8*)chunk2, (uint8*)chunk2 + 8);
		stream.insert(stream.end(), client.begin() + firstPart, client.end());

		VDAgentStreamParser parser;
		parser.Add(vector_data(stream), stream.size());
		VDAgentParsedMessage a;
		VDAgentParsedMessage b;
		check(parser.Next(a) && a.type == VD_AGENT_CLIENT_DISCONNECTED
				&& parser.Next(b) && b.type == VD_AGENT_CLIPBOARD
				&& b.data.size() == 6
				&& memcmp(vector_data(b.data), "abcdef", 6) == 0,
			"interleaved client and server chunks");
	}

	// display modes for any size
	{
		display_mode mode;
		memset(&mode, 0, sizeof(mode));
		vdagent_fill_display_mode(mode, 1366, 705);
		double refresh = mode.timing.pixel_clock * 1000.0
			/ (mode.timing.h_total * mode.timing.v_total);
		check(mode.virtual_width == 1366 && mode.virtual_height == 705
				&& mode.timing.h_display == 1366
				&& mode.timing.v_display == 705
				&& mode.space == B_RGB32 && refresh > 59 && refresh < 61,
			"display mode for 1366 x 705");
	}

	// sizes asked for: what fits by its pixels stays, the rest shrinks
	{
		const uint32 sizes[][4] = {
			{ 1366, 705, 1366, 705 },
			{ 3840, 2160, 3840, 2160 },
			{ 5120, 1440, 5120, 1440 },
			{ 5760, 1080, 5760, 1080 },
			{ 8192, 1012, 8192, 1012 },
			{ 5120, 2160, 3920, 1653 },
			{ 3840, 2400, 3360, 2100 },
			{ 100, 100, 320, 200 },
		};
		bool ok = true;
		for (size_t i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++) {
			uint32 width = sizes[i][0];
			uint32 height = sizes[i][1];
			vdagent_fit_screen_size(width, height);
			if (width != sizes[i][2] || height != sizes[i][3]) {
				printf("%u x %u became %u x %u, not %u x %u\n",
					(unsigned)sizes[i][0], (unsigned)sizes[i][1],
					(unsigned)width, (unsigned)height,
					(unsigned)sizes[i][2], (unsigned)sizes[i][3]);
				ok = false;
			}
		}
		check(ok, "screen sizes fit by their pixels");

		// a size whose products would wrap in 32 bits
		uint32 width = 0xffffff00;
		uint32 height = 0xffffff00;
		vdagent_fit_screen_size(width, height);
		check(width >= 320 && height >= 200 && (uint64)width * height
				<= (uint64)3840 * 2160 && width <= 8192 && height <= 8192,
			"a huge size comes down to one that fits");
	}

	// the fallback for drivers with fixed modes
	{
		display_mode modes[4];
		memset(modes, 0, sizeof(modes));
		const uint16 sizes[4][2] = {
			{ 1024, 768 }, { 1280, 800 }, { 1280, 1024 }, { 800, 600 } };
		for (int i = 0; i < 4; i++) {
			modes[i].virtual_width = sizes[i][0];
			modes[i].virtual_height = sizes[i][1];
			modes[i].space = B_RGB32;
		}
		check(vdagent_best_fitting_mode(modes, 4, 1152, 900, B_RGB32) == 0,
			"largest fixed mode within 1152 x 900 is 1024 x 768");
		check(vdagent_best_fitting_mode(modes, 4, 1300, 1000, B_RGB32) == 1,
			"largest fixed mode within 1300 x 1000 is 1280 x 800");
		check(vdagent_best_fitting_mode(modes, 4, 640, 480, B_RGB32) == -1,
			"no fixed mode within 640 x 480");
	}

	printf("%s\n", sFailures == 0 ? "all checks passed" : "checks FAILED");
	return sFailures == 0 ? 0 : 1;
}
