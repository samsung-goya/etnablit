// SPDX-License-Identifier: GPL-2.0-or-later
#include "etnablit.h"

#include <cerrno>
#include <new>
#include <vector>

#include <unistd.h>

#include "device.h"
#include "emit.h"
#include "format.h"
#include "plan.h"

using namespace eb2d;

static constexpr int kTimeoutMs = 5000;

struct etnablit {
	Device device;
	etnablit_caps caps;
};

static int submit(etnablit *eb, const std::vector<Stream> &jobs, int in_fence,
		  int *out_fence_fd)
{
	int fence = -1, ret = 0;

	// The kernel runs the jobs of one context in order, so the first one waits
	// for all and the last one signals for all.
	for (size_t i = 0; i < jobs.size() && !ret; i++)
		ret = eb->device.submit(jobs[i], i ? -1 : in_fence,
					i + 1 == jobs.size() ? &fence : nullptr);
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

// All planes must be in one dma-buf.
static int import_buffer(etnablit *eb, const etnablit_buffer &b, uint32_t *handle)
{
	const Format *f = find_format(b.format);

	// A wrong description would make the GPU read or write past the end
	off_t size = lseek(b.fd[0], 0, SEEK_END);
	if (size < 0)
		return -errno;
	if ((uint64_t)size < b.offset[0] + (uint64_t)(b.height - 1) * b.pitch[0] +
				     b.width * f->bytes)
		return -EINVAL;
	return eb->device.import_fd(b.fd[0], handle);
}

// Same answer for can_compose and compose
static etnablit_verdict check(const etnablit_layer &l)
{
	etnablit_verdict v = check_layer(l);

	if (v != ETNABLIT_OK || !l.buffer)
		return v;
	// not implemented yet
	if (find_format(l.buffer->format)->yuv)
		return ETNABLIT_BAD_FORMAT;
	return is_unscaled(l) ? ETNABLIT_OK : ETNABLIT_BAD_SCALE;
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

bool etnablit_can_compose(struct etnablit *, const struct etnablit_frame *f,
			  enum etnablit_verdict *verdicts)
{
	bool ok = f->num_layers <= ETNABLIT_MAX_LAYERS && check_target(*f->target);

	for (uint32_t i = 0; i < f->num_layers; i++) {
		etnablit_verdict v = check(f->layers[i]);
		if (verdicts)
			verdicts[i] = v;
		ok &= v == ETNABLIT_OK;
	}
	return ok;
}

int etnablit_compose(struct etnablit *eb, const struct etnablit_frame *f, int *out_fence_fd)
{
	uint32_t target, handles[ETNABLIT_MAX_LAYERS] = {};

	if (out_fence_fd)
		*out_fence_fd = -1;
	if (!etnablit_can_compose(eb, f, nullptr))
		return -EINVAL;

	int ret = import_buffer(eb, *f->target, &target);
	int fence = -1;		// all acquire fences merged; -1 if there are none
	for (uint32_t i = 0; i < f->num_layers && !ret; i++) {
		const etnablit_layer &l = f->layers[i];

		if (l.buffer)
			ret = import_buffer(eb, *l.buffer, &handles[i]);
		if (ret || l.acquire_fence < 0)
			continue;
		int merged;
		ret = fence_merge(fence < 0 ? l.acquire_fence : fence, l.acquire_fence, &merged);
		if (fence >= 0)
			close(fence);
		fence = merged;
	}
	if (!ret)
		ret = submit(eb, emit_frame(*f, target, handles), fence, out_fence_fd);
	if (fence >= 0)
		close(fence);
	return ret;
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

	int ret = import_buffer(eb, *t, &handle);
	if (ret)
		return ret;

	std::vector<Stream> jobs(1);
	jobs[0].begin();
	emit_fill(jobs[0], {t, handle}, &r, 1, argb);
	jobs[0].end();
	return submit(eb, jobs, -1, out_fence_fd);
}

int etnablit_copy(struct etnablit *eb, const struct etnablit_buffer *t, int32_t x, int32_t y,
		  const struct etnablit_buffer *source, const struct etnablit_rect *rect,
		  int *out_fence_fd)
{
	uint32_t target_handle, source_handle;

	if (out_fence_fd)
		*out_fence_fd = -1;
	etnablit_rect r = {0, 0, (int32_t)source->width, (int32_t)source->height};
	if (rect)
		r = *rect;
	// checked first, so that the sums below cannot overflow
	if (r.left < 0 || r.top < 0 || r.right > (int32_t)kMaxSize ||
	    r.bottom > (int32_t)kMaxSize || r.left >= r.right || r.top >= r.bottom || x < 0 ||
	    y < 0 || x > (int32_t)kMaxSize || y > (int32_t)kMaxSize)
		return -EINVAL;

	etnablit_layer l = {};
	l.buffer = source;
	l.crop = {(float)r.left, (float)r.top, (float)r.right, (float)r.bottom};
	l.dst = {x, y, x + r.right - r.left, y + r.bottom - r.top};
	l.alpha = 255;
	if (!check_target(*t) || check(l) != ETNABLIT_OK ||
	    (uint32_t)l.dst.right > t->width || (uint32_t)l.dst.bottom > t->height)
		return -EINVAL;

	int ret = import_buffer(eb, *t, &target_handle);
	if (!ret)
		ret = import_buffer(eb, *source, &source_handle);
	if (ret)
		return ret;

	std::vector<Stream> jobs(1);
	jobs[0].begin();
	emit_layer(jobs[0], {t, target_handle}, l, source_handle, &l.dst, 1);
	jobs[0].end();
	return submit(eb, jobs, -1, out_fence_fd);
}
