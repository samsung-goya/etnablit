// SPDX-License-Identifier: GPL-2.0-or-later
#include "etnablit.h"

#include <cerrno>
#include <new>

#include <unistd.h>

#include "device.h"
#include "emit.h"
#include "format.h"

using namespace eb2d;

static constexpr int kTimeoutMs = 5000;

struct etnablit {
	Device device;
	etnablit_caps caps;
};

static int finish(etnablit *eb, Stream &s, int *out_fence_fd)
{
	int fence;
	int ret = eb->device.submit(s, -1, &fence);

	eb->device.age_imports();
	if (ret)
		return ret;
	if (out_fence_fd) {
		*out_fence_fd = fence;
		return 0;
	}
	ret = fence_wait(fence, kTimeoutMs);
	close(fence);
	return ret;
}

int etnablit_open(const char *render_node, struct etnablit **out)
{
	*out = nullptr;
	etnablit *eb = new (std::nothrow) etnablit();
	if (!eb)
		return -ENOMEM;

	int ret = eb->device.open(render_node);
	const Features &f = eb->device.features();
	// older 2D engines work differently
	if (!ret && !(f.bits[1] & chipMinorFeatures0_2DPE20))
		ret = -ENODEV;
	if (ret) {
		delete eb;
		return ret;
	}

	eb->caps.model = f.model;
	eb->caps.revision = f.revision;
	for (int i = 0; i < 6; i++)
		eb->caps.features[i] = f.bits[i];
	eb->caps.max_size = kMaxSize;
	eb->caps.pitch_align = kPitchAlign;
	*out = eb;
	return 0;
}

void etnablit_close(struct etnablit *eb)
{
	delete eb;
}

const struct etnablit_caps *etnablit_get_caps(const struct etnablit *eb)
{
	return &eb->caps;
}

int etnablit_fill(struct etnablit *eb, const struct etnablit_buffer *t,
		  const struct etnablit_rect *rect, uint32_t argb, int *out_fence_fd)
{
	uint32_t handle;

	if (out_fence_fd)
		*out_fence_fd = -1;
	if (!check_target(*t))
		return -EINVAL;

	etnablit_rect r = {0, 0, (int32_t)t->width, (int32_t)t->height};
	if (rect)
		r = *rect;
	if (r.left < 0 || r.top < 0 || r.left >= r.right || r.top >= r.bottom ||
	    (uint32_t)r.right > t->width || (uint32_t)r.bottom > t->height)
		return -EINVAL;

	int ret = eb->device.import_fd(t->fd[0], &handle);
	if (ret)
		return ret;

	Stream s;
	s.begin();
	emit_fill(s, {t, handle}, &r, 1, argb);
	s.end();
	return finish(eb, s, out_fence_fd);
}
