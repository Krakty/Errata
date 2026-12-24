// SPDX-License-Identifier: MIT

#include "Compositor.h"

#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <map>
#include <new>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>
#include <virtio/virtgpu_render.h>

#include <Autolock.h>
#include <SurfaceProtocol.h>

#include <EGL/egl.h>
#include <GLES3/gl3.h>

#include "Desktop.h"
#include "HWInterface.h"
#include "MallocBuffer.h"
#include "Window.h"
#include "WindowBuffer.h"


// The boot image need not contain EGL or a GLES implementation.
#define EGL_FUNCTIONS(F) \
	F(eglGetDisplay) F(eglInitialize) F(eglBindAPI) F(eglChooseConfig) \
	F(eglCreateContext) F(eglCreatePbufferSurface) F(eglMakeCurrent) \
	F(eglDestroySurface) F(eglDestroyContext) F(eglTerminate) F(eglGetProcAddress)

#define GL_FUNCTIONS(F) \
	F(glGetString) F(glGetError) F(glCreateProgram) F(glCreateShader) \
	F(glShaderSource) F(glCompileShader) F(glAttachShader) F(glDeleteShader) \
	F(glLinkProgram) F(glGetProgramiv) F(glUseProgram) F(glGetUniformLocation) \
	F(glDeleteTextures) F(glUniform1i) F(glUniform2f) F(glUniform4f) \
	F(glUniform1fv) F(glUniform4fv) F(glDrawArraysInstanced) \
	F(glGenTextures) F(glBindTexture) \
	F(glTexParameteri) F(glTexImage2D) F(glTexSubImage2D) F(glPixelStorei) \
	F(glViewport) F(glEnable) F(glDisable) F(glBlendFuncSeparate) \
	F(glScissor) F(glClearColor) F(glClear) F(glDrawArrays) F(glReadPixels)


struct Compositor::GPU {
	GPU();
	~GPU();

	bool Init();
	bool Resize(uint32 width, uint32 height);
	void Attach(GLenum type, const char* source);
	struct Texture {
		GLuint name;
		int32 width;
		int32 height;
		int32 revision;
		BRegion valid;
		BRegion imported;
		BRegion edges;
		uint8 edgeAlpha;
		uint32 edgeRevision;
	};

	typedef std::map<area_id, Texture> TextureMap;

	void Prune(Desktop* desktop);
	bool Shadow(const BRegion& region, const WindowShape& shape);
	void DrawNativeEdges(const BRegion& native, Window* window, uint8 alpha);
	void UploadMask(const BRegion& missing, BPoint origin);
	Texture* Bind(WindowBufferHWInterface* source, bool importing = false);
	bool CanBind(WindowBufferHWInterface* source) const;
	void Draw(const BRegion& region, uint8 alpha, bool useAlpha,
		WindowBufferHWInterface* source = NULL, BPoint* maskOrigin = NULL);


	struct Pending {
		GPUSurface surface;
		BRect local;
		team_id team;
		area_id area;
	};
	std::vector<Pending> pending;
	std::vector<void*> reading;
	typedef status_t (*Import)(unsigned, int, unsigned, unsigned, unsigned,
		unsigned, unsigned, unsigned, sem_id, void**);
	typedef void (*Release)(void*);
	Release release;
	typedef int (*Scanout)(virtgpu_render_present*, const clipping_rect*);
	typedef void (*Submit)();
	Submit submit;
	Scanout scanout;
	virtgpu_render_present page;
	int fd;
	GLuint pointer;
	int32 cursorGeneration;
	BRect cursorArea;
	void Cursor(HWInterface* interface);
	void* vendor;
	Import import;
	EGLDisplay display;
	EGLConfig config;
	EGLContext context;
	EGLSurface surface;
	GLuint program;
	GLuint texture;
	TextureMap windows;
	uint32 cachedPixels;
	GLint originLocation;
	GLint rectLocation;
	GLint alphaLocation;
	GLint nativeLocation;
	GLint shadowCount;
	GLint shadowBoxes;
	GLint shadowCorners;
	GLint shadowColor;
	MallocBuffer* mask;
	bool reported;
	int32 rejected;
		// pages in a row the driver didn't take for their size

	#define DECLARE(name) __typeof__(&::name) name;
	EGL_FUNCTIONS(DECLARE)
	GL_FUNCTIONS(DECLARE)
	#undef DECLARE
};


Compositor::GPU::GPU()
	:
	scanout(NULL),
	fd(-1),
	cursorGeneration(-1),
	vendor(NULL),
	import(NULL),
	display(EGL_NO_DISPLAY),
	context(EGL_NO_CONTEXT),
	surface(EGL_NO_SURFACE),
	cachedPixels(0),
	mask(NULL),
	reported(false),
	rejected(0)
{
}


Compositor::GPU::~GPU()
{
	delete mask;
	if (display != EGL_NO_DISPLAY) {
		eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
		if (surface != EGL_NO_SURFACE)
			eglDestroySurface(display, surface);
		if (context != EGL_NO_CONTEXT)
			eglDestroyContext(display, context);
		eglTerminate(display);
	}
	if (vendor != NULL)
		dlclose(vendor);
}


void
Compositor::GPU::Attach(GLenum type, const char* source)
{
	GLuint shader = glCreateShader(type);
	glShaderSource(shader, 1, &source, NULL);
	glCompileShader(shader);
	glAttachShader(program, shader);
	glDeleteShader(shader);
}


