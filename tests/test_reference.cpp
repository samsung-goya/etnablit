// SPDX-License-Identifier: GPL-2.0-or-later
// Checks the CPU renderer against results worked out by hand.
#include <cstring>

#include <drm/drm_fourcc.h>

#include "check.h"
#include "random_frame.h"
#include "reference.h"

static void formats()
{
	const Color c = {0xff, 0x82, 0x08, 0xff};
	const struct {
		uint32_t fourcc, value;
	} cases[] = {
		{DRM_FORMAT_ARGB8888, 0xffff8208}, {DRM_FORMAT_XRGB8888, 0xffff8208},
		{DRM_FORMAT_ABGR8888, 0xff0882ff}, {DRM_FORMAT_RGBA8888, 0xff8208ff},
		{DRM_FORMAT_BGRA8888, 0x0882ffff}, {DRM_FORMAT_RGB565, 0xfc01},
		{DRM_FORMAT_BGR565, 0x0c1f},	   {DRM_FORMAT_ARGB4444, 0xff80},
		{DRM_FORMAT_ABGR4444, 0xf08f},	   {DRM_FORMAT_ARGB1555, 0xfe01},
		{DRM_FORMAT_ABGR1555, 0x861f},
	};
	for (auto &t : cases) {
		uint32_t v = pack(t.fourcc, c);
		CHECK(v == t.value, "%.4s: %08x, expected %08x", (const char *)&t.fourcc, v,
		      t.value);
	}
	// every format must survive a round trip
	for (uint32_t f : kRgbFormats)
		for (uint32_t v = 0; v < 65536; v++) {
			uint32_t x = bytes_per_pixel(f) == 4 ? v * 65537u : v;
			uint32_t once = pack(f, unpack(f, x)), twice = pack(f, unpack(f, once));
			CHECK(once == twice, "%.4s %08x", (const char *)&f, x);
		}
	Color w = unpack(DRM_FORMAT_RGB565, 0xffff);
	CHECK(w.r == 255 && w.g == 255 && w.b == 255 && w.a == 255, "565 white");
}

// Renders one layer from a 4x2 ARGB image holding 1 to 8 onto a target of w x h
static void one_layer(etnablit_layer l, int w, int h, uint32_t *out, uint32_t background = 0)
{
	static uint32_t source[8] = {1, 2, 3, 4, 5, 6, 7, 8};
	etnablit_buffer s, t;
	lay_out(s, 4, 2, DRM_FORMAT_ARGB8888);
	lay_out(t, w, h, DRM_FORMAT_ARGB8888);
	t.pitch[0] = w * 4;

	l.buffer = &s;
	l.dst = {0, 0, w, h};
	if (!l.crop.right)
		l.crop = {0, 0, 4, 2};
	etnablit_frame f = {&t, background, &l, 1, false};
	Planes src = {{(uint8_t *)source}}, dst = {{(uint8_t *)out}};
	ref_render(f, &src, dst);
}

static void transforms()
{
	const struct {
		uint32_t transform;
		int w, h;
		uint32_t want[8];
	} cases[] = {
		{0, 4, 2, {1, 2, 3, 4, 5, 6, 7, 8}},
		{ETNABLIT_FLIP_X, 4, 2, {4, 3, 2, 1, 8, 7, 6, 5}},
		{ETNABLIT_FLIP_Y, 4, 2, {5, 6, 7, 8, 1, 2, 3, 4}},
		{ETNABLIT_ROT_180, 4, 2, {8, 7, 6, 5, 4, 3, 2, 1}},
		// clockwise: the bottom left pixel moves to the top left
		{ETNABLIT_ROT_90, 2, 4, {5, 1, 6, 2, 7, 3, 8, 4}},
		{ETNABLIT_ROT_270, 2, 4, {4, 8, 3, 7, 2, 6, 1, 5}},
		{ETNABLIT_ROT_90 | ETNABLIT_FLIP_X, 2, 4, {8, 4, 7, 3, 6, 2, 5, 1}},
		{ETNABLIT_ROT_90 | ETNABLIT_FLIP_Y, 2, 4, {1, 5, 2, 6, 3, 7, 4, 8}},
	};
	for (auto &c : cases) {
		uint32_t out[8] = {};
		etnablit_layer l = {};
		l.alpha = 255;
		l.transform = c.transform;
		one_layer(l, c.w, c.h, out);
		CHECK(!memcmp(out, c.want, sizeof(out)), "transform %u: %u %u %u %u %u %u %u %u",
		      c.transform, out[0], out[1], out[2], out[3], out[4], out[5], out[6], out[7]);
	}
}

