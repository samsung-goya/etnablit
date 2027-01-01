// SPDX-License-Identifier: GPL-2.0-or-later
// Checks the planner: limits, and that leaving out hidden parts changes no pixel.
#include <cmath>
#include <cstring>
#include <memory>

#include "check.h"
#include "format.h"
#include "plan.h"
#include "random_frame.h"
#include "reference.h"

using namespace eb2d;

static bool inside(const etnablit_rect &r, int x, int y)
{
	return x >= r.left && x < r.right && y >= r.top && y < r.bottom;
}

// Every step must cover exactly the pixels where its layer can be seen
// and say correctly where there is nothing below
static void check_coverage(const etnablit_frame &f, const std::vector<Step> &plan)
{
	const bool see_through = f.background == 0 ||
				 (f.background == 0xff000000 &&
				  unpack(f.target->format, 0).a == 255);
	int w = f.target->width, h = f.target->height, n = f.num_layers;
	std::vector<std::vector<uint8_t>> drawn(n + 1, std::vector<uint8_t>(w * h));
	std::vector<uint8_t> any(w * h);	// something was drawn
	int previous = -2;

	for (const Step &s : plan) {
		CHECK(s.layer > previous && s.layer < n, "layer %d after %d", s.layer, previous);
		CHECK(!s.rects.empty(), "empty step for layer %d", s.layer);
		previous = s.layer;
		CHECK(s.bare <= s.rects.size(), "bare");
		for (size_t i = 0; i < s.rects.size(); i++) {
			const etnablit_rect &r = s.rects[i];
			bool ok = r.left >= 0 && r.top >= 0 && r.left < r.right &&
				  r.top < r.bottom && r.right <= w && r.bottom <= h;
			CHECK(ok, "layer %d rect %d,%d-%d,%d outside %dx%d", s.layer, r.left, r.top,
			      r.right, r.bottom, w, h);
			if (!ok)
				return;
			for (int y = r.top; y < r.bottom; y++)
				for (int x = r.left; x < r.right; x++) {
					drawn[s.layer + 1][y * w + x]++;
					CHECK(any[y * w + x] == (i >= s.bare),
					      "layer %d at %d,%d is wrong about what is below",
					      s.layer, x, y);
					any[y * w + x] = 1;
				}
		}
	}
	for (int y = 0; y < h; y++)
		for (int x = 0; x < w; x++) {
			bool hidden = false, layers = false;
			for (int i = n - 1; i >= -1; i--) {
				bool here = i < 0 || (inside(f.layers[i].dst, x, y) &&
						      !is_invisible(f.layers[i]));
				// a see-through background is left out behind layers
				int want = here && !hidden && !(i < 0 && layers && see_through);
				layers |= here;
				int got = drawn[i + 1][y * w + x];
				CHECK(got == want, "layer %d at %d,%d drawn %d times, expected %d",
				      i, x, y, got, want);
				hidden |= here && i >= 0 && is_opaque(f.layers[i]);
			}
		}
}

// Every pixel that came out translucent, other than empty ones, must be in exactly one
// part, and an opaque screen must have none
static void check_translucent(const etnablit_frame &f, Planes drawn, int n)
{
	const int w = f.target->width, h = f.target->height;
	const std::vector<etnablit_rect> parts = translucent_parts(f);
	std::vector<uint8_t> times(w * h);

	for (const etnablit_rect &r : parts) {
		CHECK(r.left >= 0 && r.top >= 0 && r.right <= w && r.bottom <= h, "part outside");
		for (int y = r.top; y < r.bottom; y++)
			for (int x = r.left; x < r.right; x++)
				times[y * w + x]++;
	}
	for (int y = 0; y < h; y++)
		for (int x = 0; x < w; x++) {
			uint32_t v;
			memcpy(&v, drawn.p[0] + y * f.target->pitch[0] + x * 4, 4);
			const Color c = unpack(f.target->format, v);
			CHECK(times[y * w + x] <= 1, "frame %d: %d,%d in two parts", n, x, y);
			// opaque over opaque can round to 254
			CHECK(times[y * w + x] || c.a >= 254 || v == 0,
			      "frame %d: %d,%d is %08x but in no part", n, x, y, v);
		}
}

