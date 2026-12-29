// SPDX-License-Identifier: GPL-2.0-or-later
// Turns drawing operations into GPU commands. No GPU access.
#pragma once

#include <vector>

#include "etnablit.h"
#include "plan.h"
#include "scale.h"
#include "stream.h"

namespace eb2d {

struct Target {
	const etnablit_buffer *buffer;	// must have passed check_target()
	uint32_t handle;
};

// Replaces the rectangles with a colour. They must lie within the target.
void emit_fill(Stream &s, const Target &t, const etnablit_rect *rects, size_t count,
	       uint32_t argb);

// Draws the parts of a layer that the step lists. handle: of the layer's buffer;
// ignored for a solid colour. scratch: see Handles.
void emit_layer(Stream &s, const Target &t, const etnablit_layer &l, const Step &step,
		uint32_t handle, uint32_t scratch);

// GEM handles of everything a frame uses
struct Handles {
	uint32_t target;
	const uint32_t *layers;	// one per layer; ignored for solid colours
	uint32_t scratch;	// at least scratch_size() bytes; ignored if that is 0
	bool enhance_vr = false;
	const uint32_t (*layer_planes)[3] = nullptr;	// optional per-plane handles
	bool fast_scaler = false;
};

struct PreparedFrame {
	FramePlan plan;
	std::vector<Scaling> scalings;	// indexed by step index (empty if not filtered)
	size_t scratch_size = 0;
};

PreparedFrame prepare_frame(const etnablit_frame &frame, bool fast_scaler = false);

size_t scratch_size(const etnablit_frame &frame, const std::vector<Step> &steps);

// The jobs for a whole frame, to be submitted in order.
std::vector<Stream> emit_frame(const etnablit_frame &frame, const std::vector<Step> &steps,
			       const Handles &handles);

std::vector<Stream> emit_prepared(const etnablit_frame &frame, const PreparedFrame &prep,
				  const Handles &handles);

} // namespace eb2d
