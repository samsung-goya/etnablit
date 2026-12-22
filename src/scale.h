// SPDX-License-Identifier: GPL-2.0-or-later
// Works out how to scale a layer and convert it from YUV. No GPU access.
//
// The filter engine resamples one axis at a time and cannot rotate or clip, so a
// layer goes through scratch memory: one or two filter passes make an RGB image of
// the final size, which is then drawn like any unscaled layer.
#pragma once

#include <cstddef>
#include <vector>

#include "etnablit.h"

namespace eb2d {

constexpr int kFilterRows = 17, kFilterTaps = 9;
constexpr int kFilterOne = 1 << 14;	// a coefficient of 1.0

// One filter pass over a whole output image. Positions are 16.16 fixed point; the
// centre of the first pixel is at 0.5.
struct Pass {
	bool vertical;
	etnablit_buffer from, to;	// "to", and "from" of a second pass, are scratch
	etnablit_rect bounds;		// pixels of "from" to use; the edges repeat
	uint32_t x, y;			// where the first output pixel is sampled
	uint32_t step;			// along the filtered axis; the other one is 1.0
};

struct Scaling {
	std::vector<Pass> passes;
	etnablit_layer result;		// the same layer, unscaled; buffer is null and
					// stands for the output of the last pass
	size_t scratch;			// bytes needed
};

// True if the layer has to go through the filter first
bool needs_filter(const etnablit_layer &l);

// rects: the parts of the layer that will be drawn, in target pixels
Scaling plan_scaling(const etnablit_layer &l, const std::vector<etnablit_rect> &rects);

// Coefficients for a pass with this step. Row r is for a sample r/32 into a pixel;
// the engine mirrors the rows for the other half of the pixel.
void filter_kernel(uint32_t step, int16_t kernel[kFilterRows][kFilterTaps]);

} // namespace eb2d
