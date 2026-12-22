// SPDX-License-Identifier: GPL-2.0-or-later
#include "scale.h"

#include <algorithm>
#include <cmath>
#include <utility>

#include <drm/drm_fourcc.h>

#include "format.h"
#include "plan.h"

namespace eb2d {

static constexpr double kOne = 65536;	// 1.0 in 16.16
static constexpr int kReach = kFilterTaps / 2;
// If a pass writes to a cache line that it also reads from, it can read garbage
static constexpr size_t kCacheLine = 64;

bool needs_filter(const etnablit_layer &l)
{
	return l.buffer && (find_format(l.buffer->format)->yuv || !is_unscaled(l));
}

void filter_kernel(uint32_t step, int16_t kernel[kFilterRows][kFilterTaps])
{
	// A triangle, made wider when the image shrinks so that no pixel is skipped
	const double reach = std::max(1.0, step / kOne);

	for (int r = 0; r < kFilterRows; r++) {
		double weight[kFilterTaps], total = 0;
		int sum = 0;

		for (int t = 0; t < kFilterTaps; t++) {
			double distance = t - kReach + 0.5 - r / 32.0;
			weight[t] = std::max(0.0, 1 - std::fabs(distance) / reach);
			total += weight[t];
		}
		for (int t = 0; t < kFilterTaps; t++) {
			kernel[r][t] = std::lround(weight[t] / total * kFilterOne);
			sum += kernel[r][t];
		}
		// must add up exactly, or plain areas would change colour
		kernel[r][kReach] += kFilterOne - sum;
	}
}

// One axis of the resampling
struct Axis {
	double start, step;	// source position of output pixel i: start + (i + 0.5) * step
	int32_t low, high;	// source pixels that may be used
	int32_t from, to;	// output pixels needed

	bool resampled() const { return step != 1 || start != std::floor(start); }
	double position(int32_t i) const { return start + (i + 0.5) * step; }
	// The source pixels that the filter reads
	int32_t first() const
	{
		return std::clamp((int32_t)std::floor(position(from)) - kReach - 1, low, high - 1);
	}
	int32_t last() const
	{
		return std::clamp((int32_t)std::floor(position(to - 1)) + kReach + 2, low + 1, high);
	}
};

static Axis make_axis(float left, float right, int32_t size)
{
	return {left, ((double)right - left) / size, (int32_t)std::floor(left),
		(int32_t)std::ceil(right), size, 0};
}

// The part of the layer that covers r, before the layer is flipped and rotated
static etnablit_rect upright(const etnablit_layer &l, const etnablit_rect &r)
{
	const etnablit_rect &d = l.dst;
	int32_t x0 = r.left - d.left, x1 = r.right - d.left, w = d.right - d.left;
	int32_t y0 = r.top - d.top, y1 = r.bottom - d.top, h = d.bottom - d.top;

	if (l.transform & ETNABLIT_ROT_90) {
		// right in the target is up in the source, down in the target is right
		std::swap(x0, y0);
		std::swap(x1, y1);
		std::swap(w, h);
		y0 = h - std::exchange(y1, h - y0);
	}
	if (l.transform & ETNABLIT_FLIP_X)
		x0 = w - std::exchange(x1, w - x0);
	if (l.transform & ETNABLIT_FLIP_Y)
		y0 = h - std::exchange(y1, h - y0);
	return {x0, y0, x1, y1};
}

static uint32_t fixed(double v)
{
	return std::lround(v * kOne);
}

Scaling plan_scaling(const etnablit_layer &l, const std::vector<etnablit_rect> &rects)
{
	int32_t w = l.dst.right - l.dst.left, h = l.dst.bottom - l.dst.top;
	if (l.transform & ETNABLIT_ROT_90)
		std::swap(w, h);

	Axis x = make_axis(l.crop.left, l.crop.right, w);
	Axis y = make_axis(l.crop.top, l.crop.bottom, h);
	for (const etnablit_rect &r : rects) {
		etnablit_rect u = upright(l, r);
		x.from = std::min(x.from, u.left);
		x.to = std::max(x.to, u.right);
		y.from = std::min(y.from, u.top);
		y.to = std::max(y.to, u.bottom);
	}

	Scaling s = {};
	const uint32_t format = find_format(l.buffer->format)->alpha ? DRM_FORMAT_ARGB8888
								     : DRM_FORMAT_XRGB8888;
	etnablit_buffer from = *l.buffer;
	// where the pixels of "from" lie in the layer's buffer
	int32_t left = 0, top = 0;
	etnablit_rect bounds = {x.low, y.low, x.high, y.high};

	auto add = [&](bool vertical) {
		const Axis &a = vertical ? y : x;
		Pass p = {};
		// The engine cuts positions down to 1/32 of a pixel; this rounds them
		uint32_t start = fixed(a.position(a.from) - (vertical ? top : left) + 1 / 64.0);
		etnablit_rect out = bounds;	// of the result, in its own pixels

		p.vertical = vertical;
		p.from = from;
		p.bounds = bounds;
		p.step = fixed(a.step);
		if (vertical) {
			// only the columns that are needed later
			int32_t c0 = x.resampled() ? x.first() : (int32_t)x.start + x.from;
			int32_t c1 = x.resampled() ? x.last() : (int32_t)x.start + x.to;
			if (!s.passes.empty())
				c0 = 0, c1 = bounds.right;
			p.x = fixed(c0 + 0.5);
			p.y = start;
			out = {0, 0, c1 - c0, a.to - a.from};
			left += c0;
		} else {
			int32_t r0 = y.resampled() ? y.first() : (int32_t)y.start + y.from;
			int32_t r1 = y.resampled() ? y.last() : (int32_t)y.start + y.to;
			if (!s.passes.empty())
				r0 = 0, r1 = bounds.bottom;
			p.x = start;
			p.y = fixed(r0 + 0.5);
			out = {0, 0, a.to - a.from, r1 - r0};
			top += r0;
		}
		p.to = {};
		p.to.width = out.right;
		p.to.height = out.bottom;
		p.to.format = format;
		p.to.offset[0] = s.scratch;
		p.to.pitch[0] = (out.right * 4 + kPitchAlign - 1) & ~(kPitchAlign - 1);
		s.scratch += (size_t)p.to.pitch[0] * out.bottom;
		s.scratch = (s.scratch + kCacheLine - 1) & ~(kCacheLine - 1);
		s.passes.push_back(p);
		from = p.to;
		bounds = out;
	};

	if (x.resampled() && y.resampled()) {
		// whichever order makes the smaller image in between
		bool vertical_first = (int64_t)(x.last() - x.first()) * (y.to - y.from) <=
				      (int64_t)(y.last() - y.first()) * (x.to - x.from);
		add(vertical_first);
		add(!vertical_first);
	} else {
		add(y.resampled());
	}

	// The scratch image holds only the needed part, so the crop can reach outside it
	s.result = l;
	s.result.buffer = nullptr;
	s.result.crop = {(float)-x.from, (float)-y.from, (float)(w - x.from), (float)(h - y.from)};
	return s;
}

} // namespace eb2d
