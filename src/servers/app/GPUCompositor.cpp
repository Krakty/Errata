// SPDX-License-Identifier: MIT

#include "Compositor.h"

#include <dlfcn.h>
#include <new>
#include <string.h>
#include <unistd.h>

#include <EGL/egl.h>
#include <GLES3/gl3.h>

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
	F(glUniform2f) F(glUniform4f) F(glGenTextures) F(glBindTexture) \
	F(glTexParameteri) F(glTexImage2D) F(glTexSubImage2D) F(glPixelStorei) \
	F(glViewport) F(glEnable) F(glDisable) F(glBlendFuncSeparate) \
	F(glScissor) F(glClearColor) F(glClear) F(glDrawArrays) F(glReadPixels)


struct Compositor::GPU {
	GPU();
	~GPU();

	bool Init();
	bool Resize(uint32 width, uint32 height);
	void Attach(GLenum type, const char* source);
	void Draw(const RenderingBuffer& buffer, const BRegion& region,
		uint8 alpha, bool useAlpha);
	void Read(RenderingBuffer* target, const BRegion& damage);

	void* library;
	EGLDisplay display;
	EGLConfig config;
	EGLContext context;
	EGLSurface surface;
	GLuint program;
	GLuint texture;
	GLint rectLocation;
	GLint alphaLocation;
	MallocBuffer* mask;
	bool reported;

	#define DECLARE(name) __typeof__(&::name) name;
	EGL_FUNCTIONS(DECLARE)
	GL_FUNCTIONS(DECLARE)
	#undef DECLARE
};


Compositor::GPU::GPU()
	:
	library(NULL),
	display(EGL_NO_DISPLAY),
	context(EGL_NO_CONTEXT),
	surface(EGL_NO_SURFACE),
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
		"uniform vec2 alpha;\n"
		"out vec4 color;\n"
		"void main() {\n"
		"  vec4 c = texelFetch(pixels, ivec2(gl_FragCoord.xy), 0);\n"
		"  color = vec4(c.rgb, alpha.x + alpha.y * c.a);\n"
		"}\n");
	glLinkProgram(program);
	GLint linked = 0;
	glGetProgramiv(program, GL_LINK_STATUS, &linked);
	if (!linked)
		return false;
	glUseProgram(program);
	rectLocation = glGetUniformLocation(program, "rect");
	alphaLocation = glGetUniformLocation(program, "alpha");
	glDisable(GL_DITHER);
	glBlendFuncSeparate(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_ONE,
		GL_ONE_MINUS_SRC_ALPHA);
	debug_printf("app_server: GLES compositor renderer %s\n", renderer);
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
	} else
		eglDestroySurface(display, surface);
	surface = next;
	glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, width, height, 0, GL_RGBA,
		GL_UNSIGNED_BYTE, NULL);
	glViewport(0, 0, width, height);
	return glGetError() == GL_NO_ERROR;
}


void
Compositor::GPU::Draw(const RenderingBuffer& buffer, const BRegion& region,
	uint8 alpha, bool useAlpha)
{
	if (region.CountRects() == 0)
		return;

	float opacity = alpha / 255.0f;
	glUniform2f(alphaLocation, useAlpha ? 0 : opacity, useAlpha ? opacity : 0);
	if (useAlpha || alpha < 255)
		glEnable(GL_BLEND);
	else
		glDisable(GL_BLEND);

	const float sx = 2.0f / mask->Width();
	const float sy = 2.0f / mask->Height();
	glPixelStorei(GL_UNPACK_ROW_LENGTH, buffer.BytesPerRow() / 4);
	for (int32 i = 0; i < region.CountRects(); i++) {
		clipping_rect r = region.RectAtInt(i);
		int32 width = r.right - r.left + 1;
		int32 height = r.bottom - r.top + 1;
		const uint8* pixels = (const uint8*)buffer.Bits()
			+ (intptr_t)r.top * buffer.BytesPerRow() + (intptr_t)r.left * 4;
		glTexSubImage2D(GL_TEXTURE_2D, 0, r.left, r.top, width, height,
			GL_RGBA, GL_UNSIGNED_BYTE, pixels);
		glUniform4f(rectLocation, sx * r.left - 1, sy * r.top - 1,
			sx * width, sy * height);
		glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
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
}


void
Compositor::_ShutdownGPU()
{
	delete fGPU;
	fGPU = NULL;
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
	if (!gpu.Resize(fBandTarget->Width(), fBandTarget->Height())) {
		debug_printf("app_server: GLES surface failed, using CPU compositor\n");
		_ShutdownGPU();
		return false;
	}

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
		const WindowBuffer& buffer = window->BufferInterface()->Buffer();
		if (layer->shadow.CountRects() > 0) {
			_DrawShadow(gpu.mask, window, layer->shadow, fShadowColumns, true);
			gpu.Draw(*gpu.mask, layer->shadow, 255, true);
		}
		gpu.Draw(buffer, layer->clear, layer->alpha, true);
		if (layer->edge.CountRects() > 0) {
			// CoverageFor can fail to allocate a corner. Never sample
			// uninitialized pixels from the scratch buffer in that case.
			const std::vector<WindowShape::Corner>& corners
				= window->Shape().Corners();
			for (size_t c = 0; c < corners.size(); c++) {
				if (WindowShape::CoverageFor(corners[c].radius) == NULL)
					return false;
			}
			_BlendEdges(gpu.mask, window, layer->edge, layer->alpha, true);
			gpu.Draw(*gpu.mask, layer->edge, 255, true);
		}
		gpu.Draw(buffer, layer->opaque, layer->alpha, false);
	}
	gpu.Read(fBandTarget, damage);
	if (gpu.glGetError() != GL_NO_ERROR) {
		debug_printf("app_server: GLES frame failed, using CPU compositor\n");
		_ShutdownGPU();
		return false;
	}
	if (!gpu.reported) {
		debug_printf("app_server: first GLES frame completed\n");
		gpu.reported = true;
	}
	return true;
}
