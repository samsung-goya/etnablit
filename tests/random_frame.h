// SPDX-License-Identifier: GPL-2.0-or-later
// Random frames that every correct composer must accept.
#pragma once

#include <algorithm>
#include <vector>

#include <drm/drm_fourcc.h>

#include "etnablit.h"

inline int pick(int from, int to) { return from + rand() % (to - from + 1); }

inline const uint32_t kRgbFormats[] = {
	DRM_FORMAT_ARGB8888, DRM_FORMAT_XRGB8888, DRM_FORMAT_ABGR8888, DRM_FORMAT_XBGR8888,
	DRM_FORMAT_RGBA8888, DRM_FORMAT_BGRA8888,
	DRM_FORMAT_RGB565, DRM_FORMAT_BGR565, DRM_FORMAT_ARGB4444, DRM_FORMAT_XRGB4444,
	DRM_FORMAT_ABGR4444, DRM_FORMAT_ARGB1555, DRM_FORMAT_XRGB1555, DRM_FORMAT_ABGR1555,
};
inline const uint32_t kYuvFormats[] = {
	DRM_FORMAT_NV12, DRM_FORMAT_NV21, DRM_FORMAT_YUV420, DRM_FORMAT_YVU420,
	DRM_FORMAT_YUYV, DRM_FORMAT_UYVY,
};

// Fills in pitches and offsets; returns the size in bytes
inline size_t lay_out(etnablit_buffer &b, uint32_t w, uint32_t h, uint32_t format, int extra = 0)
{
	auto up = [](uint32_t v) { return (v + 15) & ~15u; };
	bool wide = false;	// 32 bits per pixel
	for (int i = 0; i < 6; i++)
		wide |= format == kRgbFormats[i];
	bool nv = format == DRM_FORMAT_NV12 || format == DRM_FORMAT_NV21;
	bool planar = format == DRM_FORMAT_YUV420 || format == DRM_FORMAT_YVU420;
	bool packed = format == DRM_FORMAT_YUYV || format == DRM_FORMAT_UYVY;

	b = {};
	b.width = w;
	b.height = h;
	b.format = format;
	b.fd[0] = b.fd[1] = b.fd[2] = -1;
	b.pitch[0] = up(w * (nv || planar ? 1 : packed || !wide ? 2 : 4)) + extra * 16;
	if (nv || planar)
		b.pitch[0] = std::max(b.pitch[0], 32u);
	size_t size = b.pitch[0] * h;
	for (int i = 1; i <= (nv ? 1 : planar ? 2 : 0); i++) {
		b.pitch[i] = b.pitch[0] / (nv ? 1 : 2);
		b.offset[i] = size = ((size + 7) & ~(size_t)7) + extra * 8;
		size += b.pitch[i] * ((h + 1) / 2);
	}
	return size;
}

struct FrameOptions {
	int max_layers = 8;
	bool scaling = true, yuv = true, transforms = true;
};

struct RandomFrame {
	etnablit_buffer target;
	size_t target_size;
	std::vector<etnablit_buffer> buffers;
	std::vector<size_t> sizes;
	std::vector<etnablit_layer> layers;
	etnablit_frame frame;

	// Call this again after moving the object: the frame points into it
	void link()
	{
		for (size_t i = 0; i < layers.size(); i++)
			if (layers[i].buffer)
				layers[i].buffer = &buffers[i];
		frame.target = &target;
		frame.layers = layers.data();
		frame.num_layers = layers.size();
	}

	RandomFrame(const FrameOptions &o, int max_w, int max_h)
	{
		int w = pick(1, max_w), h = pick(1, max_h);
		target_size = lay_out(target, w, h, kRgbFormats[pick(0, 13)], pick(0, 2));
		frame = {};
		// black ones get special treatment
		frame.background = pick(0, 2) ? (uint32_t)rand() * 2654435761u
				   : pick(0, 1) ? 0 : 0xff000000;
		const uint32_t t = target.format;
		frame.straight_alpha = pick(0, 1) &&
				       (t == DRM_FORMAT_ARGB8888 || t == DRM_FORMAT_ABGR8888 ||
					t == DRM_FORMAT_RGBA8888 || t == DRM_FORMAT_BGRA8888);

		int n = pick(0, o.max_layers);
		buffers.resize(n);
		sizes.resize(n);
		layers.resize(n);
		for (int i = 0; i < n; i++) {
			etnablit_layer &l = layers[i];
			l = {};
			l.acquire_fence = -1;
			const int edges[] = {0, 1, 2, 127, 128, 253, 254};
			l.alpha = pick(0, 2) ? 255 : pick(0, 1) ? pick(0, 255) : edges[pick(0, 6)];
			l.blend = (etnablit_blend)pick(0, 2);
			l.yuv = (etnablit_yuv)pick(0, 1);
			l.transform = o.transforms && pick(0, 1) ? pick(0, 7) : 0;

			int dw = pick(1, w + 4), dh = pick(1, h + 4);
			l.dst.left = pick(-dw, w);
			l.dst.top = pick(-dh, h);
			if (!pick(0, 4))	// whole target
				l.dst.left = l.dst.top = 0, dw = w, dh = h;
			l.dst.right = l.dst.left + dw;
			l.dst.bottom = l.dst.top + dh;

			if (!pick(0, 5)) {
				uint32_t a = pick(0, 3) ? pick(0, 255) : 255 * pick(0, 1);
				auto c = [&] {
					bool pre = l.blend == ETNABLIT_BLEND_PREMULTIPLIED;
					return (uint32_t)pick(0, pre ? a : 255);
				};
				l.color = a << 24 | c() << 16 | c() << 8 | c();
				continue;
			}

			float cw = dw, ch = dh, cx = pick(0, 5), cy = pick(0, 5);
			if (l.transform & ETNABLIT_ROT_90)
				std::swap(cw, ch);
			if (o.scaling && pick(0, 1)) {
				auto s = [](float v) {
					float f = pick(0, 1) ? 0.1f + pick(0, 90) / 100.f
							     : 1 + pick(0, 295) / 100.f;
					return std::max(0.25f, v * f);
				};
				cw = s(cw);
				ch = s(ch);
				cx += pick(0, 3) / 4.f;
				cy += pick(0, 3) / 4.f;
			}
			l.crop = {cx, cy, cx + cw, cy + ch};
			uint32_t format = o.yuv && !pick(0, 3) ? kYuvFormats[pick(0, 5)]
							       : kRgbFormats[pick(0, 13)];
			sizes[i] = lay_out(buffers[i], (int)l.crop.right + 1 + pick(0, 4),
					   (int)l.crop.bottom + 1 + pick(0, 4), format, pick(0, 2));
			l.buffer = &buffers[i];
		}
		link();
	}
	RandomFrame(const RandomFrame &) = delete;
};