// With damage, the plan must be the same as without inside it, and empty elsewhere
static void check_damage(etnablit_frame f, int n)
{
	const int w = f.target->width, h = f.target->height;
	// How often each step draws each pixel, and last the correction for straight alpha
	auto paint = [&](const FramePlan &p) {
		std::vector<std::vector<int>> v(f.num_layers + 2, std::vector<int>(w * h));
		auto fill = [&](std::vector<int> &out, const etnablit_rect &r) {
			for (int y = r.top; y < r.bottom; y++)
				for (int x = r.left; x < r.right; x++)
					out[y * w + x]++;
		};
		for (const Step &s : p.steps)
			for (const etnablit_rect &r : s.rects)
				fill(v[s.layer + 1], r);
		for (const etnablit_rect &r : p.translucent)
			fill(v.back(), r);
		return v;
	};
	const auto whole = paint(plan_frame(f));

	std::vector<etnablit_rect> damage(pick(1, 4));
	for (etnablit_rect &d : damage) {
		d.left = pick(-3, w);
		d.top = pick(-3, h);
		d.right = d.left + pick(0, w);
		d.bottom = d.top + pick(0, h);
	}
	f.damage = damage.data();
	f.num_damage = damage.size();
	const auto part = paint(plan_frame(f));
	for (size_t i = 0; i < whole.size(); i++)
		for (int y = 0; y < h; y++)
			for (int x = 0; x < w; x++) {
				bool hit = false;
				for (const etnablit_rect &d : damage)
					hit |= inside(d, x, y);
				const int want = hit ? whole[i][y * w + x] : 0;
				CHECK(part[i][y * w + x] == want,
				      "frame %d with damage: %s %zu at %d,%d drawn %d times, expected %d",
				      n, i + 1 == whole.size() ? "correction" : "layer", i, x, y,
				      part[i][y * w + x], want);
			}
}

static void random_frames(double seconds)
{
	int n = 0, steps = 0;
	size_t most = 0;

	for (double end = now() + seconds; now() < end; n++) {
		FrameOptions o;
		o.max_layers = n % 10 ? 6 : ETNABLIT_MAX_LAYERS;
		RandomFrame r(o, 48, 32);
		std::vector<std::vector<uint8_t>> data(r.layers.size());
		std::vector<Planes> planes(r.layers.size());

		for (size_t i = 0; i < r.layers.size(); i++) {
			etnablit_verdict v = check_layer(r.layers[i]);
			CHECK(v == ETNABLIT_OK, "frame %d layer %zu refused: %d", n, i, v);
			if (!r.layers[i].buffer)
				continue;
			data[i].resize(r.sizes[i]);
			for (uint8_t &b : data[i])
				b = rand();
			for (int p = 0; p < 3; p++)
				planes[i].p[p] = data[i].data() + r.buffers[i].offset[p];
		}

		// starts as garbage, which must not show
		std::vector<uint8_t> whole(r.target_size, 0x5a), planned(r.target_size, 0x5a);
		Planes a = {{whole.data()}}, b = {{planned.data()}};
		ref_render(r.frame, planes.data(), a);

		std::vector<Step> plan = make_plan(r.frame);
		check_coverage(r.frame, plan);
		for (const Step &s : plan) {
			most = std::max(most, s.rects.size());
			for (size_t i = 0; i < s.rects.size(); i++) {
				const etnablit_rect &rect = s.rects[i];
				// drawing on nothing is the same as drawing on zeros
				etnablit_frame nothing = r.frame;
				nothing.background = 0;
				if (i < s.bare)
					ref_background(nothing, b, rect);
				if (s.layer < 0)
					ref_background(r.frame, b, rect);
				else
					ref_layer(r.frame, s.layer, planes[s.layer], b, rect);
			}
		}
		steps += plan.size();
		CHECK(whole == planned, "frame %d looks different when planned", n);
		if (r.frame.straight_alpha)
			check_translucent(r.frame, a, n);
		check_damage(r.frame, n);
	}
	printf("  %d frames, %d steps, at most %zu rectangles in one\n", n, steps, most);
}

static etnablit_layer opaque(etnablit_rect dst)
{
	etnablit_layer l = {};
	l.color = 0xff000000;
	l.dst = dst;
	l.alpha = 255;
	return l;
}

