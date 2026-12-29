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

int filter_taps(uint32_t step)
{
	if (step <= (1u << 16))
		return 3;
	if (step <= (2u << 16))
		return 5;
	if (step <= (3u << 16))
		return 7;
	return 9;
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

static uint32_t fixed(double v)
{
	return std::lround(v * kOne);
}

// One axis of an image that still has to be resampled, or already is
struct Axis {
	double start, step;	// source position of output pixel i: start + (i + 0.5) * step
	int32_t low, high;	// source pixels that may be used
	int32_t from, to;	// output pixels needed

	bool resampled() const { return step != 1 || start != std::floor(start); }
	double position(int32_t i) const { return start + (i + 0.5) * step; }
	// The engine cuts positions down to 1/32 of a pixel; this rounds them
	uint32_t sample(int32_t i) const { return fixed(position(i) + 1 / 64.0); }

	// The source pixels that are read
	int32_t first() const
	{
		if (!resampled())
			return (int32_t)start + from;
		int32_t reach = std::max(kReach, (int32_t)std::ceil(step * 0.5));
		return std::clamp((int32_t)std::floor(position(from)) - reach - 1, low, high - 1);
	}
	int32_t last() const
	{
		if (!resampled())
			return (int32_t)start + to;
		int32_t reach = std::max(kReach, (int32_t)std::ceil(step * 0.5));
		return std::clamp((int32_t)std::floor(position(to - 1)) + reach + 2, low + 1, high);
	}

	// Continue with an image of only the output pixels needed
	void finish()
	{
		start = -from;
		step = 1;
		low = 0;
		high = to - from;
	}
	// Continue with an image of only the source pixels that are read
	void cut()
	{
		int32_t cut_low = first(), cut_high = last();
		start -= cut_low;
		low = 0;
		high = cut_high - cut_low;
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

// The filter blends into any target, but cannot turn the image
static bool is_direct(const etnablit_layer &l)
{
	return !l.transform;
}

Scaling plan_scaling(const etnablit_layer &l, const std::vector<etnablit_rect> &rects,
		     uint32_t target_format)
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
	const Format *src_fmt = find_format(l.buffer->format);
	const Format *dst_fmt = target_format ? find_format(target_format) : nullptr;
	const bool rgb565_scratch = !src_fmt->alpha && dst_fmt && !dst_fmt->alpha &&
				    dst_fmt->bytes == 2;
	const uint32_t format = src_fmt->alpha ? DRM_FORMAT_ARGB8888
				: rgb565_scratch ? DRM_FORMAT_RGB565
						 : DRM_FORMAT_XRGB8888;
	const uint32_t scratch_bpp = rgb565_scratch ? 2 : 4;
	etnablit_buffer from = *l.buffer;

	for (bool last = false; !last;) {
		const bool x_multi = x.step > 4.0, y_multi = y.step > 4.0;
		last = !(x.resampled() && y.resampled()) && !x_multi && !y_multi;
		bool vertical = y.resampled();
		if (x_multi != y_multi) {
			vertical = y_multi;
		} else if (!last) {
			// whichever order makes the smaller image in between
			vertical = (int64_t)(x.last() - x.first()) * (y.to - y.from) <=
				   (int64_t)(y.last() - y.first()) * (x.to - x.from);
		}

		Axis &along = vertical ? y : x, &across = vertical ? x : y;
		const bool multi = along.step > 4.0;
		if (multi) {
			const int32_t out_n = along.to - along.from;
			const double span = out_n * along.step;
			const int32_t mid_n = std::max<int32_t>(
				out_n, (int32_t)std::ceil(out_n * std::sqrt(along.step)));
			const double step1 = span / mid_n;
			const double src0 = along.start + along.from * along.step;
			const uint32_t start = fixed(src0 + 0.5 * step1 + 1 / 64.0);
			const uint32_t other = fixed(across.first() + 0.5);

			Pass p = {vertical, fixed(step1), from, {x.low, y.low, x.high, y.high},
				  {}, {}};
			across.cut();
			const double step2 = (double)mid_n / out_n;
			along.start = -along.from * step2;
			along.step = step2;
			along.low = 0;
			along.high = mid_n;
			p.windows.push_back({{0, 0, x.high, y.high}, vertical ? other : start,
					     vertical ? start : other});
			p.to.width = x.high;
			p.to.height = y.high;
			p.to.format = format;
			p.to.offset[0] = s.scratch;
			p.to.pitch[0] = (x.high * scratch_bpp + kPitchAlign - 1) &
					~(kPitchAlign - 1);
			s.scratch += (size_t)p.to.pitch[0] * y.high;
			s.scratch = (s.scratch + kCacheLine - 1) & ~(kCacheLine - 1);
			from = p.to;
			s.passes.push_back(std::move(p));
			continue;
		}

		Pass p = {vertical, fixed(along.step), from, {x.low, y.low, x.high, y.high}, {}, {}};
		if (last && is_direct(l)) {
			s.direct = true;
			for (const etnablit_rect &r : rects) {
				etnablit_rect u = upright(l, r);
				p.windows.push_back({r, x.sample(u.left), y.sample(u.top)});
			}
			s.passes.push_back(std::move(p));
			break;
		}

		// "across" keeps its source pixels and is only cut
		uint32_t start = along.sample(along.from), other = fixed(across.first() + 0.5);
		across.cut();
		along.finish();
		p.windows.push_back({{0, 0, x.high, y.high}, vertical ? other : start,
				     vertical ? start : other});
		p.to.width = x.high;
		p.to.height = y.high;
		p.to.format = format;
		p.to.offset[0] = s.scratch;
		p.to.pitch[0] = (x.high * scratch_bpp + kPitchAlign - 1) & ~(kPitchAlign - 1);
		s.scratch += (size_t)p.to.pitch[0] * y.high;
		s.scratch = (s.scratch + kCacheLine - 1) & ~(kCacheLine - 1);
		from = p.to;
		s.passes.push_back(std::move(p));
	}
	s.crop = {(float)x.start, (float)y.start, (float)(x.start + w), (float)(y.start + h)};
	return s;
}

} // namespace eb2d
