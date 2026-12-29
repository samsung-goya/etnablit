// SPDX-License-Identifier: GPL-2.0-or-later
// What each DRM format means to the 2D engine.
#pragma once

#include <cstdint>

#include "etnablit.h"

namespace eb2d {

constexpr uint32_t kMaxSize = 8192;
constexpr uint32_t kPitchAlign = 16;
constexpr uint32_t kChromaAlign = 8;	// of the plane offset
constexpr uint32_t kMinPlanarPitch = 32;	// with 16, narrow parts get wrong chroma
constexpr uint32_t kMaxPitch = 0x3fff0;

struct Format {
	uint32_t fourcc;
	uint8_t de_format;	// DE_FORMAT_*
	uint8_t de_swizzle;	// DE_SWIZZLE_*
	uint8_t bytes;		// per pixel, in plane 0
	uint8_t planes;
	uint8_t chroma_bytes;	// per chroma sample, in planes 1 and 2
	bool alpha;
	bool yuv;
	bool swap_uv;
	bool target;		// can also be drawn to
};

const Format *find_format(uint32_t fourcc);

// ETNABLIT_OK or the reason why the engine cannot read this buffer
etnablit_verdict check_buffer(const etnablit_buffer &b);
bool check_target(const etnablit_buffer &b);
// Offset of the first byte after the image (or one plane). The buffer must have passed check_buffer().
uint64_t buffer_end(const etnablit_buffer &b);
uint64_t plane_end(const etnablit_buffer &b, int plane);

} // namespace eb2d
