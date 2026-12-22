// SPDX-License-Identifier: GPL-2.0-or-later
// Draws the same frames with OpenGL ES, to compare with. RGB layers without
// transforms only. Functions return 0 or -errno.
#pragma once

#include <vector>

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES2/gl2.h>
#include <GLES2/gl2ext.h>

#include "etnablit.h"

class Gles {
public:
	// native: copy each layer into the GPU's own texture layout on first use. This is
	// the best case for OpenGL ES, but later changes to the layers are not seen.
	int open(bool native);
	// Like etnablit_compose()
	int compose(const etnablit_frame *frame, int *out_fence_fd);
	const char *renderer() const { return (const char *)glGetString(GL_RENDERER); }

private:
	struct Image {
		int fd;
		GLuint texture, framebuffer;
	};
	struct Program {
		GLuint id;
		GLint dst, crop, color;
	};

	Image *image(const etnablit_buffer &b, bool is_layer);
	int build(const char *fragment, Program *p);
	int wait(int fence);

	bool native_ = false;
	EGLDisplay dpy_ = EGL_NO_DISPLAY;
	std::vector<Image> images_;
	Program textured_ = {}, solid_ = {};
	PFNEGLCREATEIMAGEKHRPROC create_image_ = nullptr;
	PFNEGLCREATESYNCKHRPROC create_sync_ = nullptr;
	PFNEGLDESTROYSYNCKHRPROC destroy_sync_ = nullptr;
	PFNEGLWAITSYNCKHRPROC wait_sync_ = nullptr;
	PFNEGLDUPNATIVEFENCEFDANDROIDPROC dup_fence_ = nullptr;
	PFNGLEGLIMAGETARGETTEXTURE2DOESPROC image_to_texture_ = nullptr;
};