static void known_plans()
{
	etnablit_buffer t;
	lay_out(t, 1024, 600, DRM_FORMAT_XRGB8888);
	std::vector<etnablit_layer> l = {
		opaque({0, 0, 1024, 600}),	// wallpaper
		opaque({0, 25, 1024, 552}),	// app
		opaque({0, 0, 1024, 25}),	// status bar
		opaque({0, 552, 1024, 600}),	// navigation bar
	};
	etnablit_frame f = {&t, 0, l.data(), 4, false};
	std::vector<Step> p = make_plan(f);
	CHECK(p.size() == 3 && p[0].layer == 1, "the wallpaper is hidden: %zu steps", p.size());
	for (const Step &s : p)
		CHECK(s.rects.size() == 1, "layer %d in %zu parts", s.layer, s.rects.size());

	// a translucent window hides nothing and must not cut anything up
	l[3] = opaque({300, 200, 700, 400});
	l[3].alpha = 128;
	p = make_plan(f);
	size_t rects = 0;
	for (const Step &s : p)
		rects += s.rects.size();
	CHECK(p.size() == 4 && rects == 4, "translucent window: %zu steps, %zu rects", p.size(),
	      rects);

	// a hole in the middle leaves four rectangles
	l[3].alpha = 255;
	f.layers = &l[3];
	f.num_layers = 1;
	p = make_plan(f);
	CHECK(p.size() == 2 && p[0].rects.size() == 4, "hole: %zu rects", p[0].rects.size());

	f.num_layers = 0;
	p = make_plan(f);
	CHECK(p.size() == 1 && p[0].layer == -1 && p[0].rects.size() == 1, "empty frame");

	// nothing is painted behind a translucent layer on black
	l[0] = opaque({0, 0, 1024, 300});
	l[0].alpha = 100;
	f.layers = l.data();
	f.num_layers = 1;
	p = make_plan(f);
	CHECK(p.size() == 2 && p[0].rects.size() == 1 && p[0].rects[0].top == 300 && p[1].bare == 1,
	      "black background");
	f.background = 0xff000001;
	p = make_plan(f);
	CHECK(p.size() == 2 && p[0].rects[0].top == 0 && p[1].bare == 0, "other background");
	f.background = 0;

	// a UI over a video: opaque bars, a hole for the video, a translucent subtitle
	lay_out(t, 1024, 600, DRM_FORMAT_ARGB8888);
	l[0] = opaque({0, 0, 1024, 600});
	l[1] = opaque({0, 12, 1024, 588});
	l[1].color = 0;		// the hole; replaces what is below
	l[2] = opaque({300, 500, 700, 550});
	l[2].blend = ETNABLIT_BLEND_PREMULTIPLIED;
	l[2].color = 0x80402010;
	f.layers = l.data();
	f.num_layers = 2;
	CHECK(translucent_parts(f).empty(), "an empty hole needs no correction");
	f.num_layers = 3;
	std::vector<etnablit_rect> parts = translucent_parts(f);
	CHECK(parts.size() == 1 && parts[0].left == 300 && parts[0].top == 500 &&
	      parts[0].right == 700 && parts[0].bottom == 550, "subtitle: %zu parts",
	      parts.size());
	lay_out(t, 1024, 600, DRM_FORMAT_XRGB8888);

	// damage rects restrict drawing to the dirty regions only
	l[0] = opaque({0, 0, 1024, 600});
	f.layers = l.data();
	f.num_layers = 1;
	etnablit_rect dmg[2] = {{10, 20, 110, 120}, {500, 300, 600, 350}};
	f.damage = dmg;
	f.num_damage = 2;
	p = make_plan(f);
	CHECK(p.size() == 1 && p[0].layer == 0 && p[0].rects.size() == 2,
	      "damage rects: %zu steps, %zu rects", p.size(), p.empty() ? 0 : p[0].rects.size());
	f.damage = nullptr;
	f.num_damage = 0;

	// outside the target
	l[0] = opaque({2000, 0, 2100, 50});
	f.layers = l.data();
	f.num_layers = 1;
	CHECK(make_plan(f).size() == 1, "layer outside the target");
}

