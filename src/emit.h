// SPDX-License-Identifier: GPL-2.0-or-later
// Turns drawing operations into GPU commands. No GPU access.
#pragma once

#include "etnablit.h"
#include "stream.h"

namespace eb2d {

struct Target {
	const etnablit_buffer *buffer;	// must have passed check_target()
	uint32_t handle;
};

// Replaces the rectangles with a colour. They must lie within the target.
void emit_fill(Stream &s, const Target &t, const etnablit_rect *rects, size_t count,
	       uint32_t argb);

} // namespace eb2d