static uint32_t solid(uint32_t color, etnablit_blend blend, int alpha, uint32_t below)
{
	uint32_t out;
	etnablit_buffer t;
	lay_out(t, 1, 1, DRM_FORMAT_ARGB8888);
	etnablit_layer l = {};
	l.color = color;
	l.blend = blend;
	l.alpha = alpha;
	l.dst = {0, 0, 1, 1};
	etnablit_frame f = {&t, below, &l, 1, false};
	Planes src = {}, dst = {{(uint8_t *)&out}};
	ref_render(f, &src, dst);
	return out;
}

static void blending()
{
	const struct {
		uint32_t color;
		etnablit_blend blend;
		int alpha;
		uint32_t below, want;
	} cases[] = {
		{0x12345678, ETNABLIT_BLEND_NONE, 255, 0xffffffff, 0x12345678},
		{0x00000000, ETNABLIT_BLEND_NONE, 255, 0xffffffff, 0x00000000},
		{0xff102030, ETNABLIT_BLEND_PREMULTIPLIED, 255, 0xffffffff, 0xff102030},
		{0x00000000, ETNABLIT_BLEND_PREMULTIPLIED, 255, 0xff112233, 0xff112233},
		{0xff102030, ETNABLIT_BLEND_COVERAGE, 255, 0xffffffff, 0xff102030},
		{0x00ffffff, ETNABLIT_BLEND_COVERAGE, 255, 0xff112233, 0xff112233},
		{0xffabcdef, ETNABLIT_BLEND_PREMULTIPLIED, 0, 0xff112233, 0xff112233},
		// half red over blue: 255*129>>8 = 128 and 255*127>>8 = 126
		{0xffff0000, ETNABLIT_BLEND_PREMULTIPLIED, 128, 0xff0000ff, 0xfe80007e},
		{0x80ff0000, ETNABLIT_BLEND_COVERAGE, 255, 0xff0000ff, 0xfe80007e},
		{0x80800000, ETNABLIT_BLEND_PREMULTIPLIED, 255, 0xff0000ff, 0xfe80007e},
		// NONE ignores the pixel's alpha once the layer is translucent
		{0x00ff0000, ETNABLIT_BLEND_NONE, 128, 0xff0000ff, 0xfe80007e},
	};
	for (auto &c : cases) {
		uint32_t v = solid(c.color, c.blend, c.alpha, c.below);
		CHECK(v == c.want, "%08x blend %d alpha %d over %08x: %08x, expected %08x",
		      c.color, c.blend, c.alpha, c.below, v, c.want);
	}
}

