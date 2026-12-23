// SPDX-License-Identifier: MIT
#ifndef SURFACE_PROTOCOL_H
#define SURFACE_PROTOCOL_H


#include <OS.h>
#include <Region.h>


// A complete, unscaled B_RGB32 view buffer. The client may reuse the
// previous buffer after AS_SURFACE_RELEASE. AS_SURFACE_FRAME timestamps
// the end of the compositor cycle, not physical scanout.
enum {
	AS_SURFACE_RELEASE = 'RSrl',
	AS_SURFACE_FRAME = 'RSfr'
};

struct GPUSurface {
	port_id	port;
	uint32	handle;
	uint32	stride;
	uint32	width;
	uint32	height;
};


struct SurfaceCommit {
	int32			bitmapToken;
	clipping_rect	damage;
	int32			port;
	uint32			serial;
};


struct SurfaceEvent {
	bigtime_t		time;
	uint32			serial;
	status_t		status;
};


#endif
