// SPDX-License-Identifier: GPL-2.0-or-later
#include "gles.h"

#include <cerrno>
#include <cstdio>

#include <drm/drm_fourcc.h>
#include <fcntl.h>
#include <unistd.h>

#include "device.h"

static const char kVertex[] = R"(
attribute vec2 corner;
uniform vec4 dst, crop;
varying vec2 uv;
void main() {
	uv = mix(crop.xy, crop.zw, corner);
	gl_Position = vec4(mix(dst.xy, dst.zw, corner) * 2.0 - 1.0, 0.0, 1.0);
}
)";
static const char kTextured[] = R"(
precision mediump float;
uniform sampler2D image;
uniform vec4 color;
varying vec2 uv;
void main() { gl_FragColor = texture2D(image, uv) * color; }
)";
static const char kSolid[] = R"(
precision mediump float;
uniform vec4 color;
void main() { gl_FragColor = color; }
)";

int Gles::build(const char *fragment, Program *p)
{
	p->id = glCreateProgram();
	const char *sources[] = {kVertex, fragment};
	for (int i = 0; i < 2; i++) {
		GLuint s = glCreateShader(i ? GL_FRAGMENT_SHADER : GL_VERTEX_SHADER);
		glShaderSource(s, 1, &sources[i], nullptr);
		glCompileShader(s);
		glAttachShader(p->id, s);
	}
	glBindAttribLocation(p->id, 0, "corner");
	glLinkProgram(p->id);
	GLint ok;
	glGetProgramiv(p->id, GL_LINK_STATUS, &ok);
	p->dst = glGetUniformLocation(p->id, "dst");
	p->crop = glGetUniformLocation(p->id, "crop");
	p->color = glGetUniformLocation(p->id, "color");
	return ok ? 0 : -EINVAL;
}

int Gles::open(bool native)
{
	native_ = native;
	dpy_ = eglGetPlatformDisplay(EGL_PLATFORM_SURFACELESS_MESA, EGL_DEFAULT_DISPLAY, nullptr);
	if (!eglInitialize(dpy_, nullptr, nullptr) || !eglBindAPI(EGL_OPENGL_ES_API))
		return -ENODEV;
	const EGLint attribs[] = {EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE};
	EGLContext ctx = eglCreateContext(dpy_, EGL_NO_CONFIG_KHR, EGL_NO_CONTEXT, attribs);
	if (!ctx || !eglMakeCurrent(dpy_, EGL_NO_SURFACE, EGL_NO_SURFACE, ctx))
		return -ENODEV;

	create_image_ = (PFNEGLCREATEIMAGEKHRPROC)eglGetProcAddress("eglCreateImageKHR");
	create_sync_ = (PFNEGLCREATESYNCKHRPROC)eglGetProcAddress("eglCreateSyncKHR");
	destroy_sync_ = (PFNEGLDESTROYSYNCKHRPROC)eglGetProcAddress("eglDestroySyncKHR");
	wait_sync_ = (PFNEGLWAITSYNCKHRPROC)eglGetProcAddress("eglWaitSyncKHR");
	dup_fence_ = (PFNEGLDUPNATIVEFENCEFDANDROIDPROC)
		eglGetProcAddress("eglDupNativeFenceFDANDROID");
	image_to_texture_ = (PFNGLEGLIMAGETARGETTEXTURE2DOESPROC)
		eglGetProcAddress("glEGLImageTargetTexture2DOES");
	if (!create_image_ || !create_sync_ || !destroy_sync_ || !wait_sync_ || !dup_fence_ ||
	    !image_to_texture_)
		return -EOPNOTSUPP;

	if (build(kTextured, &textured_) || build(kSolid, &solid_))
		return -EINVAL;
	static const float corners[] = {0, 0, 1, 0, 0, 1, 1, 1};
	GLuint vbo;
	glGenBuffers(1, &vbo);
	glBindBuffer(GL_ARRAY_BUFFER, vbo);
	glBufferData(GL_ARRAY_BUFFER, sizeof(corners), corners, GL_STATIC_DRAW);
	glEnableVertexAttribArray(0);
	glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, nullptr);
	return 0;
}

static GLuint new_texture()
{
	GLuint t;
	glGenTextures(1, &t);
	glBindTexture(GL_TEXTURE_2D, t);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
	return t;
}