static void limits()
{
	etnablit_buffer good;
	lay_out(good, 64, 64, DRM_FORMAT_NV12);
	etnablit_buffer b = good;
	etnablit_layer base = {};
	base.buffer = &b;
	base.crop = {0, 0, 64, 64};
	base.dst = {0, 0, 64, 64};
	base.alpha = 255;

	auto expect = [&](const char *what, etnablit_verdict want, auto change) {
		etnablit_layer l = base;
		b = good;
		change(l);
		etnablit_verdict v = check_layer(l);
		CHECK(v == want, "%s: %d, expected %d", what, v, want);
	};
	expect("plain", ETNABLIT_OK, [](auto &) {});
	expect("format", ETNABLIT_BAD_FORMAT, [&](auto &) { b.format = DRM_FORMAT_R8; });
	expect("modifier", ETNABLIT_BAD_MODIFIER,
	       [&](auto &) { b.modifier = DRM_FORMAT_MOD_VIVANTE_TILED; });
	expect("pitch", ETNABLIT_BAD_PITCH, [&](auto &) { b.pitch[0] = 72; });
	expect("short pitch", ETNABLIT_BAD_PITCH, [&](auto &) { b.pitch[0] = 48; });
	expect("chroma pitch", ETNABLIT_BAD_PITCH, [&](auto &) { b.pitch[1] = 0; });
	expect("chroma pitch not from luma", ETNABLIT_BAD_PITCH,
	       [&](auto &) { b.pitch[1] += 16; });
	expect("tiny planar pitch", ETNABLIT_BAD_PITCH, [&](auto &l) {
		b.width = b.pitch[0] = b.pitch[1] = 16;
		l.crop.right = 16;
		l.dst.right = 16;
	});
	expect("offset", ETNABLIT_BAD_PITCH, [&](auto &) { b.offset[0] = 4; });
	expect("4x smaller", ETNABLIT_OK, [](auto &l) { l.dst = {0, 0, 16, 16}; });
	expect("16x smaller", ETNABLIT_OK, [](auto &l) { l.dst = {0, 0, 4, 4}; });
	expect("over 16x smaller", ETNABLIT_BAD_SCALE, [](auto &l) { l.dst = {0, 0, 3, 64}; });
	expect("rotated scale", ETNABLIT_BAD_SCALE, [](auto &l) {
		l.transform = ETNABLIT_ROT_90;
		l.crop.bottom = 16;	// 64 wide becomes 64 high
		l.dst = {0, 0, 16, 3};
	});
	expect("blend", ETNABLIT_BAD_BLEND, [](auto &l) { l.blend = (etnablit_blend)3; });
	expect("transform", ETNABLIT_BAD_TRANSFORM, [](auto &l) { l.transform = 8; });
	expect("full range", ETNABLIT_BAD_COLOR, [](auto &l) { l.yuv = ETNABLIT_YUV_OTHER; });
	expect("crop too big", ETNABLIT_BAD_BOUNDS, [](auto &l) { l.crop.right = 64.5f; });
	expect("crop NaN", ETNABLIT_BAD_BOUNDS, [](auto &l) { l.crop.left = NAN; });
	expect("empty", ETNABLIT_BAD_BOUNDS, [](auto &l) { l.dst.right = 0; });
	expect("huge", ETNABLIT_BAD_BOUNDS, [](auto &l) { l.dst.right = INT32_MAX; });
	expect("far away", ETNABLIT_BAD_BOUNDS,
	       [](auto &l) { l.dst = {INT32_MIN, 0, INT32_MAX, 9}; });
	expect("zero size", ETNABLIT_BAD_BOUNDS, [&](auto &) { b.width = 0; });

	etnablit_layer l = base;
	b = good;
	CHECK(is_unscaled(l), "same size");
	l.dst = {5, 5, 37, 69};
	CHECK(!is_unscaled(l), "half as wide");
	l.crop = {0, 0, 64, 32};
	CHECK(!is_unscaled(l), "swapped size without rotation");
	l.transform = ETNABLIT_ROT_90;
	CHECK(is_unscaled(l), "swapped size with rotation");
	l.crop = {0.5f, 0, 64.5f, 32};
	CHECK(!is_unscaled(l), "half a pixel off");
}

int main(int argc, char **argv)
{
	double seconds = test_setup(argc, argv);
	limits();
	known_plans();
	random_frames(seconds);
	return test_result();
}
