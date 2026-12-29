// SPDX-License-Identifier: GPL-2.0-or-later
#include "format.h"

#include <algorithm>

#include <drm/drm_fourcc.h>

#include "regs/state_2d.xml.h"

namespace eb2d {

#define RGB(fourcc, format, swizzle, bytes, alpha) \
	{DRM_FORMAT_##fourcc, DE_FORMAT_##format, DE_SWIZZLE_##swizzle, bytes, 1, 0, alpha, \
	 false, false, true}
#define YUV(fourcc, format, bytes, planes, chroma_bytes, swap_uv) \
	{DRM_FORMAT_##fourcc, DE_FORMAT_##format, DE_SWIZZLE_ARGB, bytes, planes, \
	 chroma_bytes, false, true, swap_uv, false}

// RGBX8888 and BGRX8888 are missing on purpose: the engine fills in the unused byte
// before it reorders the channels, which destroys red or blue.
static const Format formats[] = {
	RGB(ARGB8888, A8R8G8B8, ARGB, 4, true),
	RGB(XRGB8888, X8R8G8B8, ARGB, 4, false),
	RGB(ABGR8888, A8R8G8B8, ABGR, 4, true),
	RGB(XBGR8888, X8R8G8B8, ABGR, 4, false),
	RGB(RGBA8888, A8R8G8B8, RGBA, 4, true),
	RGB(BGRA8888, A8R8G8B8, BGRA, 4, true),
	RGB(RGB565, R5G6B5, ARGB, 2, false),
	RGB(BGR565, R5G6B5, ABGR, 2, false),
	RGB(ARGB4444, A4R4G4B4, ARGB, 2, true),
	RGB(XRGB4444, X4R4G4B4, ARGB, 2, false),
	RGB(ABGR4444, A4R4G4B4, ABGR, 2, true),
	RGB(ARGB1555, A1R5G5B5, ARGB, 2, true),
	RGB(XRGB1555, X1R5G5B5, ARGB, 2, false),
	RGB(ABGR1555, A1R5G5B5, ABGR, 2, true),
	YUV(NV12, NV12, 1, 2, 2, false),
	YUV(NV21, NV12, 1, 2, 2, true),
	YUV(YUV420, YV12, 1, 3, 1, false),
	YUV(YVU420, YV12, 1, 3, 1, true),
	YUV(YUYV, YUY2, 2, 1, 0, false),
	YUV(UYVY, UYVY, 2, 1, 0, false),
};

const Format *find_format(uint32_t fourcc)
{
	for (const Format &f : formats)
		if (f.fourcc == fourcc)
			return &f;
	return nullptr;
}

// Bytes in one row of a plane, without padding
static uint32_t row_bytes(const Format &f, uint32_t width, int plane)
{
	if (plane)
		return (width + 1) / 2 * f.chroma_bytes;
	// packed YUV stores pixels in pairs
	return (f.yuv && f.planes == 1 ? (width + 1) & ~1u : width) * f.bytes;
}

etnablit_verdict check_buffer(const etnablit_buffer &b)
{
	const Format *f = find_format(b.format);

	if (!f)
		return ETNABLIT_BAD_FORMAT;
	if (b.modifier != DRM_FORMAT_MOD_LINEAR)
		return ETNABLIT_BAD_MODIFIER;
	if (!b.width || !b.height || b.width > kMaxSize || b.height > kMaxSize)
		return ETNABLIT_BAD_BOUNDS;

	for (int i = 0; i < f->planes; i++) {
		uint32_t align = i ? kChromaAlign : kPitchAlign;

		if (b.pitch[i] % align || b.offset[i] % align ||
		    b.pitch[i] < row_bytes(*f, b.width, i) || b.pitch[i] > kMaxPitch)
			return ETNABLIT_BAD_PITCH;
		// The engine ignores the chroma pitch and derives it from plane 0
		if (i && (b.pitch[0] < kMinPlanarPitch ||
			  b.pitch[i] != b.pitch[0] * f->chroma_bytes / 2))
			return ETNABLIT_BAD_PITCH;
	}
	return ETNABLIT_OK;
}

uint64_t plane_end(const etnablit_buffer &b, int plane)
{
	const Format *f = find_format(b.format);
	uint32_t rows = plane ? (b.height + 1) / 2 : b.height;
	return b.offset[plane] + (uint64_t)(rows - 1) * b.pitch[plane] +
	       row_bytes(*f, b.width, plane);
}

uint64_t buffer_end(const etnablit_buffer &b)
{
	const Format *f = find_format(b.format);
	uint64_t end = 0;

	for (int i = 0; i < f->planes; i++)
		end = std::max(end, plane_end(b, i));
	return end;
}

bool check_target(const etnablit_buffer &b)
{
	return check_buffer(b) == ETNABLIT_OK && find_format(b.format)->target;
}

} // namespace eb2d