bool
Compositor::GPU::Init()
{
	// GLVND owns process-wide dispatch state. Unloading it after a failed
	// probe can call a finalizer in an already unloaded image.
	static void* const library = dlopen("libEGL.so.1", RTLD_NOW | RTLD_LOCAL);
	if (library == NULL)
		return false;

	#define LOAD(name) \
		name = (__typeof__(name))dlsym(library, #name); \
		if (name == NULL) return false;
	EGL_FUNCTIONS(LOAD)
	#undef LOAD

	EGLDisplay candidate = eglGetDisplay(EGL_DEFAULT_DISPLAY);
	if (candidate == EGL_NO_DISPLAY || !eglInitialize(candidate, NULL, NULL))
		return false;
	display = candidate;

	const EGLint attributes[] = {
		EGL_SURFACE_TYPE, EGL_PBUFFER_BIT,
		EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT,
		EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8,
		EGL_ALPHA_SIZE, 8, EGL_NONE
	};
	EGLint count;
	if (!eglBindAPI(EGL_OPENGL_ES_API)
		|| !eglChooseConfig(display, attributes, &config, 1, &count)
		|| count == 0) {
		return false;
	}

	const EGLint version[] = { EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE };
	context = eglCreateContext(display, config, EGL_NO_CONTEXT, version);
	if (context == EGL_NO_CONTEXT)
		return false;

	#define LOAD(name) \
		name = (__typeof__(name))eglGetProcAddress(#name); \
		if (name == NULL) return false;
	GL_FUNCTIONS(LOAD)
	#undef LOAD

	if (!Resize(1, 1))
		return false;

	const char* renderer = (const char*)glGetString(GL_RENDERER);
	if (renderer == NULL || strstr(renderer, "llvmpipe") != NULL
		|| strstr(renderer, "softpipe") != NULL) {
		return false;
	}

	// Treat the first row in memory as GL row zero. The texture, pbuffer
	// and back buffer all use the same byte order, including the BGR lanes.
	program = glCreateProgram();
	Attach(GL_VERTEX_SHADER,
		"#version 300 es\n"
		"uniform vec4 rects[32];\n"
		"void main() {\n"
		"  vec2 p = vec2(gl_VertexID & 1, gl_VertexID >> 1);\n"
		"  vec4 rect = rects[gl_InstanceID];\n"
		"  gl_Position = vec4(rect.xy + p * rect.zw, 0., 1.);\n"
		"}\n");
	Attach(GL_FRAGMENT_SHADER,
		"#version 300 es\n"
		"precision highp float;\n"
		"uniform highp sampler2D pixels;\n"
		"uniform vec2 origin;\n"
		"uniform vec2 alpha;\n"
		"uniform bool nativeColor;\n"
		"uniform int boxCount;\n"
		"uniform vec4 boxes[4], corners[4], tint;\n"
		"uniform float profile[33];\n"
		"out vec4 color;\n"
		"float edge(float d) {\n"
		"  return profile[int(clamp(d + 16., 0., 32.))];\n"
		"}\n"
		"float shade(vec4 box, vec4 radius) {\n"
		"  vec2 p = floor(gl_FragCoord.xy);\n"
		"  vec2 a = p - box.xy, b = box.zw - p;\n"
		"  vec2 d = min(a, b), farEdge = max(a, b);\n"
		"  float r = a.y < b.y ? (a.x < b.x ? radius.x : radius.y)\n"
		"                      : (a.x < b.x ? radius.z : radius.w);\n"
		"  if (r > 0. && max(d.x, d.y) <= r) {\n"
		"    float q = r - length(vec2(r) - d);\n"
		"    float cov = floor(mix(edge(floor(q)), edge(floor(q)+1.),\n"
		"                          floor(fract(q)*256.)/256.));\n"
		"    return floor(edge(r)*edge(farEdge.x)/255.)\n"
		"         * floor(cov*edge(farEdge.y)/255.);\n"
		"  }\n"
		"  return floor(edge(a.x)*edge(b.x)/255.)\n"
		"       * floor(edge(a.y)*edge(b.y)/255.);\n"
		"}\n"
		"void main() {\n"
		"  if (boxCount > 0) {\n"
		"    float v = 0.;\n"
		"    for (int i = 0; i < boxCount; i++)\n"
		"      v = max(v, shade(boxes[i], corners[i]));\n"
		"    color = vec4(tint.rgb, floor(floor(v/255.)*tint.a)/255.);\n"
		"    return;\n"
		"  }\n"
		"  vec4 c = texelFetch(pixels, ivec2(gl_FragCoord.xy - origin), 0);\n"
		"  color = vec4(nativeColor ? c.rgb : c.bgr, alpha.x + alpha.y * c.a);\n"
		"}\n");
	glLinkProgram(program);
	GLint linked = 0;
	glGetProgramiv(program, GL_LINK_STATUS, &linked);
	if (!linked)
		return false;
	glUseProgram(program);
	originLocation = glGetUniformLocation(program, "origin");
	rectLocation = glGetUniformLocation(program, "rects[0]");
	alphaLocation = glGetUniformLocation(program, "alpha");
	nativeLocation = glGetUniformLocation(program, "nativeColor");
	shadowCount = glGetUniformLocation(program, "boxCount");
	shadowBoxes = glGetUniformLocation(program, "boxes[0]");
	shadowCorners = glGetUniformLocation(program, "corners[0]");
	shadowColor = glGetUniformLocation(program, "tint");
	if (WindowShape::ShadowMargin() == 15) {
		float profile[33] = {};
		for (int i = 0; i < 31; i++)
			profile[i + 1] = WindowShape::ShadowProfile()[i];
		profile[32] = 255;
		glUniform1fv(glGetUniformLocation(program, "profile[0]"), 33, profile);
	}
	glDisable(GL_DITHER);
	glBlendFuncSeparate(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_ONE,
		GL_ONE_MINUS_SRC_ALPHA);
	vendor = dlopen("/boot/system/add-ons/opengl/egl_vendor.d/libEGL_mesa.so.0",
		RTLD_NOW | RTLD_LOCAL);
	if (vendor != NULL) {
		import = (Import)dlsym(vendor, "renkuImportSurface");
		scanout = (Scanout)dlsym(vendor, "renkuBeginScanout");
		submit = (Submit)dlsym(vendor, "renkuEndScanout");
		release = (Release)dlsym(vendor, "renkuReleaseSurface");
	}
	if (scanout == NULL || submit == NULL || release == NULL || import == NULL)
		return false;
	debug_printf("app_server: GLES compositor renderer %s with GPU import\n",
		renderer);
	return glGetError() == GL_NO_ERROR;
}


bool
Compositor::GPU::Resize(uint32 width, uint32 height)
{
	if (mask != NULL && mask->Width() == width && mask->Height() == height)
		return true;
	if ((uint64)width * height > SIZE_MAX / 4
		|| (uint64)width * height > UINT32_MAX / 4) {
		return false;
	}

	delete mask;
	mask = new(std::nothrow) MallocBuffer(width, height);
	if (mask == NULL || mask->InitCheck() != B_OK)
		return false;

	const EGLint size[] = { EGL_WIDTH, (EGLint)width, EGL_HEIGHT,
		(EGLint)height, EGL_NONE };
	EGLSurface next = eglCreatePbufferSurface(display, config, size);
	if (next == EGL_NO_SURFACE)
		return false;
	if (!eglMakeCurrent(display, next, next, context)) {
		eglDestroySurface(display, next);
		return false;
	}
	if (surface == EGL_NO_SURFACE) {
		glGenTextures(1, &pointer);
		glBindTexture(GL_TEXTURE_2D, pointer);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
		glGenTextures(1, &texture);
		glBindTexture(GL_TEXTURE_2D, texture);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
	} else {
		glBindTexture(GL_TEXTURE_2D, texture);
		eglDestroySurface(display, surface);
	}
	surface = next;
	glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, width, height, 0, GL_RGBA,
		GL_UNSIGNED_BYTE, NULL);
	cursorArea = BRect();
	glViewport(0, 0, width, height);
	return glGetError() == GL_NO_ERROR;
}


// The compositor lock protects GL names. A hidden, closed or reallocated
// window no longer needs its texture, even if its former area is still mapped.
void
Compositor::GPU::Prune(Desktop* desktop)
{
	WindowList& list = desktop->CurrentWindows();
	for (TextureMap::iterator it = windows.begin(); it != windows.end();) {
		Window* window = list.FirstWindow();
		for (; window != NULL; window = window->NextWindow(
				desktop->CurrentWorkspace())) {
			if (!window->IsHidden() && window->BufferInterface() != NULL
				&& window->BufferInterface()->Buffer().Area() == it->first) {
				break;
			}
		}
		if (window != NULL) {
			++it;
			continue;
		}

		Texture& entry = it->second;
		cachedPixels -= entry.width * entry.height;
		glDeleteTextures(1, &entry.name);
		windows.erase(it++);
	}
}


// Cap retained texture storage at 64 MiB, in addition to the scratch
// texture. Larger working sets can still be drawn a region at a time.
static const uint32 kMaxPixels = 64 * 1024 * 1024 / 4;


/*!	Whether Bind() has, or can make, a texture for the window of \a source:
	not for a window that is larger than the screen in either direction, nor
	for one that does not fit into what is left of the texture budget.
*/
bool
Compositor::GPU::CanBind(WindowBufferHWInterface* source) const
{
	if (source == NULL || mask == NULL)
		return false;

	const WindowBuffer& buffer = source->Buffer();
	int32 width = buffer.Frame().IntegerWidth() + 1;
	int32 height = buffer.Frame().IntegerHeight() + 1;
	if (width <= 0 || height <= 0 || width > (int32)mask->Width()
		|| height > (int32)mask->Height()) {
		return false;
	}

	uint32 cached = cachedPixels;
	TextureMap::const_iterator it = windows.find(buffer.Area());
	if (it != windows.end()) {
		if (it->second.width == width && it->second.height == height)
			return true;
		cached -= it->second.width * it->second.height;
	}
	return (uint32)width * height <= kMaxPixels - cached;
}


Compositor::GPU::Texture*
Compositor::GPU::Bind(WindowBufferHWInterface* source, bool importing)
{
	// Direct windows only cache explicitly committed GPU pixels.
	if (source == NULL)
		return NULL;

	const WindowBuffer& buffer = source->Buffer();
	int32 width = buffer.Frame().IntegerWidth() + 1;
	int32 height = buffer.Frame().IntegerHeight() + 1;
	if (width > (int32)mask->Width() || height > (int32)mask->Height())
		return NULL;

	TextureMap::iterator it = windows.find(buffer.Area());
	if (it != windows.end()
		&& (it->second.width != width || it->second.height != height)) {
		cachedPixels -= it->second.width * it->second.height;
		glDeleteTextures(1, &it->second.name);
		windows.erase(it);
		it = windows.end();
	}
	if (it == windows.end()) {
		if (buffer.HasScreenLayout() && !importing)
			return NULL;
		if ((uint32)width * height > kMaxPixels - cachedPixels)
			return NULL;

		source->Import(BRect());
		Texture& entry = windows[buffer.Area()];
		entry.width = width;
		entry.height = height;
		entry.revision = source->Revision();
		cachedPixels += width * height;
		glGenTextures(1, &entry.name);
		glBindTexture(GL_TEXTURE_2D, entry.name);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
		glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, width, height, 0, GL_RGBA,
			GL_UNSIGNED_BYTE, NULL);
		return &entry;
	}

	Texture& entry = it->second;
	glBindTexture(GL_TEXTURE_2D, entry.name);
	int32 revision = source->Revision();
	if (entry.revision != revision) {
		entry.revision = revision;
		BRect written;
		source->TakeDamage(entry.imported, written);
		if (written.IsValid()) {
			entry.valid.Exclude(written);
			entry.edges.Exclude(written);
		}
		entry.valid.Include(&entry.imported);
	}
	return &entry;
}


