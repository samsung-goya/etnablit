// SPDX-License-Identifier: GPL-2.0-or-later
#include "reference.h"

#include <algorithm>
#include <cmath>
#include <cstring>

#include <drm/drm_fourcc.h>

// Position and size of each channel, as in the DRM format names
struct Layout {
	uint32_t fourcc;
	int bytes;
	int r, g, b, a;		// shift
	int rn, gn, bn, an;	// bits
};
static const Layout layouts[] = {
	{DRM_FORMAT_ARGB8888, 4, 16, 8, 0, 24, 8, 8, 8, 8},
	{DRM_FORMAT_XRGB8888, 4, 16, 8, 0, 24, 8, 8, 8, 0},
	{DRM_FORMAT_ABGR8888, 4, 0, 8, 16, 24, 8, 8, 8, 8},
	{DRM_FORMAT_XBGR8888, 4, 0, 8, 16, 24, 8, 8, 8, 0},
	{DRM_FORMAT_RGBA8888, 4, 24, 16, 8, 0, 8, 8, 8, 8},
	{DRM_FORMAT_RGBX8888, 4, 24, 16, 8, 0, 8, 8, 8, 0},
	{DRM_FORMAT_BGRA8888, 4, 8, 16, 24, 0, 8, 8, 8, 8},
	{DRM_FORMAT_BGRX8888, 4, 8, 16, 24, 0, 8, 8, 8, 0},
	{DRM_FORMAT_RGB565, 2, 11, 5, 0, 0, 5, 6, 5, 0},
	{DRM_FORMAT_BGR565, 2, 0, 5, 11, 0, 5, 6, 5, 0},
	{DRM_FORMAT_ARGB4444, 2, 8, 4, 0, 12, 4, 4, 4, 4},
	{DRM_FORMAT_XRGB4444, 2, 8, 4, 0, 12, 4, 4, 4, 0},
	{DRM_FORMAT_ABGR4444, 2, 0, 4, 8, 12, 4, 4, 4, 4},
	{DRM_FORMAT_ARGB1555, 2, 10, 5, 0, 15, 5, 5, 5, 1},
	{DRM_FORMAT_XRGB1555, 2, 10, 5, 0, 15, 5, 5, 5, 0},
	{DRM_FORMAT_ABGR1555, 2, 0, 5, 10, 15, 5, 5, 5, 1},
};

static const Layout *layout(uint32_t fourcc)
{
	for (const Layout &l : layouts)
		if (l.fourcc == fourcc)
			return &l;
	return nullptr;
}

int bytes_per_pixel(uint32_t fourcc)
{
	return layout(fourcc)->bytes;
}

// Repeats the bits to fill 8; a missing channel is 255
static int widen(uint32_t v, int shift, int bits)
{
	if (!bits)
		return 255;
	int x = v >> shift & ((1 << bits) - 1), out = 0;
	for (int have = 0; have < 8; have += bits)
		out = out << bits | x;
	int extra = (8 + bits - 1) / bits * bits - 8;
	return out >> extra & 255;
}

Color unpack(uint32_t fourcc, uint32_t v)
{
	const Layout *l = layout(fourcc);
	return {widen(v, l->r, l->rn), widen(v, l->g, l->gn), widen(v, l->b, l->bn),
		widen(v, l->a, l->an)};
}

uint32_t pack(uint32_t fourcc, Color c)
{
	const Layout *l = layout(fourcc);
	uint32_t v = (uint32_t)(c.r >> (8 - l->rn)) << l->r |
		     (uint32_t)(c.g >> (8 - l->gn)) << l->g |
		     (uint32_t)(c.b >> (8 - l->bn)) << l->b;
	if (l->an)
		v |= (uint32_t)(c.a >> (8 - l->an)) << l->a;
	else if (l->bytes == 4)
		v |= 255u << l->a;
	return v;
}

static Color from_argb(uint32_t v)
{
	return unpack(DRM_FORMAT_ARGB8888, v);
}

static uint8_t *pixel(const etnablit_buffer &b, Planes p, int x, int y)
{
	return p.p[0] + (size_t)y * b.pitch[0] + (size_t)x * bytes_per_pixel(b.format);
}

