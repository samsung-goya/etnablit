// SPDX-License-Identifier: GPL-2.0-or-later
#include "emit.h"

#include <algorithm>
#include <cmath>
#include <iterator>

#include "format.h"
#include "scale.h"

namespace eb2d {

static constexpr size_t kMaxRects = 255;	// per draw command
// A job may have 128 KiB. One layer of 32 needs at most about half of that.
static constexpr size_t kJobWords = 64 * 1024 / 4;

static void set_target(Stream &s, const Target &t, uint32_t command)
{
	const etnablit_buffer &b = *t.buffer;
	const Format *f = find_format(b.format);

	s.address(VIVS_DE_DEST_ADDRESS, t.handle, b.offset[0], true);
	s.states(VIVS_DE_DEST_STRIDE, {b.pitch[0], 0,
		 VIVS_DE_DEST_CONFIG_FORMAT(f->de_format) |
		 VIVS_DE_DEST_CONFIG_SWIZZLE(f->de_swizzle) | command});
}

static void set_rop(Stream &s, const Target &t, uint32_t rop)
{
	s.states(VIVS_DE_ROP, {VIVS_DE_ROP_ROP_FG(rop) | VIVS_DE_ROP_ROP_BG(rop) |
			       VIVS_DE_ROP_TYPE_ROP4,
		 VIVS_DE_CLIP_TOP_LEFT_X(0) | VIVS_DE_CLIP_TOP_LEFT_Y(0),
		 VIVS_DE_CLIP_BOTTOM_RIGHT_X(t.buffer->width) |
		 VIVS_DE_CLIP_BOTTOM_RIGHT_Y(t.buffer->height)});
}

static void draw(Stream &s, const etnablit_rect *rects, size_t count)
{
	while (count) {
		size_t n = std::min(count, kMaxRects);
		s.draw_begin(n);
		for (size_t i = 0; i < n; i++)
			s.draw_rect(rects[i].left, rects[i].top, rects[i].right, rects[i].bottom);
		s.draw_end();
		rects += n;
		count -= n;
	}
}

// Standard 4x4 Bayer ordered dither matrix (0..15), nibble-packed row-major
static constexpr uint32_t kBayerLow = 0x6e4ca280u;
static constexpr uint32_t kBayerHigh = 0x5df791b3u;

static void set_dither(Stream &s, bool dither)
{
	if (dither)
		s.states(VIVS_DE_PE_DITHER_LOW, {kBayerLow, kBayerHigh});
	else
		s.states(VIVS_DE_PE_DITHER_LOW, {~0u, ~0u});
}

static void emit_fill_impl(Stream &s, const Target &t, const etnablit_rect *rects, size_t count,
			   uint32_t argb, bool dither)
{
	set_target(s, t, VIVS_DE_DEST_CONFIG_COMMAND_CLEAR);
	set_rop(s, t, 0xcc);	// "copy source"; the brush ROP gives garbage here
	s.state(VIVS_DE_ALPHA_CONTROL, 0);
	s.states(VIVS_DE_GLOBAL_SRC_COLOR, {0, 0, 0, 0, 0});	// clears obey these too
	set_dither(s, dither);
	s.state(VIVS_DE_CLEAR_PIXEL_VALUE32, argb);
	draw(s, rects, count);
}

void emit_fill(Stream &s, const Target &t, const etnablit_rect *rects, size_t count,
	       uint32_t argb)
{
	emit_fill_impl(s, t, rects, count, argb, false);
}

// v * k / 255 with the rounding of the 2D engine
static uint32_t multiply(uint32_t v, uint32_t k)
{
	return v * (k + (k >> 7)) >> 8;
}

// Two alphas are rounded a little differently; this is within 1 of the engine
static uint32_t multiply_alpha(uint32_t a, uint32_t b)
{
	uint32_t extra = a > 127 && b > 127 ? std::min(a, b) : a > 127 ? b : b > 127 ? a : 0;
	return (a * b + extra) >> 8;
}

// The colour of a translucent solid layer, multiplied by its alpha
static uint32_t premultiplied_color(const etnablit_layer &l)
{
	uint32_t a = l.blend == ETNABLIT_BLEND_NONE ? 255 : l.color >> 24, out = 0;

	for (int shift = 0; shift < 24; shift += 8) {
		uint32_t c = multiply(l.color >> shift & 255, l.alpha);
		if (l.blend == ETNABLIT_BLEND_COVERAGE)
			c = multiply(c, a);
		out |= c << shift;
	}
	return out | multiply_alpha(a, l.alpha) << 24;
}

// source + target * (1 - source alpha)
static constexpr uint32_t kOver = VIVS_DE_ALPHA_MODES_SRC_BLENDING_MODE(DE_BLENDMODE_ONE) |
				  VIVS_DE_ALPHA_MODES_DST_BLENDING_MODE(DE_BLENDMODE_INVERSED);

// source only
static constexpr uint32_t kReplace =
	VIVS_DE_ALPHA_MODES_SRC_BLENDING_MODE(DE_BLENDMODE_ONE) |
	VIVS_DE_ALPHA_MODES_DST_BLENDING_MODE(DE_BLENDMODE_ZERO);

struct Blend {
	uint32_t control, modes, global, multiply;
};

// bare: there is nothing below, and the target must not be read
static Blend blend_state(bool has_alpha, const etnablit_layer &l, bool bare)
{
	Blend b = {};

	if (is_opaque(l))
		return b;
	b.control = VIVS_DE_ALPHA_CONTROL_ENABLE_ON;
	b.modes = bare ? kReplace : kOver;
	if (l.blend == ETNABLIT_BLEND_NONE)
		has_alpha = false;
	if (l.blend == ETNABLIT_BLEND_COVERAGE && has_alpha)
		b.multiply |= VIVS_DE_COLOR_MULTIPLY_MODES_SRC_PREMULTIPLY_ENABLE;
	if (l.alpha != 255) {
		b.modes |= has_alpha ? VIVS_DE_ALPHA_MODES_GLOBAL_SRC_ALPHA_MODE_SCALED
				     : VIVS_DE_ALPHA_MODES_GLOBAL_SRC_ALPHA_MODE_GLOBAL;
		b.multiply |= VIVS_DE_COLOR_MULTIPLY_MODES_SRC_GLOBAL_PREMULTIPLY_ALPHA;
		b.global = (uint32_t)l.alpha << 24;
	}
	if (bare && !b.multiply)
		return {};	// a plain copy
	return b;
}

static void set_source(Stream &s, const etnablit_buffer &b, uint32_t handle)
{
	const Format *f = find_format(b.format);

	s.address(VIVS_DE_SRC_ADDRESS, handle, b.offset[0], false);
	s.states(VIVS_DE_SRC_STRIDE, {b.pitch[0], VIVS_DE_SRC_ROTATION_CONFIG_WIDTH(b.width),
		 VIVS_DE_SRC_CONFIG_SOURCE_FORMAT((uint32_t)f->de_format) |
		 VIVS_DE_SRC_CONFIG_SWIZZLE((uint32_t)f->de_swizzle)});
	s.states(VIVS_DE_SRC_ORIGIN, {0, 0});	// and size, which plain blits do not use
	s.state(VIVS_DE_SRC_ROTATION_HEIGHT, b.height);
}

static void set_blit(Stream &s, const Target &t, const Blend &b, uint32_t rop,
		     uint32_t transform, bool dither = false)
{
	// Rotation comes first in the hardware and last in the transform, so after
	// turning by 90 degrees the flips change places.
	const bool turn = transform & ETNABLIT_ROT_90;
	const bool h = transform & (turn ? ETNABLIT_FLIP_Y : ETNABLIT_FLIP_X);
	const bool v = transform & (turn ? ETNABLIT_FLIP_X : ETNABLIT_FLIP_Y);

	set_target(s, t, VIVS_DE_DEST_CONFIG_COMMAND_BIT_BLT);
	set_rop(s, t, rop);
	s.state(VIVS_DE_CONFIG, (h || v ? VIVS_DE_CONFIG_MIRROR_BLT_ENABLE_ON : 0) |
				(h ? VIVS_DE_CONFIG_MIRROR_BLT_MODE_HMIRROR : 0) |
				(v ? VIVS_DE_CONFIG_MIRROR_BLT_MODE_VMIRROR : 0));
	// Never set the destination field: it hangs the GC1000
	s.state(VIVS_DE_ROT_ANGLE,
		VIVS_DE_ROT_ANGLE_SRC(turn ? DE_ROT_MODE_ROT270 : DE_ROT_MODE_ROT0));
	s.states(VIVS_DE_ALPHA_CONTROL, {b.control, b.modes});
	// source and target colour, multiply modes, transparency, PE control
	s.states(VIVS_DE_GLOBAL_SRC_COLOR, {b.global, 0, b.multiply, 0, 0});
	set_dither(s, dither);
}

static void emit_solid(Stream &s, const Target &t, const etnablit_layer &l,
		       const etnablit_rect *rects, size_t count, bool bare, bool dither)
{
	if (is_opaque(l) || bare) {
		emit_fill_impl(s, t, rects, count, is_opaque(l) ? l.color : premultiplied_color(l),
			       dither);
		return;
	}

	Blend b = {VIVS_DE_ALPHA_CONTROL_ENABLE_ON, kOver, 0, 0};
	// The brush needs no source, but an address left by another job may be invalid
	set_source(s, *t.buffer, t.handle);
	set_blit(s, t, b, 0xf0, 0, dither);
	s.states(VIVS_DE_PATTERN_MASK_LOW, {~0u, ~0u, 0, premultiplied_color(l)});
	s.state(VIVS_DE_PATTERN_CONFIG, VIVS_DE_PATTERN_CONFIG_INIT_TRIGGER(3));
	draw(s, rects, count);
}

// Draws an unscaled image
static void emit_blits(Stream &s, const Target &t, const etnablit_layer &l, uint32_t handle,
		       const Blend &blend, const etnablit_rect *rects, size_t count,
		       bool dither = false)
{
	const etnablit_buffer &b = *l.buffer;
	const etnablit_rect &d = l.dst;
	const int32_t left = l.crop.left, top = l.crop.top;
	const int32_t bottom = l.crop.bottom;

	set_source(s, b, handle);
	set_blit(s, t, blend, 0xcc, l.transform, dither);

	auto emit_one = [&](const etnablit_rect &r) {
		// distances of this part from the edges of the whole layer
		int32_t x0 = r.left - d.left, x1 = d.right - r.right;
		int32_t y0 = r.top - d.top, y1 = d.bottom - r.bottom;
		int32_t x, y;

		if (l.transform & ETNABLIT_ROT_90) {
			// The origin counts in the rotated buffer, where the crop runs from
			// (height - bottom, left) to (height - top, right). Mirroring
			// happens within the part, so start from the mirrored side.
			x = b.height - bottom + (l.transform & ETNABLIT_FLIP_Y ? x1 : x0);
			y = left + (l.transform & ETNABLIT_FLIP_X ? y1 : y0);
		} else {
			x = left + (l.transform & ETNABLIT_FLIP_X ? x1 : x0);
			y = top + (l.transform & ETNABLIT_FLIP_Y ? y1 : y0);
		}
		s.state(VIVS_DE_SRC_ORIGIN, VIVS_DE_SRC_ORIGIN_X(x) | VIVS_DE_SRC_ORIGIN_Y(y));
		draw(s, &r, 1);
	};

	// Splitting 90/270-degree blits into 16-px vertical strips keeps transposed source
	// reads inside the 2D cache (~18-70% faster on GC1000).
	static constexpr int32_t kRotStripWidth = 16;
	const bool split_rot = (l.transform & ETNABLIT_ROT_90) != 0;

	for (size_t i = 0; i < count; i++) {
		const etnablit_rect &r = rects[i];
		if (split_rot && r.right - r.left > kRotStripWidth && r.bottom - r.top >= 16) {
			for (int32_t x = r.left; x < r.right; x += kRotStripWidth) {
				etnablit_rect sub = {x, r.top, std::min(x + kRotStripWidth, r.right),
						     r.bottom};
				emit_one(sub);
			}
		} else {
			emit_one(r);
		}
	}
}

// The colour conversion for a pass that reads this layer
static uint32_t color_control(const etnablit_layer &l)
{
	uint32_t c = l.yuv == ETNABLIT_BT709_LIMITED ? VIVS_DE_PE_CONTROL_YUV_709
						     : VIVS_DE_PE_CONTROL_YUV_601;
	if (find_format(l.buffer->format)->swap_uv)
		c |= VIVS_DE_PE_CONTROL_UV_SWIZZLE_VU;
	return c;
}

// Small cache of packed 9-tap filter kernels keyed by 16.16 step
static const uint32_t *cached_kernel(uint32_t step)
{
	static constexpr size_t kWords = (kFilterRows * kFilterTaps + 1) / 2;
	struct Entry {
		uint32_t step;
		uint32_t words[kWords];
	};
	static thread_local Entry cache[16] = {};
	static thread_local size_t next = 0;

	for (const Entry &e : cache)
		if (e.step == step)
			return e.words;

	Entry &e = cache[next++ & 15];
	e.step = step;
	int16_t kernel[kFilterRows][kFilterTaps];
	filter_kernel(step, kernel);
	std::fill(std::begin(e.words), std::end(e.words), 0);
	for (int i = 0; i < kFilterRows * kFilterTaps; i++)
		e.words[i / 2] |= (uint32_t)(uint16_t)kernel[i / kFilterTaps][i % kFilterTaps]
				  << (i % 2 * 16);
	return e.words;
}

static void emit_pass(Stream &s, const Target &t, const Pass &p, const uint32_t from[3],
		      uint32_t color, const Blend &blend, const Window *windows, size_t count,
		      bool enhance_vr, bool dither, bool &dirty, bool &chroma_dirty)
{
	const Format *f = find_format(p.from.format);
	static constexpr size_t kWords = (kFilterRows * kFilterTaps + 1) / 2;

	// The pass may read what the last one wrote, blend over it, or reuse the scratch.
	// This also empties the chroma cache, see below.
	if (dirty || chroma_dirty) {
		s.flush();
		dirty = chroma_dirty = false;
	}
	s.states(VIVS_DE_FILTER_KERNEL(0), cached_kernel(p.step), kWords);

	set_source(s, p.from, from[0]);
	// Formats with fewer planes ignore these, but no address may be left unset
	const int u = f->planes > 1 ? 1 : 0, v = f->planes > 2 ? 2 : u;
	s.address(VIVS_DE_UPLANE_ADDRESS, from[u], p.from.offset[u], false);
	s.state(VIVS_DE_UPLANE_STRIDE, p.from.pitch[u]);
	s.address(VIVS_DE_VPLANE_ADDRESS, from[v], p.from.offset[v], false);
	s.state(VIVS_DE_VPLANE_STRIDE, p.from.pitch[v]);

	set_blit(s, t, blend, 0xcc, 0, dither);
	set_target(s, t, p.vertical ? VIVS_DE_DEST_CONFIG_COMMAND_VER_FILTER_BLT
				    : VIVS_DE_DEST_CONFIG_COMMAND_HOR_FILTER_BLT);
	s.state(VIVS_DE_PE_CONTROL, color);
	if (enhance_vr) {
		s.state(VIVS_DE_VR_CONFIG_EX,
			(p.vertical ? VIVS_DE_VR_CONFIG_EX_VERTICAL_LINE_WIDTH_PIXELS32
				    : VIVS_DE_VR_CONFIG_EX_VERTICAL_LINE_WIDTH_AUTO) |
			VIVS_DE_VR_CONFIG_EX_FILTER_TAP(filter_taps(p.step)));
	}

	const uint32_t one = 1 << 16;
	s.states(VIVS_DE_STRETCH_FACTOR_LOW, {p.vertical ? one : p.step,
					      p.vertical ? p.step : one});
	s.states(VIVS_DE_VR_SOURCE_IMAGE_LOW,
		 {(uint32_t)(p.bounds.left | p.bounds.top << 16),
		  (uint32_t)(p.bounds.right | p.bounds.bottom << 16)});
	for (size_t i = 0; i < count; i++) {
		const etnablit_rect &r = windows[i].rect;
		// The engine keeps chroma from the last rectangle, even of another buffer,
		// and uses it again if the source positions are alike
		if (i && f->yuv) {
			s.flush();
			dirty = chroma_dirty = false;
		}
		// source position, then target rectangle
		s.states(VIVS_DE_VR_SOURCE_ORIGIN_LOW,
			 {windows[i].x, windows[i].y, (uint32_t)(r.left | r.top << 16),
			  (uint32_t)(r.right | r.bottom << 16)});
		// this starts it
		s.state(VIVS_DE_VR_CONFIG, p.vertical
						   ? VIVS_DE_VR_CONFIG_START_VERTICAL_BLIT
						   : VIVS_DE_VR_CONFIG_START_HORIZONTAL_BLIT);
		dirty = true;
		chroma_dirty |= f->yuv;
	}
}

static bool can_stretch(const etnablit_layer &l, bool fast_scale, bool fast_scaler)
{
	if (!(fast_scale || l.fast_scale) || !fast_scaler || !l.buffer || l.transform || is_unscaled(l))
		return false;
	if (find_format(l.buffer->format)->yuv)
		return false;
	if (l.dst.left < 0 || l.dst.top < 0 || l.dst.right > (int32_t)kMaxSize ||
	    l.dst.bottom > (int32_t)kMaxSize)
		return false;
	int32_t cx = (int32_t)std::floor(l.crop.left);
	int32_t cy = (int32_t)std::floor(l.crop.top);
	int32_t cw = (int32_t)std::lround(l.crop.right - l.crop.left);
	int32_t ch = (int32_t)std::lround(l.crop.bottom - l.crop.top);
	return cx >= 0 && cy >= 0 && cw >= 1 && ch >= 1 &&
	       (uint32_t)(cx + cw) <= l.buffer->width &&
	       (uint32_t)(cy + ch) <= l.buffer->height;
}

static void emit_stretch(Stream &s, const Target &t, const etnablit_layer &l, uint32_t handle,
			 const Blend &blend, const etnablit_rect *rects, size_t count,
			 bool dither)
{
	const etnablit_buffer &b = *l.buffer;
	const etnablit_rect &d = l.dst;
	const int32_t cx = (int32_t)std::floor(l.crop.left);
	const int32_t cy = (int32_t)std::floor(l.crop.top);
	const int32_t cw = (int32_t)std::lround(l.crop.right - l.crop.left);
	const int32_t ch = (int32_t)std::lround(l.crop.bottom - l.crop.top);
	const uint32_t dw = d.right - d.left, dh = d.bottom - d.top;
	const uint32_t sx = (uint32_t)std::clamp<uint64_t>(((uint64_t)cw << 16) / dw, 1,
							   0x7fffffff);
	const uint32_t sy = (uint32_t)std::clamp<uint64_t>(((uint64_t)ch << 16) / dh, 1,
							   0x7fffffff);

	set_source(s, b, handle);
	s.states(VIVS_DE_SRC_ORIGIN,
		 {VIVS_DE_SRC_ORIGIN_X(cx) | VIVS_DE_SRC_ORIGIN_Y(cy),
		  VIVS_DE_SRC_SIZE_X(cw) | VIVS_DE_SRC_SIZE_Y(ch)});
	set_blit(s, t, blend, 0xcc, 0, dither);
	set_target(s, t, VIVS_DE_DEST_CONFIG_COMMAND_STRETCH_BLT);
	s.states(VIVS_DE_STRETCH_FACTOR_LOW, {sx, sy});

	for (size_t i = 0; i < count; i++) {
		const etnablit_rect &r = rects[i];
		s.states(VIVS_DE_CLIP_TOP_LEFT,
			 {(uint32_t)(VIVS_DE_CLIP_TOP_LEFT_X(r.left) |
				     VIVS_DE_CLIP_TOP_LEFT_Y(r.top)),
			  (uint32_t)(VIVS_DE_CLIP_BOTTOM_RIGHT_X(r.right) |
				     VIVS_DE_CLIP_BOTTOM_RIGHT_Y(r.bottom))});
		draw(s, &d, 1);
	}
}

static void emit_layer_impl(Stream &s, const Target &t, const etnablit_layer &layer,
			    const Step &step, const uint32_t layer_handles[3], uint32_t scratch,
			    const Scaling *pre_scaling, bool enhance_vr, bool fast_scale,
			    bool fast_scaler, bool dither, bool &dirty, bool &chroma_dirty)
{
	const bool opaque = is_opaque(layer);
	const bool alpha = layer.buffer && find_format(layer.buffer->format)->alpha;
	const bool stretch = can_stretch(layer, fast_scale, fast_scaler);
	etnablit_layer l = layer;
	Scaling local_scaling = {};
	const Scaling *scaling = nullptr;
	uint32_t cur[3] = {layer_handles[0], layer_handles[1], layer_handles[2]};
	uint32_t color = 0;

	if (!stretch && needs_filter(l)) {
		if (pre_scaling) {
			scaling = pre_scaling;
		} else {
			local_scaling = plan_scaling(l, step.rects, t.buffer->format);
			scaling = &local_scaling;
		}
		color = color_control(l);
		for (const Pass &p : scaling->passes) {
			if (!p.to.width)
				break;
			emit_pass(s, {&p.to, scratch}, p, cur, color, {}, p.windows.data(),
				  p.windows.size(), enhance_vr, false, dirty, chroma_dirty);
			cur[0] = cur[1] = cur[2] = scratch;
			color = 0;	// scratch is RGB
			l.buffer = &p.to;
		}
		if (!scaling->direct && dirty) {
			s.flush();	// blits read the scratch
			dirty = chroma_dirty = false;
		}
		l.crop = scaling->crop;
	}

	const bool direct = scaling && scaling->direct;
	const size_t parts[] = {0, step.bare, step.rects.size()};
	for (int i = 0; i < 2; i++) {
		const size_t from = parts[i], count = parts[i + 1] - from;
		const bool bare = i == 0;

		if (!count)
			continue;
		// Blending reads the target, and does not wait for earlier draws by itself.
		// The rest needs no flush: the plan never lets it cover anything drawn.
		// Filter passes flush on their own when needed.
		if (!bare && !opaque && !direct && dirty) {
			s.flush();
			dirty = chroma_dirty = false;
		}
		if (!l.buffer) {
			emit_solid(s, t, l, &step.rects[from], count, bare, dither);
			dirty = true;
		} else if (stretch) {
			emit_stretch(s, t, l, cur[0], blend_state(alpha, layer, bare),
				     &step.rects[from], count, dither);
			dirty = true;
		} else if (direct) {
			emit_pass(s, t, scaling->passes.back(), cur, color,
				  blend_state(alpha, layer, bare),
				  &scaling->passes.back().windows[from], count, enhance_vr, dither,
				  dirty, chroma_dirty);
		} else {
			emit_blits(s, t, l, cur[0],
				   blend_state(find_format(l.buffer->format)->alpha, l, bare),
				   &step.rects[from], count, dither);
			dirty = true;
		}
	}
}

void emit_layer(Stream &s, const Target &t, const etnablit_layer &layer, const Step &step,
		uint32_t handle, uint32_t scratch)
{
	uint32_t h[3] = {handle, handle, handle};
	bool dirty = true, chroma_dirty = true;
	emit_layer_impl(s, t, layer, step, h, scratch, nullptr, false, false, false, false, dirty,
			chroma_dirty);
}

// Divides the target's colours by its alpha, in place. The engine is at most 3 off.
static void emit_straighten(Stream &s, const Target &t, const std::vector<etnablit_rect> &rects)
{
	const int32_t w = t.buffer->width, h = t.buffer->height;
	Blend divide = {};
	etnablit_layer l = {};

	divide.multiply = VIVS_DE_COLOR_MULTIPLY_MODES_DST_DEMULTIPLY_ENABLE;
	l.buffer = t.buffer;
	l.crop = {0, 0, (float)w, (float)h};
	l.dst = {0, 0, w, h};
	s.flush();	// it reads what the layers wrote
	emit_blits(s, t, l, t.handle, divide, rects.data(), rects.size());
}

PreparedFrame prepare_frame(const etnablit_frame &frame, bool fast_scaler)
{
	PreparedFrame prep;
	prep.plan = plan_frame(frame);
	prep.scalings.resize(prep.plan.steps.size());
	for (size_t i = 0; i < prep.plan.steps.size(); i++) {
		const Step &step = prep.plan.steps[i];
		if (step.layer >= 0 &&
		    !can_stretch(frame.layers[step.layer], frame.fast_scale, fast_scaler) &&
		    needs_filter(frame.layers[step.layer])) {
			prep.scalings[i] = plan_scaling(frame.layers[step.layer], step.rects,
							frame.target->format);
			prep.scratch_size = std::max(prep.scratch_size, prep.scalings[i].scratch);
		}
	}
	return prep;
}

size_t scratch_size(const etnablit_frame &frame, const std::vector<Step> &steps)
{
	size_t size = 0;

	for (const Step &step : steps)
		if (step.layer >= 0 && needs_filter(frame.layers[step.layer]))
			size = std::max(size, plan_scaling(frame.layers[step.layer], step.rects,
							   frame.target->format).scratch);
	return size;
}

static std::vector<Stream> emit_steps(const etnablit_frame &frame, const std::vector<Step> &steps,
				      const std::vector<Scaling> *scalings,
				      const std::vector<etnablit_rect> *translucent,
				      const Handles &handles)
{
	const Target t = {frame.target, handles.target};
	std::vector<Stream> jobs(1);
	bool dirty = false, chroma_dirty = false;
	// the current job, or a new one if that is long enough
	auto next = [&]() -> Stream & {
		if (jobs.back().words.size() > kJobWords) {
			jobs.back().end();
			jobs.emplace_back();
			jobs.back().begin();
			dirty = chroma_dirty = false;
		}
		return jobs.back();
	};

	jobs.back().begin();
	for (size_t i = 0; i < steps.size(); i++) {
		const Step &step = steps[i];
		Stream &s = next();

		if (step.layer < 0) {
			emit_fill_impl(s, t, step.rects.data(), step.rects.size(),
				       frame.background, frame.dither);
			dirty = true;
		} else {
			uint32_t h[3];
			if (handles.layer_planes) {
				for (int p = 0; p < 3; p++)
					h[p] = handles.layer_planes[step.layer][p];
			} else {
				h[0] = h[1] = h[2] = handles.layers[step.layer];
			}
			const Scaling *sc = scalings && !(*scalings)[i].passes.empty()
						    ? &(*scalings)[i]
						    : nullptr;
			emit_layer_impl(s, t, frame.layers[step.layer], step, h, handles.scratch,
					sc, handles.enhance_vr, frame.fast_scale,
					handles.fast_scaler, frame.dither, dirty, chroma_dirty);
		}
	}
	if (frame.straight_alpha) {
		std::vector<etnablit_rect> local;
		const std::vector<etnablit_rect> &parts =
			translucent ? *translucent : (local = translucent_parts(frame));
		if (!parts.empty())
			emit_straighten(next(), t, parts);
	}
	jobs.back().end();
	return jobs;
}

std::vector<Stream> emit_frame(const etnablit_frame &frame, const std::vector<Step> &steps,
			       const Handles &handles)
{
	return emit_steps(frame, steps, nullptr, nullptr, handles);
}

std::vector<Stream> emit_prepared(const etnablit_frame &frame, const PreparedFrame &prep,
				  const Handles &handles)
{
	return emit_steps(frame, prep.plan.steps, &prep.scalings, &prep.plan.translucent, handles);
}

} // namespace eb2d