// Match _DrawShadow's edge profile and corner interpolation. More
// complicated outlines and overlapping radii use the software mask.
bool
Compositor::GPU::Shadow(const BRegion& region, const WindowShape& shape)
{
	const std::vector<BRect>& boxes = shape.ShadowRects();
	if (boxes.empty() || boxes.size() > 4 || WindowShape::ShadowMargin() != 15)
		return false;

	float bounds[4][4];
	float radii[4][4] = {};
	for (size_t i = 0; i < boxes.size(); i++) {
		bounds[i][0] = (int32)boxes[i].left;
		bounds[i][1] = (int32)boxes[i].top;
		bounds[i][2] = (int32)boxes[i].right;
		bounds[i][3] = (int32)boxes[i].bottom;
	}

	const std::vector<WindowShape::Corner>& corners = shape.Corners();
	int32 offset = shape.IsGlow() ? 0 : WindowShape::ShadowOffset();
	for (size_t c = 0; c < corners.size(); c++) {
		const WindowShape::Corner& corner = corners[c];
		if (!shape.EdgeRegion().Intersects(corner.frame))
			continue;
		BRect frame = corner.frame.OffsetByCopy(0, offset);
		bool left = corner.kind == WindowShape::LEFT_TOP
			|| corner.kind == WindowShape::LEFT_BOTTOM;
		bool top = corner.kind == WindowShape::LEFT_TOP
			|| corner.kind == WindowShape::RIGHT_TOP;
		for (size_t i = 0; i < boxes.size(); i++) {
			const BRect& box = boxes[i];
			if (!box.Contains(frame)
				|| (left ? box.left != frame.left : box.right != frame.right)
				|| (top ? box.top != frame.top : box.bottom != frame.bottom)) {
				continue;
			}
			if (box.Width() <= 2 * corner.radius || box.Height() <= 2 * corner.radius)
				return false;
			radii[i][corner.kind] = corner.radius;
			break;
		}
	}

	rgb_color color = shape.IsGlow() ? shape.GlowColor() : make_color(0, 0, 0);
	float strength = shape.IsGlow() ? WindowShape::GlowAlpha() : WindowShape::ShadowAlpha();
	glUniform4f(shadowColor, color.red / 255.f, color.green / 255.f,
		color.blue / 255.f, strength / 255.f);
	glUniform4fv(shadowBoxes, boxes.size(), bounds[0]);
	glUniform4fv(shadowCorners, boxes.size(), radii[0]);
	glUniform1i(shadowCount, boxes.size());
	BPoint origin(0, 0);
	Draw(region, 255, true, NULL, &origin);
	glUniform1i(shadowCount, 0);
	return true;
}


