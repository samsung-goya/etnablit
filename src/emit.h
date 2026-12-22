// SPDX-License-Identifier: GPL-2.0-or-later
// Turns drawing operations into GPU commands. No GPU access.
#pragma once

#include <vector>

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

// Draws the parts of an unscaled layer that lie in the rectangles. handle: of the
// layer's buffer; ignored for a solid colour.
void emit_layer(Stream &s, const Target &t, const etnablit_layer &l, uint32_t handle,
		const etnablit_rect *rects, size_t count);

// The jobs for a whole frame, to be submitted in order. handles: one per layer.
std::vector<Stream> emit_frame(const etnablit_frame &frame, uint32_t target_handle,
			       const uint32_t *handles);

} // namespace eb2d
