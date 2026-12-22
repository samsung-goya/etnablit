// SPDX-License-Identifier: GPL-2.0-or-later
// Draws frames on the CPU, slowly and simply. It shares no code with the library,
// so that both do not make the same mistake.
#pragma once

#include <cstdint>

#include "etnablit.h"

struct Planes {
	uint8_t *p[3];
};

struct Color {
	int r, g, b, a;
};

int bytes_per_pixel(uint32_t fourcc);	// RGB formats only
uint32_t pack(uint32_t fourcc, Color c);
Color unpack(uint32_t fourcc, uint32_t v);

// Only pixels inside the clip are touched. The clip must lie within the target.
void ref_background(const etnablit_frame &f, Planes target, const etnablit_rect &clip);
void ref_layer(const etnablit_frame &f, int layer, Planes source, Planes target,
	       const etnablit_rect &clip);
// sources: one entry per layer; ignored for solid colours
void ref_render(const etnablit_frame &f, const Planes *sources, Planes target);