void
Compositor::GPU::DrawNativeEdges(const BRegion& native, Window* window,
	uint8 alpha)
{
	WindowBufferHWInterface* source = window->BufferInterface();
	BRegion solid(native);
	for (int32 j = 0; j < native.CountRects(); j++) {
		clipping_rect r = native.RectAtInt(j);
		for (int32 y = r.top; y <= r.bottom; y++) {
			for (int32 x = r.left; x <= r.right; x++) {
				uint8 cover = window->Shape().CoverageAt(BPoint(x, y));
				if (cover == 255)
					continue;
				BRect pixel(x, y, x, y);
				solid.Exclude(pixel);
				if (cover != 0) {
					Draw(BRegion(pixel), cover * alpha / 255,
						false, source);
				}
			}
		}
	}
	Draw(solid, alpha, false, source);
}


void
Compositor::GPU::UploadMask(const BRegion& missing, BPoint origin)
{
	uint32 stride = mask->BytesPerRow();
	glPixelStorei(GL_UNPACK_ROW_LENGTH, stride / 4);
	for (int32 j = 0; j < missing.CountRects(); j++) {
		clipping_rect r = missing.RectAtInt(j);
		glTexSubImage2D(GL_TEXTURE_2D, 0, r.left - origin.x,
			r.top - origin.y, r.right - r.left + 1, r.bottom - r.top + 1,
			GL_RGBA, GL_UNSIGNED_BYTE, (uint8*)mask->Bits()
				+ r.top * stride + r.left * 4);
	}
}


