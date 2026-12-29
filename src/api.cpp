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
	// Scaled layers pass through this. Jobs run in order, so one is enough.
	uint32_t scratch = 0;
	size_t scratch_size = 0;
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

// Imports a buffer's dma-bufs (one shared fd[0], or separate fds per YUV plane).
static int import_buffer(etnablit *eb, const etnablit_buffer &b, uint32_t handles[3])
{
	const Format *f = find_format(b.format);
	int fds[3] = {b.fd[0], b.fd[0], b.fd[0]};

	for (int p = 1; p < f->planes; p++)
		if (b.fd[p] > 0)
			fds[p] = b.fd[p];

	for (int p = 0; p < f->planes; p++) {
		bool dup = false;
		for (int q = 0; q < p; q++) {
			if (fds[p] == fds[q]) {
				handles[p] = handles[q];
				dup = true;
				break;
			}
		}
		if (dup)
			continue;
		// Check that this dma-buf covers every plane referencing it
		uint64_t need = plane_end(b, p);
		for (int q = p + 1; q < f->planes; q++)
			if (fds[q] == fds[p])
				need = std::max(need, plane_end(b, q));
		off_t size = lseek(fds[p], 0, SEEK_END);
		if (size < 0)
			return -errno;
		if ((uint64_t)size < need)
			return -EINVAL;
		int ret = eb->device.import_fd(fds[p], &handles[p]);
		if (ret)
			return ret;
	}
	for (int p = f->planes; p < 3; p++)
		handles[p] = handles[0];
	return 0;
}

static int import_single(etnablit *eb, const etnablit_buffer &b, uint32_t *handle)
{
	uint32_t h[3] = {};
	int ret = import_buffer(eb, b, h);
	*handle = h[0];
	return ret;
}

static int reserve_scratch(etnablit *eb, size_t size)
{
	uint32_t handle;

	if (size <= eb->scratch_size)
		return 0;
	int ret = eb->device.alloc(size, &handle);
	if (ret)
		return ret;
	// jobs that still use the old one keep it alive
	if (eb->scratch)
		eb->device.close_handle(eb->scratch);
	eb->scratch = handle;
	eb->scratch_size = size;
	return 0;
}

// Draws the prepared steps of a frame whose layers have been checked
static int draw_prepared(etnablit *eb, const etnablit_frame &f, const PreparedFrame &prep,
			 int in_fence, int *out_fence_fd)
{
	uint32_t target, layer_planes[ETNABLIT_MAX_LAYERS][3] = {};
	bool used[ETNABLIT_MAX_LAYERS] = {};

	for (const Step &s : prep.plan.steps)
		if (s.layer >= 0)
			used[s.layer] = true;

	int ret = import_single(eb, *f.target, &target);
	for (uint32_t i = 0; i < f.num_layers && !ret; i++)
		if (used[i] && f.layers[i].buffer)
			ret = import_buffer(eb, *f.layers[i].buffer, layer_planes[i]);
	if (!ret)
		ret = reserve_scratch(eb, prep.scratch_size);
	if (ret)
		return ret;
	const bool enhance_vr = eb->caps.features[1] & chipMinorFeatures0_ENHANCE_VR;
	const bool fast_scaler = eb->caps.features[0] & chipFeatures_FAST_SCALER;
	Handles handles = {target, nullptr, eb->scratch, enhance_vr, layer_planes, fast_scaler};
	return submit(eb, emit_prepared(f, prep, handles), in_fence, out_fence_fd);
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

	if (ok && f->straight_alpha) {
		const Format *t = find_format(f->target->format);
		ok = t->alpha && t->bytes == 4;
	}

	for (uint32_t i = 0; i < f->num_layers; i++) {
		etnablit_verdict v = check_layer(f->layers[i]);
		if (verdicts)
			verdicts[i] = v;
		ok &= v == ETNABLIT_OK;
	}
	return ok;
}

int etnablit_compose(struct etnablit *eb, const struct etnablit_frame *f, int *out_fence_fd)
{
	int fence = -1, ret = 0;	// all acquire fences merged; -1 if there are none
	bool own_fence = false;

	if (out_fence_fd)
		*out_fence_fd = -1;
	if (!etnablit_can_compose(eb, f, nullptr))
		return -EINVAL;

	for (uint32_t i = 0; i < f->num_layers && !ret; i++) {
		const int next = f->layers[i].acquire_fence;
		if (next < 0)
			continue;
		if (fence < 0) {
			fence = next;
			continue;
		}
		int merged;
		ret = fence_merge(fence, next, &merged);
		if (own_fence)
			close(fence);
		fence = merged;
		own_fence = true;
	}
	if (!ret) {
		const bool fast_scaler = eb->caps.features[0] & chipFeatures_FAST_SCALER;
		ret = draw_prepared(eb, *f, prepare_frame(*f, fast_scaler), fence, out_fence_fd);
	}
	if (own_fence)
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

	int ret = import_single(eb, *t, &handle);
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
	if (!check_target(*t) || check_layer(l) != ETNABLIT_OK ||
	    (uint32_t)l.dst.right > t->width || (uint32_t)l.dst.bottom > t->height)
		return -EINVAL;

	etnablit_frame frame = {};
	frame.target = t;
	frame.layers = &l;
	frame.num_layers = 1;
	frame.damage = &l.dst;
	frame.num_damage = 1;
	return draw_prepared(eb, frame, prepare_frame(frame), -1, out_fence_fd);
}

int etnablit_blit(struct etnablit *eb, const struct etnablit_buffer *t,
		  const struct etnablit_rect *dst_rect, const struct etnablit_buffer *source,
		  const struct etnablit_rect *src_rect, uint32_t transform, enum etnablit_yuv yuv,
		  bool dither, int *out_fence_fd)
{
	if (out_fence_fd)
		*out_fence_fd = -1;
	if (!check_target(*t))
		return -EINVAL;

	etnablit_rect sr = {0, 0, (int32_t)source->width, (int32_t)source->height};
	if (src_rect)
		sr = *src_rect;
	etnablit_rect dr = {0, 0, (int32_t)t->width, (int32_t)t->height};
	if (dst_rect)
		dr = *dst_rect;
	if (dr.left < 0 || dr.top < 0 || dr.left >= dr.right || dr.top >= dr.bottom ||
	    (uint32_t)dr.right > t->width || (uint32_t)dr.bottom > t->height)
		return -EINVAL;

	etnablit_layer l = {};
	l.buffer = source;
	l.crop = {(float)sr.left, (float)sr.top, (float)sr.right, (float)sr.bottom};
	l.dst = dr;
	l.transform = transform;
	l.yuv = yuv;
	l.alpha = 255;
	l.acquire_fence = -1;
	if (check_layer(l) != ETNABLIT_OK)
		return -EINVAL;

	etnablit_frame frame = {};
	frame.target = t;
	frame.layers = &l;
	frame.num_layers = 1;
	frame.dither = dither;
	frame.damage = &dr;
	frame.num_damage = 1;
	return draw_prepared(eb, frame, prepare_frame(frame), -1, out_fence_fd);
}
