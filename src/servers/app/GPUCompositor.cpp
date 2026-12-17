// SPDX-License-Identifier: MIT

#include "Compositor.h"

#include <dlfcn.h>
#include <map>
#include <new>
#include <string.h>
#include <unistd.h>

#include <Autolock.h>
#include <SurfaceProtocol.h>

#include <EGL/egl.h>
#include <GLES3/gl3.h>

#include "Desktop.h"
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
	F(glDeleteTextures) F(glUniform1i) F(glUniform2f) F(glUniform4f) F(glGenTextures) F(glBindTexture) \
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
	};

	typedef std::map<area_id, Texture> TextureMap;

	void Prune(Desktop* desktop);
	Texture* Bind(WindowBufferHWInterface* source, bool importing = false);
	void Draw(const BRegion& region, uint8 alpha, bool useAlpha,
		WindowBufferHWInterface* source = NULL);
	void Read(RenderingBuffer* target, const BRegion& damage);

	typedef bool (*Import)(unsigned, int, unsigned, unsigned, unsigned,
		unsigned, unsigned, unsigned);
	void* vendor;
	Import import;
	void* library;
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
	MallocBuffer* mask;
	bool reported;

	#define DECLARE(name) __typeof__(&::name) name;
	EGL_FUNCTIONS(DECLARE)
	GL_FUNCTIONS(DECLARE)
	#undef DECLARE
};


Compositor::GPU::GPU()
	:
	vendor(NULL),
	import(NULL),
	library(NULL),
	display(EGL_NO_DISPLAY),
	context(EGL_NO_CONTEXT),
	surface(EGL_NO_SURFACE),
	cachedPixels(0),
	mask(NULL),
	reported(false)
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
	if (library != NULL)
		dlclose(library);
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
	library = dlopen("libEGL.so.1", RTLD_NOW | RTLD_LOCAL);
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
		"uniform vec4 rect;\n"
		"void main() {\n"
		"  vec2 p = vec2(gl_VertexID & 1, gl_VertexID >> 1);\n"
		"  gl_Position = vec4(rect.xy + p * rect.zw, 0., 1.);\n"
		"}\n");
	Attach(GL_FRAGMENT_SHADER,
		"#version 300 es\n"
		"precision highp float;\n"
		"uniform highp sampler2D pixels;\n"
		"uniform vec2 origin;\n"
		"uniform vec2 alpha;\n"
		"uniform bool nativeColor;\n"
		"out vec4 color;\n"
		"void main() {\n"
		"  vec4 c = texelFetch(pixels, ivec2(gl_FragCoord.xy - origin), 0);\n"
		"  color = vec4(nativeColor ? c.bgr : c.rgb, alpha.x + alpha.y * c.a);\n"
		"}\n");
	glLinkProgram(program);
	GLint linked = 0;
	glGetProgramiv(program, GL_LINK_STATUS, &linked);
	if (!linked)
		return false;
	glUseProgram(program);
	originLocation = glGetUniformLocation(program, "origin");
	rectLocation = glGetUniformLocation(program, "rect");
	alphaLocation = glGetUniformLocation(program, "alpha");
	nativeLocation = glGetUniformLocation(program, "nativeColor");
	glDisable(GL_DITHER);
	glBlendFuncSeparate(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_ONE,
		GL_ONE_MINUS_SRC_ALPHA);
	vendor = dlopen("/boot/system/add-ons/opengl/egl_vendor.d/libEGL_mesa.so.0",
		RTLD_NOW | RTLD_LOCAL);
	if (vendor != NULL)
		import = (Import)dlsym(vendor, "renkuImportSurface");
	debug_printf("app_server: GLES compositor renderer %s%s\n", renderer,
		import != NULL ? " with GPU import" : "");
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


Compositor::GPU::Texture*
Compositor::GPU::Bind(WindowBufferHWInterface* source, bool importing)
{
	// Direct windows only cache explicitly committed GPU pixels.
	// Coverage masks always use the screen-sized scratch texture.
	if (source == NULL)
		return NULL;

	const WindowBuffer& buffer = source->Buffer();
	int32 width = buffer.Frame().IntegerWidth() + 1;
	int32 height = buffer.Frame().IntegerHeight() + 1;
	if (width > (int32)mask->Width() || height > (int32)mask->Height())
		return NULL;

	// Cap retained texture storage at 64 MiB, in addition to the scratch
	// texture. Larger working sets can still be drawn a region at a time.
	const uint32 kMaxPixels = 64 * 1024 * 1024 / 4;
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
		source->GetImported(entry.imported);
		entry.valid = entry.imported;
	}
	return &entry;
}


void
Compositor::GPU::Draw(const BRegion& region, uint8 alpha, bool useAlpha,
	WindowBufferHWInterface* source)
{
	if (region.CountRects() == 0)
		return;

	Texture* cached = Bind(source);
	if (cached == NULL)
		glBindTexture(GL_TEXTURE_2D, texture);

	// Validity is in window coordinates. A move changes only the origin,
	// and drawing a previously occluded part uploads just the missing texels.
	BPoint origin = cached != NULL ? source->Buffer().Frame().LeftTop()
		: BPoint(0, 0);
	glUniform2f(originLocation, origin.x, origin.y);
	BRegion upload(region);
	if (cached != NULL) {
		upload.OffsetBy(-origin.x, -origin.y);
		upload.Exclude(&cached->valid);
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
		for (int32 i = 0; i < part.CountRects(); i++) {
			clipping_rect r = part.RectAtInt(i);
			int32 width = r.right - r.left + 1;
			int32 height = r.bottom - r.top + 1;
			glUniform4f(rectLocation, sx * r.left - 1, sy * r.top - 1,
				sx * width, sy * height);
			glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
		}
	}
}