void
Compositor::GPU::Draw(const BRegion& region, uint8 alpha, bool useAlpha,
	WindowBufferHWInterface* source, BPoint* maskOrigin)
{
	if (region.CountRects() == 0)
		return;

	Texture* cached = Bind(source);
	if (cached == NULL && maskOrigin == NULL)
		glBindTexture(GL_TEXTURE_2D, texture);

	// Validity is in window coordinates. A move changes only the origin,
	// and drawing a previously occluded part uploads just the missing texels.
	BPoint origin = cached != NULL ? source->Buffer().Frame().LeftTop()
		: maskOrigin != NULL ? *maskOrigin : BPoint(0, 0);
	glUniform2f(originLocation, origin.x, origin.y);
	BRegion upload(region);
	if (maskOrigin != NULL)
		upload.MakeEmpty();
	if (cached != NULL) {
		upload.OffsetBy(-origin.x, -origin.y);
		upload.Exclude(&cached->valid);
		if (upload.CountRects() > 1) {
			BRect bounds = upload.Frame();
			if (bounds.Width() * bounds.Height() < 8192
				&& !cached->edges.Intersects(bounds)
				&& !cached->imported.Intersects(bounds)) {
				upload.Set(bounds);
			}
		}
		if (!source->Buffer().HasScreenLayout())
			cached->valid.Include(&upload);
	}
	uint32 stride = source != NULL ? source->Buffer().BytesPerRow()
		: mask->BytesPerRow();
	glPixelStorei(GL_UNPACK_ROW_LENGTH, stride / 4);
	for (int32 i = 0; i < upload.CountRects(); i++) {
		clipping_rect r = upload.RectAtInt(i);
		const uint8* pixels = source != NULL
			? source->Buffer().PixelAt(r.left + origin.x, r.top + origin.y)
			: (const uint8*)mask->Bits() + (size_t)r.top * stride + r.left * 4;
		glTexSubImage2D(GL_TEXTURE_2D, 0, r.left, r.top,
			r.right - r.left + 1, r.bottom - r.top + 1, GL_RGBA,
			GL_UNSIGNED_BYTE, pixels);
	}

	float opacity = alpha / 255.0f;
	glUniform2f(alphaLocation, useAlpha ? 0 : opacity, useAlpha ? opacity : 0);
	if (useAlpha || alpha < 255)
		glEnable(GL_BLEND);
	else
		glDisable(GL_BLEND);

	const float sx = 2.0f / mask->Width();
	const float sy = 2.0f / mask->Height();
	BRegion native;
	BRegion uploaded(region);
	if (cached != NULL && cached->imported.CountRects() > 0) {
		native = cached->imported;
		native.OffsetBy(origin.x, origin.y);
		native.IntersectWith(&region);
		uploaded.Exclude(&native);
	}
	for (int pass = 0; pass < 2; pass++) {
		const BRegion& part = pass == 0 ? uploaded : native;
		if (part.CountRects() == 0)
			continue;
		glUniform1i(nativeLocation, pass);
		float rects[32][4];
		for (int32 i = 0; i < part.CountRects();) {
			int32 count = min_c(32, part.CountRects() - i);
			for (int32 j = 0; j < count; j++) {
				clipping_rect r = part.RectAtInt(i++);
				rects[j][0] = sx * r.left - 1;
				rects[j][1] = sy * r.top - 1;
				rects[j][2] = sx * (r.right - r.left + 1);
				rects[j][3] = sy * (r.bottom - r.top + 1);
			}
			glUniform4fv(rectLocation, count, rects[0]);
			glDrawArraysInstanced(GL_TRIANGLE_STRIP, 0, 4, count);
		}
	}
}


// Each render target has its own copy of the cursor. A partial repaint
// touching it must restore the whole footprint before blending it again.
void
Compositor::_IncludeCursor(BRegion& damage)
{
	HWInterface* hw = fDesktop->HWInterface();
	if (!hw->LockFloatingOverlays())
		return;
	ServerCursorReference cursor = hw->CursorAndDragBitmap();
	if (cursor && hw->IsCursorVisible()) {
		BPoint origin = hw->CursorPosition() - cursor->GetHotSpot();
		BRect area = cursor->Bounds().OffsetToCopy(origin);
		if (damage.Intersects(area) || !fSnapshots.empty())
			damage.Include(area);
	}
	if (!fSnapshots.empty() && damage.CountRects() == 0)
		damage.Include(BRect(0, 0, 0, 0));
	hw->UnlockFloatingOverlays();
}