static void yuv()
{
	const struct {
		uint8_t y, u, v;
		etnablit_yuv matrix;
		int r, g, b;
	} cases[] = {
		{16, 128, 128, ETNABLIT_BT601_LIMITED, 0, 0, 0},
		{235, 128, 128, ETNABLIT_BT601_LIMITED, 255, 255, 255},
		{126, 128, 128, ETNABLIT_BT709_LIMITED, 128, 128, 128},
		{81, 90, 240, ETNABLIT_BT601_LIMITED, 255, 0, 0},
		{145, 54, 34, ETNABLIT_BT601_LIMITED, 0, 255, 0},
		{41, 240, 110, ETNABLIT_BT601_LIMITED, 0, 0, 255},
		{63, 102, 240, ETNABLIT_BT709_LIMITED, 255, 0, 0},
		{173, 42, 26, ETNABLIT_BT709_LIMITED, 0, 255, 0},
		{32, 240, 118, ETNABLIT_BT709_LIMITED, 0, 0, 255},
	};
	for (uint32_t format : kYuvFormats)
		for (auto &c : cases) {
			uint8_t data[256] = {}, out[4];
			etnablit_buffer s, t;
			lay_out(s, 2, 2, format);
			lay_out(t, 1, 1, DRM_FORMAT_ARGB8888);
			uint8_t *p1 = data + s.offset[1], *p2 = data + s.offset[2];
			for (int y = 0; y < 2; y++) {
				uint8_t *row = data + y * s.pitch[0];
				uint8_t yuyv[] = {c.y, c.u, c.y, c.v}, uyvy[] = {c.u, c.y, c.v, c.y};
				if (format == DRM_FORMAT_YUYV)
					memcpy(row, yuyv, 4);
				else if (format == DRM_FORMAT_UYVY)
					memcpy(row, uyvy, 4);
				else
					row[0] = row[1] = c.y;
			}
			switch (format) {
			case DRM_FORMAT_NV12: p1[0] = c.u; p1[1] = c.v; break;
			case DRM_FORMAT_NV21: p1[0] = c.v; p1[1] = c.u; break;
			case DRM_FORMAT_YUV420: p1[0] = c.u; p2[0] = c.v; break;
			case DRM_FORMAT_YVU420: p1[0] = c.v; p2[0] = c.u; break;
			}
			etnablit_layer l = {};
			l.buffer = &s;
			l.crop = {1, 1, 2, 2};
			l.dst = {0, 0, 1, 1};
			l.alpha = 255;
			l.yuv = c.matrix;
			etnablit_frame f = {&t, 0, &l, 1, false};
			Planes src = {{data, p1, p2}}, dst = {{out}};
			ref_render(f, &src, dst);
			CHECK(abs(out[2] - c.r) < 3 && abs(out[1] - c.g) < 3 &&
				      abs(out[0] - c.b) < 3 && out[3] == 255,
			      "%.4s yuv %d,%d,%d: rgb %d,%d,%d, expected %d,%d,%d",
			      (const char *)&format, c.y, c.u, c.v, out[2], out[1], out[0], c.r,
			      c.g, c.b);
		}
}

static void scaling()
{
	uint32_t source[4] = {0, 100, 200, 100}, out[8];
	etnablit_buffer s, t;
	lay_out(s, 4, 1, DRM_FORMAT_ARGB8888);
	etnablit_layer l = {};
	l.buffer = &s;
	l.alpha = 255;
	l.crop = {0, 0, 4, 1};
	Planes src = {{(uint8_t *)source}}, dst = {{(uint8_t *)out}};
	etnablit_frame f = {&t, 0, &l, 1, false};

	// twice as wide: samples a quarter pixel either side of each centre
	const uint32_t up[8] = {0, 25, 75, 125, 175, 175, 125, 100};
	lay_out(t, 8, 1, DRM_FORMAT_ARGB8888);
	l.dst = {0, 0, 8, 1};
	ref_render(f, &src, dst);
	CHECK(!memcmp(out, up, sizeof(up)), "up: %u %u %u %u %u %u %u %u", out[0], out[1],
	      out[2], out[3], out[4], out[5], out[6], out[7]);

	// half as wide: weights 1/8 3/8 3/8 1/8
	lay_out(t, 2, 1, DRM_FORMAT_ARGB8888);
	l.dst = {0, 0, 2, 1};
	ref_render(f, &src, dst);
	CHECK(out[0] == 63 && out[1] == 138, "down: %u %u", out[0], out[1]);
}

int main(int argc, char **argv)
{
	test_setup(argc, argv);
	formats();
	transforms();
	blending();
	yuv();
	scaling();
	return test_result();
}
