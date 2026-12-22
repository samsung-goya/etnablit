// SPDX-License-Identifier: GPL-2.0-or-later
#include "emit.h"

#include <algorithm>

#include "format.h"

namespace eb2d {

static constexpr size_t kMaxRects = 255;	// per draw command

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
	s.states(VIVS_DE_PE_DITHER_LOW, {~0u, ~0u});
	s.state(VIVS_DE_CLEAR_PIXEL_VALUE32, argb);
	draw(s, rects, count);
}

} // namespace eb2d
