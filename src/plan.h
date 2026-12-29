// SPDX-License-Identifier: GPL-2.0-or-later
// Decides what has to be drawn for a frame. No GPU access.
#pragma once

#include <vector>

#include "etnablit.h"

namespace eb2d {

// Can this layer be composed? Independent of the other layers.
etnablit_verdict check_layer(const etnablit_layer &l);

// True if the layer is copied without resampling
bool is_unscaled(const etnablit_layer &l);
// True if nothing below the layer can be seen through it
bool is_opaque(const etnablit_layer &l);
// True if drawing the layer changes nothing
bool is_invisible(const etnablit_layer &l);

struct Step {
	int layer;	// index into frame.layers, or -1 for the background
	std::vector<etnablit_rect> rects;	// in target pixels, never overlapping
	// So many of the first rects have nothing but transparent black below them.
	// Nothing was drawn there, so the target must not be read.
	size_t bare = 0;
};

struct FramePlan {
	std::vector<Step> steps;
	std::vector<etnablit_rect> translucent;
};

// The steps to draw in order, leaving out everything hidden by an opaque layer and
// a black background behind other layers.
// Every layer must have passed check_layer().
std::vector<Step> make_plan(const etnablit_frame &frame);

// The parts of the target that can end up translucent and coloured
std::vector<etnablit_rect> translucent_parts(const etnablit_frame &frame);

// Builds steps (and translucent parts when frame.straight_alpha is set) from one Grid.
FramePlan plan_frame(const etnablit_frame &frame);

} // namespace eb2d