static Color load(const etnablit_buffer &b, Planes p, int x, int y)
{
	uint32_t v = 0;
	memcpy(&v, pixel(b, p, x, y), bytes_per_pixel(b.format));
	return unpack(b.format, v);
}

static void store(const etnablit_buffer &b, Planes p, int x, int y, Color c)
{
	uint32_t v = pack(b.format, c);
	memcpy(pixel(b, p, x, y), &v, bytes_per_pixel(b.format));
}

// R, G, B, A or Y, U, V, 255
struct Raw {
	double c[4];
};

static Raw load_raw(const etnablit_buffer &b, Planes p, int x, int y)
{
	const uint8_t *row = p.p[0] + (size_t)y * b.pitch[0];
	int cy = y / 2, cx = x / 2;

	switch (b.format) {
	case DRM_FORMAT_NV12:
	case DRM_FORMAT_NV21: {
		const uint8_t *c = p.p[1] + (size_t)cy * b.pitch[1] + cx * 2;
		int swap = b.format == DRM_FORMAT_NV21;
		return {{(double)row[x], (double)c[swap], (double)c[!swap], 255}};
	}
	case DRM_FORMAT_YUV420:
	case DRM_FORMAT_YVU420: {
		int u = b.format == DRM_FORMAT_YUV420 ? 1 : 2, v = 3 - u;
		return {{(double)row[x], (double)p.p[u][(size_t)cy * b.pitch[u] + cx],
			 (double)p.p[v][(size_t)cy * b.pitch[v] + cx], 255}};
	}
	case DRM_FORMAT_YUYV:
		row += cx * 4;
		return {{(double)row[(x & 1) * 2], (double)row[1], (double)row[3], 255}};
	case DRM_FORMAT_UYVY:
		row += cx * 4;
		return {{(double)row[(x & 1) * 2 + 1], (double)row[0], (double)row[2], 255}};
	default: {
		Color c = load(b, p, x, y);
		return {{(double)c.r, (double)c.g, (double)c.b, (double)c.a}};
	}
	}
}

static int to_byte(double v)
{
	return (int)std::lround(std::clamp(v, 0.0, 255.0));
}

// The engine converts each pixel to 8 bit RGB before it filters
static Raw convert(const etnablit_layer &l, const Raw &r)
{
	if (layout(l.buffer->format))
		return r;

	bool bt709 = l.yuv == ETNABLIT_BT709_LIMITED;
	double kr = bt709 ? 0.2126 : 0.299, kb = bt709 ? 0.0722 : 0.114, kg = 1 - kr - kb;
	// values outside the limited range are cut off first
	double y = (std::clamp(r.c[0], 16.0, 235.0) - 16) * 255 / 219;
	double u = (std::clamp(r.c[1], 16.0, 240.0) - 128) * 255 / 224;
	double v = (std::clamp(r.c[2], 16.0, 240.0) - 128) * 255 / 224;
	auto byte = [](double x) { return (double)to_byte(x); };
	return {{byte(y + 2 * (1 - kr) * v),
		 byte(y - 2 * kb * (1 - kb) / kg * u - 2 * kr * (1 - kr) / kg * v),
		 byte(y + 2 * (1 - kb) * u), 255}};
}

// Weight of source pixel i for a sample at position p: a triangle, which gets
// wider when the image shrinks. An unscaled sample at a pixel centre hits one pixel.
static double weight(int i, double p, double scale)
{
	double reach = std::max(1.0, scale);
	return std::max(0.0, 1 - std::fabs(i + 0.5 - p) / reach);
}

