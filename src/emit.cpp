// SPDX-License-Identifier: GPL-2.0-or-later
#include "emit.h"

#include <algorithm>

#include "format.h"
#include "plan.h"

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

void emit_fill(Stream &s, const Target &t, const etnablit_rect *rects, size_t count,
	       uint32_t argb)
{
	set_target(s, t, VIVS_DE_DEST_CONFIG_COMMAND_CLEAR);
	set_rop(s, t, 0xcc);	// "copy source"; the brush ROP gives garbage here
	s.state(VIVS_DE_ALPHA_CONTROL, 0);
	s.states(VIVS_DE_GLOBAL_SRC_COLOR, {0, 0, 0, 0, 0});	// clears obey these too
	s.states(VIVS_DE_PE_DITHER_LOW, {~0u, ~0u});
	s.state(VIVS_DE_CLEAR_PIXEL_VALUE32, argb);
	draw(s, rects, count);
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

struct Blend {
	uint32_t control, modes, global, multiply;
};

static Blend blend_state(bool has_alpha, const etnablit_layer &l)
{
	Blend b = {};

	if (is_opaque(l))
		return b;
	b.control = VIVS_DE_ALPHA_CONTROL_ENABLE_ON;
	b.modes = kOver;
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
		     uint32_t transform)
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
	s.states(VIVS_DE_PE_DITHER_LOW, {~0u, ~0u});
}

static void emit_solid(Stream &s, const Target &t, const etnablit_layer &l,
		       const etnablit_rect *rects, size_t count)
{
	if (is_opaque(l)) {
		emit_fill(s, t, rects, count, l.color);
		return;
	}

	Blend b = {VIVS_DE_ALPHA_CONTROL_ENABLE_ON, kOver, 0, 0};
	// The brush needs no source, but an address left by another job may be invalid
	set_source(s, *t.buffer, t.handle);
	set_blit(s, t, b, 0xf0, 0);
	s.states(VIVS_DE_PATTERN_MASK_LOW, {~0u, ~0u, 0, premultiplied_color(l)});
	s.state(VIVS_DE_PATTERN_CONFIG, VIVS_DE_PATTERN_CONFIG_INIT_TRIGGER(3));
	draw(s, rects, count);
}

void emit_layer(Stream &s, const Target &t, const etnablit_layer &l, uint32_t handle,
		const etnablit_rect *rects, size_t count)
{
	if (!l.buffer) {
		emit_solid(s, t, l, rects, count);
		return;
	}

	const etnablit_buffer &b = *l.buffer;
	const etnablit_rect &d = l.dst;
	const int32_t left = l.crop.left, top = l.crop.top;
	const int32_t bottom = l.crop.bottom;

	set_source(s, b, handle);
	set_blit(s, t, blend_state(find_format(b.format)->alpha, l), 0xcc, l.transform);

	for (size_t i = 0; i < count; i++) {
		const etnablit_rect &r = rects[i];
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
	}
}

std::vector<Stream> emit_frame(const etnablit_frame &frame, uint32_t target_handle,
			       const uint32_t *handles)
{
	const Target t = {frame.target, target_handle};
	std::vector<Stream> jobs(1);

	jobs.back().begin();
	for (const Step &step : make_plan(frame)) {
		if (jobs.back().words.size() > kJobWords) {
			jobs.back().end();
			jobs.emplace_back();
			jobs.back().begin();
		}
		Stream &s = jobs.back();
		if (step.layer < 0) {
			emit_fill(s, t, step.rects.data(), step.rects.size(), frame.background);
			continue;
		}
		// Blending reads the target, and does not wait for earlier draws by itself.
		// Opaque layers need no flush: the plan never lets them cover anything drawn.
		if (!is_opaque(frame.layers[step.layer]))
			s.flush();
		emit_layer(s, t, frame.layers[step.layer], handles[step.layer],
			   step.rects.data(), step.rects.size());
	}
	jobs.back().end();
	return jobs;
}

} // namespace eb2d