void
Compositor::GPU::Read(RenderingBuffer* target, const BRegion& damage)
{
	// glReadPixels to client memory waits for the GPU writes. Don't copy
	// the bounding box: holes can contain held updates or a CPU-only frame.
	glPixelStorei(GL_PACK_ROW_LENGTH, target->BytesPerRow() / 4);
	for (int32 i = 0; i < damage.CountRects(); i++) {
		clipping_rect r = damage.RectAtInt(i);
		uint8* bits = (uint8*)target->Bits() + (size_t)r.top
			* target->BytesPerRow() + r.left * 4;
		glReadPixels(r.left, r.top, r.right - r.left + 1,
			r.bottom - r.top + 1, GL_RGBA, GL_UNSIGNED_BYTE, bits);
	}
}


void
Compositor::_InitGPU()
{
	fGPU = NULL;
	if (access("/dev/gpu/virtio_gpu/0", F_OK) == 0
		|| access("/dev/gpu/radeon_hd/0", F_OK) == 0) {
		fGPU = new(std::nothrow) GPU;
		if (fGPU != NULL && !fGPU->Init())
			_ShutdownGPU();
	}
	if (fGPU == NULL)
		debug_printf("app_server: using CPU compositor\n");
	else if (fGPU->import != NULL) {
		fGPU->eglMakeCurrent(fGPU->display, EGL_NO_SURFACE, EGL_NO_SURFACE,
			EGL_NO_CONTEXT);
	}
}


void
Compositor::_ShutdownGPU()
{
	delete fGPU;
	fGPU = NULL;
}


// The compositor lock serializes access to the shared EGL context. A
// successful import has fenced the GPU copy before returning to the client.
status_t
Compositor::CommitGPU(Window* window, BRect rect, team_id team,
	const GPUSurface& surface)
{
	BAutolock locker(fLock);
	WindowBufferHWInterface* source = window->BufferInterface();
	if (fGPU == NULL || fGPU->import == NULL || fGlass != 0
		|| !source->Buffer().Frame().Contains(rect)) {
		return B_NOT_SUPPORTED;
	}

	GPU& gpu = *fGPU;
	if (!gpu.eglMakeCurrent(gpu.display, gpu.surface, gpu.surface, gpu.context))
		return B_NO_INIT;
	GPU::Texture* texture = gpu.Bind(source, true);
	BRect local = rect.OffsetByCopy(-source->Buffer().Frame().LeftTop());
	bool copied = texture != NULL && gpu.import(texture->name, team,
		surface.handle, surface.stride, surface.width, surface.height,
		(uint32)local.left, (uint32)local.top);
	gpu.eglMakeCurrent(gpu.display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
	if (texture == NULL)
		return B_NO_MEMORY;
	if (!copied)
		return B_ERROR;
	source->Import(local);
	texture->imported.Include(local);
	texture->valid.Include(local);
	RequestFrame(surface.port, surface.handle, BRegion(rect));
	return B_OK;
}


bool
Compositor::_DrawGPU(const BRegion& damage)
{
	if (fGPU == NULL || fBandHasGlass || damage.CountRects() == 0)
		return false;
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
	if (gpu.import == NULL && find_thread(NULL) != fThread)
		return false;
	if (gpu.import != NULL
		&& !gpu.eglMakeCurrent(gpu.display, gpu.surface, gpu.surface, gpu.context))
		return false;
	if (!gpu.Resize(fBandTarget->Width(), fBandTarget->Height())) {
		debug_printf("app_server: GLES surface failed, using CPU compositor\n");
		_ShutdownGPU();
		return false;
	}

	gpu.Prune(fDesktop);
	gpu.glEnable(GL_SCISSOR_TEST);
	gpu.glClearColor(fBandColor.blue / 255.0f, fBandColor.green / 255.0f,
		fBandColor.red / 255.0f, 1);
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
		if (layer->shadow.CountRects() > 0) {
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
					if (gpu.import != NULL)
						gpu.eglMakeCurrent(gpu.display, EGL_NO_SURFACE,
							EGL_NO_SURFACE, EGL_NO_CONTEXT);
					return false;
				}
			}
			_BlendEdges(gpu.mask, window, layer->edge, layer->alpha, true);
			gpu.Draw(layer->edge, 255, true);
		}
		gpu.Draw(layer->opaque, layer->alpha, false, source);
	}
	gpu.Read(fBandTarget, damage);
	if (gpu.glGetError() != GL_NO_ERROR) {
		debug_printf("app_server: GLES frame failed, using CPU compositor\n");
		_ShutdownGPU();
		return false;
	}
	if (gpu.import != NULL)
		gpu.eglMakeCurrent(gpu.display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
	if (!gpu.reported) {
		debug_printf("app_server: first GLES frame completed\n");
		gpu.reported = true;
	}
	return true;
}