static Color sample(const etnablit_layer &l, Planes src, double u, double v)
{
	const auto &c = l.crop;
	const etnablit_buffer &b = *l.buffer;
	double dw = l.dst.right - l.dst.left, dh = l.dst.bottom - l.dst.top;
	if (l.transform & ETNABLIT_ROT_90)
		std::swap(dw, dh);

	double sx = (c.right - c.left) / dw, sy = (c.bottom - c.top) / dh;
	double px = c.left + u * (c.right - c.left), py = c.top + v * (c.bottom - c.top);
	int x0 = std::floor(px - std::max(1.0, sx)), x1 = std::ceil(px + std::max(1.0, sx));
	int y0 = std::floor(py - std::max(1.0, sy)), y1 = std::ceil(py + std::max(1.0, sy));
	int left = std::floor(c.left), right = std::ceil(c.right) - 1;
	int top = std::floor(c.top), bottom = std::ceil(c.bottom) - 1;

	Raw sum = {};
	double total = 0;
	for (int y = y0; y <= y1; y++) {
		double wy = weight(y, py, sy);
		if (wy < 1e-6)
			continue;
		for (int x = x0; x <= x1; x++) {
			double w = wy * weight(x, px, sx);
			if (w < 1e-6)
				continue;
			// repeat the edge of the crop
			Raw r = convert(l, load_raw(b, src, std::clamp(x, left, right),
						    std::clamp(y, top, bottom)));
			for (int k = 0; k < 4; k++)
				sum.c[k] += w * r.c[k];
			total += w;
		}
	}
	for (double &k : sum.c)
		k /= total;
	return {to_byte(sum.c[0]), to_byte(sum.c[1]), to_byte(sum.c[2]), to_byte(sum.c[3])};
}

// The rounding of the 2D engine, measured on a GC1000
static int mul(int v, int k)
{
	return v * (k + (k >> 7)) >> 8;
}

// Two alphas multiplied. The engine rounds these differently; this is within 1 of it.
static int mul_alpha(int a, int b)
{
	int extra = a > 127 && b > 127 ? std::min(a, b) : a > 127 ? b : b > 127 ? a : 0;
	return (a * b + extra) >> 8;
}

static Color scale(Color c, int k)
{
	return {mul(c.r, k), mul(c.g, k), mul(c.b, k), c.a};
}

static Color blend(const etnablit_layer &l, Color s, Color d)
{
	if (l.blend == ETNABLIT_BLEND_NONE) {
		if (l.alpha == 255)
			return s;
		s.a = 255;
	}
	int pixel_alpha = s.a;
	s = scale(s, l.alpha);
	if (l.blend == ETNABLIT_BLEND_COVERAGE)
		s = scale(s, pixel_alpha);
	s.a = mul_alpha(pixel_alpha, l.alpha);

	int k = 255 - s.a;
	return {std::min(255, s.r + mul(d.r, k)), std::min(255, s.g + mul(d.g, k)),
		std::min(255, s.b + mul(d.b, k)), std::min(255, s.a + mul(d.a, k))};
}

void ref_background(const etnablit_frame &f, Planes target, const etnablit_rect &clip)
{
	for (int y = clip.top; y < clip.bottom; y++)
		for (int x = clip.left; x < clip.right; x++)
			store(*f.target, target, x, y, from_argb(f.background));
}

void ref_layer(const etnablit_frame &f, int layer, Planes source, Planes target,
	       const etnablit_rect &clip)
{
	const etnablit_layer &l = f.layers[layer];
	const etnablit_rect &d = l.dst;

	for (int y = std::max(clip.top, d.top); y < std::min(clip.bottom, d.bottom); y++) {
		for (int x = std::max(clip.left, d.left); x < std::min(clip.right, d.right); x++) {
			// position in the layer, 0 to 1, traced back through the transform
			double u = (x + 0.5 - d.left) / (d.right - d.left);
			double v = (y + 0.5 - d.top) / (d.bottom - d.top);
			if (l.transform & ETNABLIT_ROT_90) {
				double t = u;
				u = v;
				v = 1 - t;
			}
			if (l.transform & ETNABLIT_FLIP_X)
				u = 1 - u;
			if (l.transform & ETNABLIT_FLIP_Y)
				v = 1 - v;

			Color s = l.buffer ? sample(l, source, u, v) : from_argb(l.color);
			store(*f.target, target, x, y,
			      blend(l, s, load(*f.target, target, x, y)));
		}
	}
}

void ref_render(const etnablit_frame &f, const Planes *sources, Planes target)
{
	etnablit_rect all = {0, 0, (int)f.target->width, (int)f.target->height};

	ref_background(f, target, all);
	for (uint32_t i = 0; i < f.num_layers; i++)
		ref_layer(f, i, sources[i], target, all);
}