Gles::Image *Gles::image(const etnablit_buffer &b, bool is_layer)
{
	for (Image &i : images_)
		if (i.fd == b.fd[0])
			return &i;

	const EGLint attribs[] = {
		EGL_WIDTH, (EGLint)b.width, EGL_HEIGHT, (EGLint)b.height,
		EGL_LINUX_DRM_FOURCC_EXT, (EGLint)b.format,
		EGL_DMA_BUF_PLANE0_FD_EXT, b.fd[0],
		EGL_DMA_BUF_PLANE0_OFFSET_EXT, (EGLint)b.offset[0],
		EGL_DMA_BUF_PLANE0_PITCH_EXT, (EGLint)b.pitch[0], EGL_NONE};
	EGLImageKHR egl = create_image_(dpy_, EGL_NO_CONTEXT, EGL_LINUX_DMA_BUF_EXT, nullptr,
					attribs);
	if (!egl)
		return nullptr;

	Image i = {b.fd[0], new_texture(), 0};
	image_to_texture_(GL_TEXTURE_2D, egl);
	if (native_ && is_layer) {
		GLint bound;
		GLuint framebuffer, linear = i.texture;
		glGetIntegerv(GL_FRAMEBUFFER_BINDING, &bound);
		glGenFramebuffers(1, &framebuffer);
		glBindFramebuffer(GL_FRAMEBUFFER, framebuffer);
		glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D,
				       linear, 0);
		i.texture = new_texture();
		glCopyTexImage2D(GL_TEXTURE_2D, 0,
				 b.format == DRM_FORMAT_XRGB8888 ? GL_RGB : GL_RGBA, 0, 0,
				 b.width, b.height, 0);
		glBindFramebuffer(GL_FRAMEBUFFER, bound);
		glDeleteFramebuffers(1, &framebuffer);
		glDeleteTextures(1, &linear);
	}
	images_.push_back(i);
	return &images_.back();
}

int Gles::wait(int fence)
{
	if (fence < 0)
		return 0;
	// EGL takes over the file descriptor
	const EGLint attribs[] = {EGL_SYNC_NATIVE_FENCE_FD_ANDROID,
				  fcntl(fence, F_DUPFD_CLOEXEC, 0), EGL_NONE};
	EGLSyncKHR sync = create_sync_(dpy_, EGL_SYNC_NATIVE_FENCE_ANDROID, attribs);
	if (!sync)
		return -EINVAL;
	wait_sync_(dpy_, sync, 0);
	destroy_sync_(dpy_, sync);
	return 0;
}

int Gles::compose(const etnablit_frame *f, int *out_fence_fd)
{
	const float w = f->target->width, h = f->target->height;
	Image *target = image(*f->target, false);
	if (!target)
		return -EINVAL;
	if (!target->framebuffer) {
		glGenFramebuffers(1, &target->framebuffer);
		glBindFramebuffer(GL_FRAMEBUFFER, target->framebuffer);
		glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D,
				       target->texture, 0);
		if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE)
			return -EINVAL;
	}
	glBindFramebuffer(GL_FRAMEBUFFER, target->framebuffer);
	glViewport(0, 0, w, h);
	auto channel = [](uint32_t argb, int shift) { return (argb >> shift & 255) / 255.f; };
	glClearColor(channel(f->background, 16), channel(f->background, 8),
		     channel(f->background, 0), channel(f->background, 24));
	glClear(GL_COLOR_BUFFER_BIT);

	for (uint32_t n = 0; n < f->num_layers; n++) {
		const etnablit_layer &l = f->layers[n];
		if (l.transform || l.blend == ETNABLIT_BLEND_COVERAGE)
			return -EOPNOTSUPP;
		int ret = wait(l.acquire_fence);
		if (ret)
			return ret;

		const Program &p = l.buffer ? textured_ : solid_;
		const float a = l.alpha / 255.f;
		glUseProgram(p.id);
		if (l.buffer) {
			Image *i = image(*l.buffer, true);
			if (!i)
				return -EINVAL;
			const float bw = l.buffer->width, bh = l.buffer->height;
			glBindTexture(GL_TEXTURE_2D, i->texture);
			glUniform4f(p.crop, l.crop.left / bw, l.crop.top / bh, l.crop.right / bw,
				    l.crop.bottom / bh);
			glUniform4f(p.color, a, a, a, a);
		} else {
			glUniform4f(p.color, channel(l.color, 16) * a, channel(l.color, 8) * a,
				    channel(l.color, 0) * a, channel(l.color, 24) * a);
		}
		glUniform4f(p.dst, l.dst.left / w, l.dst.top / h, l.dst.right / w,
			    l.dst.bottom / h);
		if (l.blend == ETNABLIT_BLEND_NONE && l.alpha == 255) {
			glDisable(GL_BLEND);
		} else {
			glEnable(GL_BLEND);
			glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
		}
		glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
	}

	EGLSyncKHR sync = create_sync_(dpy_, EGL_SYNC_NATIVE_FENCE_ANDROID, nullptr);
	glFlush();
	int fd = sync ? dup_fence_(dpy_, sync) : -1;
	if (sync)
		destroy_sync_(dpy_, sync);
	if (fd < 0 || glGetError())
		return -EIO;
	if (out_fence_fd) {
		*out_fence_fd = fd;
		return 0;
	}
	int ret = eb2d::fence_wait(fd, 5000);
	close(fd);
	return ret;
}
