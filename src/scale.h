// SPDX-License-Identifier: GPL-2.0-or-later
// Works out how to scale a layer and convert it from YUV. No GPU access.
//
// The filter engine resamples one axis at a time. The last pass can blend into the
// target, but the engine cannot mirror or rotate. So a turned layer is first finished
// in scratch memory and then drawn like any unscaled layer.
#pragma once

#include <cstddef>
#include <vector>

#include "etnablit.h"

namespace eb2d {

constexpr int kFilterRows = 17, kFilterTaps = 9;
constexpr int kFilterOne = 1 << 14;	// a coefficient of 1.0

// Positions are 16.16 fixed point; the centre of the first pixel is at 0.5
struct Window {
	etnablit_rect rect;	// output pixels
	uint32_t x, y;		// where the first of them is sampled
};

struct Pass {
	bool vertical;
	uint32_t step;		// along the filtered axis; the other one is 1.0
	etnablit_buffer from;
	etnablit_rect bounds;	// pixels of "from" to use; the edges repeat
	etnablit_buffer to;	// in scratch; empty for a pass into the target
	std::vector<Window> windows;
};

struct Scaling {
	std::vector<Pass> passes;	// from the layer's buffer, then from scratch
	// True if the last pass draws into the target, with one window per rectangle.
	// Otherwise it makes an image of the layer in scratch, to be drawn with this crop.
	bool direct;
	decltype(etnablit_layer::crop) crop;
	size_t scratch;			// bytes needed
};

// True if the layer has to go through the filter first
bool needs_filter(const etnablit_layer &l);

// rects: the parts of the layer that will be drawn, in target pixels
Scaling plan_scaling(const etnablit_layer &l, const std::vector<etnablit_rect> &rects,
		     uint32_t target_format = 0);

// Number of filter taps needed for a pass with this step (3, 5, 7, or 9).
int filter_taps(uint32_t step);

// Coefficients for a pass with this step. Row r is for a sample r/32 into a pixel;
// the engine mirrors the rows for the other half of the pixel.
void filter_kernel(uint32_t step, int16_t kernel[kFilterRows][kFilterTaps]);

} // namespace eb2d
