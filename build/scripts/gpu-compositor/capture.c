// SPDX-License-Identifier: MIT
// Linux SPICE test client. Records one timestamp and native 32-bit pixels
// per display event for the 1280x800 drag and lifecycle test.

#include <fcntl.h>
#include <gbm.h>
#include <libvirt/libvirt.h>
#include <spice-client.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>


static virDomainPtr sDomain;
static struct gbm_device* sGPU;
static GMainLoop* sLoop;
static FILE* sOutput;
static unsigned sSamples;
static unsigned sDraws;
static unsigned sMaps;


static void
save_frame(const uint8_t* bits, int width, int height, int stride)
{
	if (width != 1280 || height != 800)
		return;

	int64_t timestamp = g_get_monotonic_time();
	fwrite(&timestamp, sizeof(timestamp), 1, sOutput);
	for (int y = 0; y < height; y++)
		fwrite(bits + y * stride, 4, width, sOutput);
	sSamples++;
}


static void
draw(SpiceDisplayChannel* channel, int x, int y, int width, int height,
	void* cookie)
{
	const SpiceGlScanout2* page = spice_display_channel_get_gl_scanout2(channel);
	sDraws++;
	if (page == NULL || page->num_planes < 1 || page->num_planes > GBM_MAX_PLANES
		|| page->fd[0] < 0 || sGPU == NULL) {
		goto done;
	}

	struct gbm_import_fd_modifier_data buffer = {
		.width = page->width, .height = page->height, .format = page->format,
		.num_fds = page->num_planes, .modifier = page->modifier
	};
	for (unsigned i = 0; i < page->num_planes; i++) {
		buffer.fds[i] = page->fd[i];
		buffer.offsets[i] = page->offset[i];
		buffer.strides[i] = page->stride[i];
	}

	struct gbm_bo* bo = gbm_bo_import(sGPU, GBM_BO_IMPORT_FD_MODIFIER,
		&buffer, 0);
	if (bo != NULL) {
		uint32_t stride;
		// Mesa checks the incoming value before creating a mapping.
		void* map = NULL;
		uint8_t* data = gbm_bo_map(bo, 0, 0, page->width, page->height,
			GBM_BO_TRANSFER_READ, &stride, &map);
		if (data != NULL) {
			sMaps++;
			save_frame(data, page->width, page->height, stride);
			gbm_bo_unmap(bo, map);
		}
		gbm_bo_destroy(bo);
	}

done:
	spice_display_channel_gl_draw_done(channel);
}


static void
paint(SpiceChannel* channel, int x, int y, int width, int height, void* cookie)
{
	SpiceDisplayPrimary page;
	if (spice_display_channel_get_primary(channel, 0, &page))
		save_frame(page.data, page.width, page.height, page.stride);
}


static int
graphics_fd(void)
{
	return virDomainOpenGraphicsFD(sDomain, 0, VIR_DOMAIN_OPEN_GRAPHICS_SKIPAUTH);
}


static void
open_fd(SpiceChannel* channel, int tls, void* cookie)
{
	spice_channel_open_fd(channel, graphics_fd());
}


static void
new_channel(SpiceSession* session, SpiceChannel* channel, void* cookie)
{
	g_signal_connect(channel, "open-fd", G_CALLBACK(open_fd), NULL);
	if (SPICE_IS_DISPLAY_CHANNEL(channel)) {
		g_signal_connect(channel, "gl-draw", G_CALLBACK(draw), NULL);
		g_signal_connect(channel, "display-invalidate", G_CALLBACK(paint), NULL);
		spice_channel_connect(channel);
	}
}


static gboolean
quit(void* cookie)
{
	g_main_loop_quit(sLoop);
	return G_SOURCE_REMOVE;
}


int
main(int argc, char** argv)
{
	if (argc != 4 || strncmp(argv[1], "renkuos-comp-", 13) != 0) {
		fprintf(stderr, "usage: %s renkuos-comp-NAME output.raw duration-ms\n",
			argv[0]);
		return 1;
	}

	virConnectPtr connection = virConnectOpen("qemu:///system");
	if (connection == NULL)
		return 1;
	sDomain = virDomainLookupByName(connection, argv[1]);
	if (sDomain == NULL)
		return 1;
	const char* node = getenv("COMPOSITOR_RENDER_NODE");
	int fd = open(node != NULL ? node : "/dev/dri/renderD128", O_RDWR);
	if (fd >= 0)
		sGPU = gbm_create_device(fd);
	sOutput = fopen(argv[2], "wb");
	if (sOutput == NULL)
		return 1;
	sLoop = g_main_loop_new(NULL, FALSE);
	SpiceSession* session = spice_session_new();
	g_object_set(session, "gl-scanout", TRUE, NULL);
	g_signal_connect(session, "channel-new", G_CALLBACK(new_channel), NULL);
	if (!spice_session_open_fd(session, graphics_fd()))
		return 1;
	g_timeout_add(atoi(argv[3]), quit, NULL);
	g_main_loop_run(sLoop);
	fprintf(stderr, "samples=%u draws=%u maps=%u misses=%u\n", sSamples,
		sDraws, sMaps, sDraws - sMaps);
	int error = ferror(sOutput);
	return fclose(sOutput) != 0 || error || sSamples == 0 || sDraws != sMaps;
}