void
Compositor::GPU::Cursor(HWInterface* interface)
{
	ServerCursorReference cursor = interface->CursorAndDragBitmap();
	if (!cursor || !interface->IsCursorVisible())
		return;
	BPoint origin = interface->CursorPosition() - cursor->GetHotSpot();
	cursorArea = cursor->Bounds().OffsetToCopy(origin) & (BRect)mask->Bounds();
	if (!cursorArea.IsValid())
		return;
	int32 w = cursorArea.IntegerWidth() + 1;
	int32 h = cursorArea.IntegerHeight() + 1;
	glBindTexture(GL_TEXTURE_2D, pointer);
	if (cursorGeneration != interface->CursorGeneration()) {
		cursorGeneration = interface->CursorGeneration();
		glPixelStorei(GL_UNPACK_ROW_LENGTH, cursor->BytesPerRow() / 4);
		glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, cursor->Width(), cursor->Height(),
			0, GL_RGBA, GL_UNSIGNED_BYTE, cursor->Bits());
	}
	float sx = 2.0f / mask->Width(), sy = 2.0f / mask->Height();
	glUniform4f(rectLocation, sx * cursorArea.left - 1, sy * cursorArea.top - 1,
		sx * w, sy * h);
	glUniform2f(originLocation, origin.x, origin.y);
	glUniform2f(alphaLocation, 0, 1);
	glUniform1i(nativeLocation, false);
	glEnable(GL_BLEND);
	glBlendFuncSeparate(GL_ONE, GL_ONE_MINUS_SRC_ALPHA, GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
	glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
	glBlendFuncSeparate(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
}


void
Compositor::_ReadGPU()
{
	GPU& gpu = *fGPU;
	HWInterface* hw = fDesktop->HWInterface();
	RenderingBuffer* target = hw->FrontBuffer();
	if (target != NULL && target->Width() == gpu.mask->Width()
		&& target->Height() == gpu.mask->Height()) {
		gpu.glPixelStorei(GL_PACK_ROW_LENGTH, target->BytesPerRow() / 4);
		gpu.glReadPixels(0, 0, target->Width(), target->Height(), GL_RGBA,
			GL_UNSIGNED_BYTE, target->Bits());
		for (uint32 y = 0; y < target->Height(); y++) {
			uint8* p = (uint8*)target->Bits() + y * target->BytesPerRow();
			for (uint32 x = 0; x < target->Width(); x++, p += 4)
				std::swap(p[0], p[2]);
		}
	}
}


void
Compositor::_StopScanout()
{
	if (!fScanning)
		return;
	fDesktop->HWInterface()->SetCursorCompositor(NULL);
	virtgpu_render_present reset = {};
	ioctl(fGPU->fd, VIRTGPU_RENDER_PRESENT, &reset, sizeof(reset));
	fScanning = false;
	fGPU->reported = false;
		// say so when the GPU composes again
	fPageBehind.MakeEmpty();
	Composite(BRegion((BRect)fGPU->mask->Bounds()));
}


status_t
Compositor::_CompleteGPU()
{
	BAutolock locker(fLock);
	GPU& gpu = *fGPU;
	if (!fScanning) {
		// ScreenTaken() returned to the framebuffer after the interrupt
		// was armed. Retire the old page without putting it back on screen.
		virtgpu_render_wait wait = { gpu.page.handle, VIRTGPU_WAIT_NOWAIT };
		if (ioctl(gpu.fd, VIRTGPU_RENDER_WAIT, &wait, sizeof(wait)) != 0
			&& errno == B_BUSY) {
			return B_WOULD_BLOCK;
		}
		fSubmitted = false;
		return B_CANCELED;
	}
	if (ioctl(gpu.fd, VIRTGPU_RENDER_PRESENT, &gpu.page, sizeof(gpu.page)) != 0) {
		if (errno == B_WOULD_BLOCK)
			return B_WOULD_BLOCK;
		if (errno == B_BAD_VALUE && ++gpu.rejected <= 3) {
			// The driver takes a page of the display's size only. A frame
			// drawn while the mode was being changed has the old one: it is
			// dropped, and the screen is drawn again for the new mode.
			fSubmitted = false;
			RenderingBuffer* front = fDesktop->HWInterface()->FrontBuffer();
			if (front != NULL)
				Composite(BRegion((BRect)front->Bounds()));
			return B_CANCELED;
		}
		debug_printf("app_server: scanout failed %s, fd %d, id %u, stride %u\n",
			strerror(errno), gpu.fd, gpu.page.handle, gpu.page.stride);
		_ShutdownGPU();
		return B_ERROR;
	}
	if (!gpu.reported) {
		debug_printf("app_server: GPU scanout %ux%u, stride %u, resource %u\n",
			gpu.page.width, gpu.page.height, gpu.page.stride, gpu.page.handle);
		gpu.reported = true;
	}
	gpu.rejected = 0;
	fSubmitted = false;
	return B_OK;
}


void
Compositor::_InitGPU()
{
	fGPU = NULL;
	// The virtio render node is also published on 2D-only devices.
	int has3D = 0;
	int fd = open("/dev/gpu/virtio_gpu/0", O_RDWR);
	if (fd >= 0) {
		virtgpu_render_getparam request = { VIRTGPU_PARAM_3D_FEATURES,
			(addr_t)&has3D };
		if (ioctl(fd, VIRTGPU_RENDER_GETPARAM, &request, sizeof(request)) != 0)
			has3D = 0;
		close(fd);
	}
	if (has3D != 0 || access("/dev/gpu/radeon_hd/0", F_OK) == 0) {
		fGPU = new(std::nothrow) GPU;
		if (fGPU != NULL && !fGPU->Init())
			_ShutdownGPU();
	}
	if (fGPU == NULL)
		debug_printf("app_server: using CPU compositor\n");
}


void
Compositor::_ShutdownGPU()
{
	fSubmitted = false;
	_StopScanout();
	_RetireGPU();
	if (fGPU != NULL) {
		for (size_t i = 0; i < fGPU->pending.size(); i++) {
			const GPUSurface& surface = fGPU->pending[i].surface;
			FrameRequest request = { surface.port, surface.handle };
			request.Notify(B_CANCELED, system_time());
		}
	}
	delete fGPU;
	fGPU = NULL;
}


// An attachment is identified by its backing area, never a borrowed Window
// pointer. It can be withdrawn or resized before its acquire fence signals.
status_t
Compositor::CommitGPU(Window* window, BRect rect, team_id team,
	const GPUSurface& surface)
{
	BAutolock locker(fLock);
	WindowBufferHWInterface* source = window->BufferInterface();
	if (fGPU == NULL || fGlass != 0 || !source->Buffer().Frame().Contains(rect))
		return B_NOT_SUPPORTED;
	// see _DrawGPU()
	if (fDesktop->HWInterface()->Rotation() != 0)
		return B_NOT_SUPPORTED;
	// A surface that is accepted here and cancelled in _CollectGPU(),
	// because there is no texture for its window, is a frame the client
	// takes for one whose window went away: it shows nothing else in its
	// place, and a window larger than the screen was never updated.
	// Refused here, the client draws the frame into the window's buffer.
	if (!fGPU->CanBind(source))
		return B_NOT_SUPPORTED;

	BRect local = rect.OffsetByCopy(-source->Buffer().Frame().LeftTop());
	GPU::Pending pending = { surface, local, team, source->Buffer().Area() };
	fGPU->pending.push_back(pending);
	_ScheduleFrame();
	return B_OK;
}


bool
Compositor::_HasPendingGPU() const
{
	return fGPU != NULL && !fGPU->pending.empty();
}


void
Compositor::_CollectGPU()
{
	GPU& gpu = *fGPU;
	for (size_t i = 0; i < gpu.pending.size();) {
		const GPU::Pending& pending = gpu.pending[i];
		const GPUSurface& surface = pending.surface;
		WindowBufferHWInterface* source = NULL;
		for (Window* window = fDesktop->CurrentWindows().FirstWindow();
				window != NULL; window = window->NextWindow(fDesktop->CurrentWorkspace())) {
			if (!window->IsHidden() && window->BufferInterface() != NULL
				&& window->BufferInterface()->Buffer().Area() == pending.area) {
				source = window->BufferInterface();
				break;
			}
		}

		status_t status = B_CANCELED;
		BRect local = pending.local;
		GPU::Texture* texture = gpu.Bind(source, true);
		void* resource = NULL;
		if (texture != NULL && local.right < texture->width && local.bottom < texture->height) {
			status = gpu.import(texture->name, pending.team, surface.handle, surface.stride,
				surface.width, surface.height, (uint32)local.left, (uint32)local.top,
				fWakeSem, &resource);
		}
		if (status == B_WOULD_BLOCK) {
			i++;
			continue;
		}
		if (status == B_OK) {
			gpu.reading.push_back(resource);
			source->Import(local);
			texture->imported.Include(local);
			texture->edges.Exclude(local);
			texture->valid.Include(local);
			RequestFrame(surface.port, surface.handle,
				BRegion(local.OffsetByCopy(source->Buffer().Frame().LeftTop())));
		} else {
			FrameRequest request = { surface.port, surface.handle };
			request.Notify(status, system_time());
		}
		gpu.pending.erase(gpu.pending.begin() + i);
	}
}


void
Compositor::_RetireGPU()
{
	if (fGPU == NULL)
		return;
	for (size_t i = 0; i < fGPU->reading.size(); i++)
		fGPU->release(fGPU->reading[i]);
	fGPU->reading.clear();
}


bool
Compositor::_DrawGPU(const BRegion& damage)
{
	if (fGPU == NULL || fBandHasGlass)
		return false;
	// A frame drawn here goes to the display as it is: only
	// HWInterface::CopyToFront() turns the screen. Drawn here, a screen
	// turned by 180 degrees was shown the right way up, with the pointer
	// turned, and at 90 and 270 degrees the driver refused the frames,
	// which have the size of the turned screen, until this compositor was
	// shut down for good. While the screen is turned, the CPU composes.
	if (fDesktop->HWInterface()->Rotation() != 0)
		return false;
	if (damage.CountRects() == 0)
		return fScanning;
	for (size_t i = 0; i < fBandLayerCount; i++) {
		const Layer* layer = fLayers[i];
		if (layer->wobble != NULL || layer->tinted.CountRects() > 0)
			return false;
		const WindowBuffer& buffer = layer->window->BufferInterface()->Buffer();
		if (buffer.InitCheck() != B_OK || (layer->region.CountRects() > 0
			&& !buffer.Frame().Contains(layer->region.Frame()))) {
			return false;
		}
	}

	GPU& gpu = *fGPU;
	if (!gpu.Resize(fBandTarget->Width(), fBandTarget->Height())) {
		debug_printf("app_server: GLES surface failed, using CPU compositor\n");
		_ShutdownGPU();
		return false;
	}

	// Both pages are render targets. Redraw the damage missed by this
	// page, preserving only the pieces currently held by an updating view.
	BRegion keep(fPageBehind);
	BRegion bounds((BRect)gpu.mask->Bounds());
	keep.IntersectWith(&bounds);
	keep.Exclude(&damage);
	clipping_rect keepRect = keep.FrameInt();
	if (keep.CountRects() != 0) {
		// The Gallium copy addresses scanout memory directly. GL row zero
		// is the last row of that memory, including on a partial redraw.
		int32 last = gpu.mask->Height() - 1;
		int32 top = last - keepRect.bottom;
		keepRect.bottom = last - keepRect.top;
		keepRect.top = top;
	}
	gpu.page.ready = fWakeSem;
	gpu.fd = gpu.scanout(&gpu.page, keep.CountRects() != 0 ? &keepRect : NULL);
	if (gpu.fd < 0) {
		debug_printf("app_server: could not export GPU page\n");
		_ShutdownGPU();
		return false;
	}
	gpu.Prune(fDesktop);
	gpu.glEnable(GL_SCISSOR_TEST);
	gpu.glClearColor(fBandColor.red / 255.0f, fBandColor.green / 255.0f,
		fBandColor.blue / 255.0f, 1);
	for (int32 i = 0; i < fBandBackground->CountRects(); i++) {
		clipping_rect r = fBandBackground->RectAtInt(i);
		gpu.glScissor(r.left, r.top, r.right - r.left + 1, r.bottom - r.top + 1);
		gpu.glClear(GL_COLOR_BUFFER_BIT);
	}
	gpu.glDisable(GL_SCISSOR_TEST);

	for (size_t i = fBandLayerCount; i-- > 0;) {
		const Layer* layer = fLayers[i];
		Window* window = layer->window;
		WindowBufferHWInterface* source = window->BufferInterface();
		if (layer->shadow.CountRects() > 0
			&& !gpu.Shadow(layer->shadow, window->Shape())) {
			_DrawShadow(gpu.mask, window, layer->shadow, fShadowColumns, true);
			gpu.Draw(layer->shadow, 255, true);
		}
		gpu.Draw(layer->clear, layer->alpha, true, source);
		if (layer->edge.CountRects() > 0) {
			// CoverageFor can fail to allocate a corner. Never sample
			// uninitialized pixels from the scratch buffer in that case.
			const std::vector<WindowShape::Corner>& corners
				= window->Shape().Corners();
			for (size_t c = 0; c < corners.size(); c++) {
				if (WindowShape::CoverageFor(corners[c].radius) == NULL) {
					return false;
				}
			}
			GPU::Texture* entry = gpu.Bind(source);
			BRegion edge(layer->edge);
			if (entry != NULL && entry->imported.CountRects() != 0) {
				// Imported texels are already in native channel order. Don't
				// overwrite them with a CPU mask or draw them as BGRA. Only
				// the fringe needs per-pixel coverage.
				BRegion native(entry->imported);
				BPoint origin = source->Buffer().Frame().LeftTop();
				native.OffsetBy(origin.x, origin.y);
				native.IntersectWith(&edge);
				edge.Exclude(&native);
				gpu.DrawNativeEdges(native, window, layer->alpha);
			}
			if (entry != NULL && !source->Buffer().HasScreenLayout()) {
				BPoint origin = source->Buffer().Frame().LeftTop();
				BRegion missing(edge);
				missing.OffsetBy(-origin.x, -origin.y);
				if (entry->edges.CountRects() > 0 && entry->edgeAlpha == layer->alpha
					&& entry->edgeRevision == window->Shape().ShadowRevision()) {
					missing.Exclude(&entry->edges);
				} else {
					entry->valid.Exclude(&entry->edges);
					entry->edges.MakeEmpty();
				}
				if (missing.CountRects() != 0) {
					entry->edgeAlpha = layer->alpha;
					entry->edgeRevision = window->Shape().ShadowRevision();
					entry->edges.Include(&missing);
					missing.OffsetBy(origin.x, origin.y);
					_BlendEdges(gpu.mask, window, missing, layer->alpha, true);
					gpu.UploadMask(missing, origin);
				}
				gpu.Draw(edge, 255, true, NULL, &origin);
			} else {
				_BlendEdges(gpu.mask, window, edge, layer->alpha, true);
				gpu.Draw(edge, 255, true);
			}
		}
		gpu.Draw(layer->opaque, layer->alpha, false, source);
	}
	if (!fSnapshots.empty())
		_ReadGPU();
	HWInterface* hw = fDesktop->HWInterface();
	ServerCursorReference cursor = hw->CursorAndDragBitmap();
	if (cursor && hw->IsCursorVisible()
		&& damage.Intersects(cursor->Bounds().OffsetToCopy(
			hw->CursorPosition() - cursor->GetHotSpot()))) {
		gpu.Cursor(hw);
	}
	gpu.submit();
	fScanning = true;
	fSubmitted = true;
	fDesktop->HWInterface()->SetCursorCompositor(this);
	if (gpu.glGetError() != GL_NO_ERROR) {
		debug_printf("app_server: GLES frame failed, using CPU compositor\n");
		_ShutdownGPU();
		return false;
	}
	return true;
}
