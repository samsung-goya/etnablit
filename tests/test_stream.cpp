// SPDX-License-Identifier: GPL-2.0-or-later
// Checks the generated commands, and that the checker itself notices mistakes.
#include "check.h"
#include "check_stream.h"
#include "emit.h"
#include "format.h"
#include "plan.h"
#include "random_frame.h"
#include "scale.h"

using namespace eb2d;

static void checker_finds_mistakes()
{
	etnablit_buffer b;
	size_t size = lay_out(b, 64, 32, DRM_FORMAT_ARGB8888);
	const std::map<uint32_t, size_t> memory = {{7, size}, {9, size}};
	const etnablit_rect all = {0, 0, 64, 32};
	const Target t = {&b, 7};

	auto refused = [&](const char *why, auto build) {
		Stream s;
		build(s);
		std::string e = check_stream(s, memory);
		CHECK(e.find(why) != std::string::npos, "got \"%s\", expected \"%s\"", e.c_str(),
		      why);
	};
	auto good = [&](Stream &s) {
		s.begin();
		emit_fill(s, t, &all, 1, 0);
		s.end();
	};
	{
		Stream s;
		good(s);
		std::string e = check_stream(s, memory);
		CHECK(e.empty(), "a correct job was refused: %s", e.c_str());
	}

	refused("without selecting", [&](Stream &s) {
		emit_fill(s, t, &all, 1, 0);
		s.end();
	});
	refused("without a flush", [&](Stream &s) {
		s.begin();
		emit_fill(s, t, &all, 1, 0);
	});
	refused("leaves the 2D pipe", [&](Stream &s) {
		s.begin();
		emit_fill(s, t, &all, 1, 0);
		s.flush();
	});
	refused("before a flush", [&](Stream &s) {
		s.begin();
		emit_fill(s, t, &all, 1, 0);
		s.state(VIVS_GL_PIPE_SELECT, 0);
	});
	refused("outside the clip", [&](Stream &s) {
		etnablit_rect r = {0, 0, 64, 33};
		s.begin();
		emit_fill(s, t, &r, 1, 0);
		s.end();
	});
	refused("outside the buffer", [&](Stream &s) {
		etnablit_buffer taller = b;
		taller.height = 33;
		etnablit_rect r = {0, 0, 64, 33};
		s.begin();
		emit_fill(s, {&taller, 7}, &r, 1, 0);
		s.end();
	});
	refused("empty rectangle", [&](Stream &s) {
		etnablit_rect r = {5, 5, 5, 6};
		s.begin();
		emit_fill(s, t, &r, 1, 0);
		s.end();
	});
	refused("unknown buffer", [&](Stream &s) {
		s.begin();
		emit_fill(s, {&b, 8}, &all, 1, 0);
		s.end();
	});
	refused("needs a buffer", [&](Stream &s) {
		good(s);
		s.relocs.clear();
	});
	refused("not marked as written", [&](Stream &s) {
		good(s);
		s.relocs[0].write = false;
	});
	refused("unknown register", [&](Stream &s) {
		good(s);
		s.state(VIVS_DE_DEST_ROTATION_HEIGHT, 0);
	});
	refused("cannot take a buffer", [&](Stream &s) {
		good(s);
		s.address(VIVS_DE_ROP, 7, 0, false);
	});
	refused("was not set", [&](Stream &s) {
		s.begin();
		s.state(VIVS_DE_DEST_CONFIG, 0);
		s.draw_begin(1);
		s.draw_rect(0, 0, 1, 1);
		s.draw_end();
		s.end();
	});
	refused("without its semaphore", [&](Stream &s) {
		good(s);
		s.words.push_back(VIV_FE_STALL_HEADER_OP_STALL);
		s.words.push_back(0x701);
	});
	refused("dummy writes", [&](Stream &s) {
		good(s);
		s.begin();
		s.draw_begin(1);
		s.draw_rect(0, 0, 1, 1);
		s.end();
	});
	refused("unknown command", [&](Stream &s) {
		good(s);
		s.words.push_back(0xf8000000);
		s.words.push_back(0);
	});
	etnablit_layer l = {};
	l.buffer = &b;
	l.crop = {0, 0, 64, 32};
	l.dst = all;
	l.alpha = 255;
	auto blit = [&](Stream &s, uint32_t angle) {
		s.begin();
		emit_layer(s, t, l, {0, {all}}, 9, 0);
		s.flush();
		s.state(VIVS_DE_ROT_ANGLE, angle);
		s.draw_begin(1);
		s.draw_rect(0, 0, 64, 32);
		s.draw_end();
		s.end();
	};
	refused("unsafe rotation", [&](Stream &s) { blit(s, 1 << 3); });
	refused("reads 64x32 at", [&](Stream &s) { blit(s, DE_ROT_MODE_ROT270); });
	refused("same source", [&](Stream &s) {
		s.begin();
		emit_layer(s, t, l, {0, {all}}, 9, 0);
		s.flush();
		s.draw_begin(2);
		s.draw_rect(0, 0, 8, 8);
		s.draw_rect(8, 0, 16, 8);
		s.draw_end();
		s.end();
	});
	refused("was not flushed", [&](Stream &s) {
		s.begin();
		emit_fill(s, t, &all, 1, 0);
		emit_layer(s, t, l, {0, {all}}, 9, 0);
		s.end();
	});
	refused("same cache line", [&](Stream &s) {
		etnablit_layer half = l;
		half.crop = {32, 0, 64, 32};
		half.dst = {0, 0, 32, 32};
		s.begin();
		emit_layer(s, t, half, {0, {half.dst}}, 7, 0);	// 7 is the target
		s.end();
	});
	refused("source outside", [&](Stream &s) {
		etnablit_buffer big = b;
		big.height = 40;
		l.buffer = &big;
		blit(s, 0);
		l.buffer = &b;
	});

	// Scaled layers. change: edits the job between setting up a pass and starting it
	etnablit_buffer video, output;
	const size_t video_size = lay_out(video, 64, 32, DRM_FORMAT_YUV420);
	const size_t output_size = lay_out(output, 40, 32, DRM_FORMAT_ARGB8888);
	l.buffer = &video;
	l.dst = {0, 0, 40, 32};
	auto filter = [&](const char *why, auto change) {
		const std::map<uint32_t, size_t> m = {{7, video_size}, {8, output_size},
						     {9, output_size}};
		Stream s;
		s.begin();
		emit_layer(s, {&output, 8}, l, {0, {l.dst}}, 7, 0);
		s.flush();
		change(s);
		s.state(VIVS_DE_VR_CONFIG, 0);
		s.end();
		std::string e = check_stream(s, m);
		CHECK(*why ? e.find(why) != std::string::npos : e.empty(),
		      "got \"%s\", expected \"%s\"", e.c_str(), why);
	};
	filter("", [](Stream &) {});
	filter("not flushed", [](Stream &s) { s.state(VIVS_DE_VR_CONFIG, 0); });
	filter("chroma cache", [](Stream &s) {
		s.state(VIVS_DE_VR_TARGET_WINDOW_HIGH, 40 | 16 << 16);
		s.state(VIVS_DE_VR_CONFIG, 0);
		s.states(VIVS_DE_VR_TARGET_WINDOW_LOW, {16 << 16, 40 | 32 << 16});
	});
	filter("not flushed", [](Stream &s) {
		s.state(VIVS_DE_VR_CONFIG, 0);
		s.address(VIVS_DE_SRC_ADDRESS, 8, 0, false);
		s.address(VIVS_DE_DEST_ADDRESS, 9, 0, true);
	});
	filter("do not match", [](Stream &s) {
		s.state(VIVS_DE_DEST_CONFIG, DE_FORMAT_A8R8G8B8 |
						     VIVS_DE_DEST_CONFIG_COMMAND_VER_FILTER_BLT);
	});
	filter("cannot rotate", [](Stream &s) { s.state(VIVS_DE_ROT_ANGLE, 4); });
	filter("row 0 adds up", [](Stream &s) { s.state(VIVS_DE_FILTER_KERNEL(2), 0); });
	filter("wrong axis", [](Stream &s) { s.state(VIVS_DE_STRETCH_FACTOR_HIGH, 1 << 15); });
	filter("bad scale", [](Stream &s) { s.state(VIVS_DE_STRETCH_FACTOR_LOW, 0); });
	filter("samples outside", [](Stream &s) {
		s.state(VIVS_DE_VR_SOURCE_ORIGIN_LOW, 2 << 16);
	});
	filter("source outside", [&](Stream &s) {
		s.address(VIVS_DE_VPLANE_ADDRESS, 7, video.offset[2] + 8, false);
	});
	filter("source outside", [](Stream &s) {
		s.state(VIVS_DE_VR_SOURCE_IMAGE_HIGH, 64 | 40 << 16);
	});
	filter("outside the clip", [](Stream &s) {
		s.state(VIVS_DE_VR_TARGET_WINDOW_HIGH, 41 | 32 << 16);
	});
	filter("bad chroma pitch", [](Stream &s) { s.state(VIVS_DE_VPLANE_STRIDE, 48); });
	filter("needs a buffer", [](Stream &s) { s.state(VIVS_DE_UPLANE_ADDRESS, 0); });
	refused("bad stream size", [&](Stream &s) {
		good(s);
		s.words.push_back(0);
	});
}

// Counts pixels written, which is what a frame costs
static uint64_t pixels(const etnablit_frame &f, const std::map<uint32_t, size_t> &memory)
{
	const uint32_t handles[] = {1, 1, 1, 1};
	const std::vector<Step> steps = make_plan(f);
	uint64_t n = 0;

	for (const Stream &s : emit_frame(f, steps, {0, handles, 2})) {
		std::vector<etnablit_rect> drawn;
		std::string e = check_stream(s, memory, &drawn);
		CHECK(e.empty(), "%s", e.c_str());
		for (const etnablit_rect &r : drawn)
			n += (uint64_t)(r.right - r.left) * (r.bottom - r.top);
	}
	return n;
}

// The fast paths must stay fast
static void costs()
{
	etnablit_buffer target, video, image;
	std::map<uint32_t, size_t> memory;
	memory[0] = lay_out(target, 1000, 600, DRM_FORMAT_XRGB8888);
	memory[1] = std::max(lay_out(video, 1200, 700, DRM_FORMAT_NV12),
			     lay_out(image, 1200, 700, DRM_FORMAT_ARGB8888));
	memory[2] = 16 << 20;

	etnablit_layer l = {};
	l.dst = {0, 0, 1000, 600};
	l.alpha = 255;
	l.blend = ETNABLIT_BLEND_PREMULTIPLIED;
	etnablit_frame f = {&target, 0xff000000, &l, 1, false};
	const uint64_t all = 1000 * 600;
	auto expect = [&](const char *what, const etnablit_buffer &b, float w, float h,
			  uint32_t transform, uint64_t want) {
		l.buffer = &b;
		l.crop = {0, 0, w, h};
		l.transform = transform;
		uint64_t got = pixels(f, memory);
		CHECK(got == want, "%s: %llu pixels, expected %llu", what,
		      (unsigned long long)got, (unsigned long long)want);
	};
	expect("blend over black", image, 1000, 600, 0, all);
	expect("unscaled video", video, 1000, 600, 0, all);
	expect("video scaled one way", video, 1200, 600, 0, all);
	expect("video scaled both ways", video, 1200, 700, 0, 1000 * 700 + all);
	expect("flipped video", video, 1000, 600, ETNABLIT_FLIP_X, all + all);
	f.background = 0xff0000ff;
	expect("blend over blue", image, 1000, 600, 0, all + all);

	// 8x and 16x multi-pass downscaling + dither + damage
	etnablit_buffer big;
	memory[1] = lay_out(big, 1280, 720, DRM_FORMAT_NV12);
	l.buffer = &big;
	l.crop = {0, 0, 1280, 720};
	l.dst = {0, 0, 80, 45};	// 16x downscale
	l.transform = 0;
	f.background = 0;
	f.dither = true;
	etnablit_rect dmg = {0, 0, 80, 45};
	f.damage = &dmg;
	f.num_damage = 1;
	PreparedFrame prep = prepare_frame(f);
	memory[2] = prep.scratch_size;
	const uint32_t h[] = {1};
	for (const Stream &s : emit_prepared(f, prep, {0, h, 2, true})) {
		std::string e = check_stream(s, memory);
		CHECK(e.empty(), "16x downscale: %s", e.c_str());
	}

	// Opt-in fast_scale (STRETCH_BLT) uses 0 scratch bytes on RGB layers
	memory[1] = lay_out(image, 1200, 700, DRM_FORMAT_ARGB8888);
	l.buffer = &image;
	l.crop = {0, 0, 1200, 700};
	l.dst = {0, 0, 1000, 600};
	f.damage = nullptr;
	f.num_damage = 0;
	f.fast_scale = true;
	prep = prepare_frame(f, true);
	CHECK(prep.scratch_size == 0, "fast_scale should need 0 scratch, got %zu",
	      prep.scratch_size);
	for (const Stream &s : emit_prepared(f, prep, {0, h, 0, true, nullptr, true})) {
		std::string e = check_stream(s, memory);
		CHECK(e.empty(), "fast_scale: %s", e.c_str());
	}

	// The same for one of two layers. Only the other one passes through the scratch.
	std::vector<etnablit_layer> two = {l, l};
	two[0].dst = {0, 0, 1000, 300};
	two[1].dst = {0, 300, 1000, 600};
	two[0].fast_scale = true;
	f.fast_scale = false;
	f.layers = two.data();
	f.num_layers = 2;
	prep = prepare_frame(f, true);
	CHECK(prep.scalings.size() == 2 && prep.scalings[0].passes.empty() &&
	      !prep.scalings[1].passes.empty(), "fast_scale must apply to one layer only");
	const size_t filtered = prep.scratch_size;
	memory[2] = filtered;
	const uint32_t both[] = {1, 1};
	for (const Stream &s : emit_prepared(f, prep, {0, both, 2, true, nullptr, true})) {
		std::string e = check_stream(s, memory);
		CHECK(e.empty(), "fast_scale for one layer: %s", e.c_str());
	}
	two[1].fast_scale = true;
	CHECK(filtered && !prepare_frame(f, true).scratch_size, "both stretched");
	// a GPU without the feature filters them
	CHECK(prepare_frame(f, false).scratch_size, "no FAST_SCALER");
}

static bool same(const std::vector<etnablit_rect> &a, const std::vector<etnablit_rect> &b)
{
	return std::equal(a.begin(), a.end(), b.begin(), b.end(), [](auto &x, auto &y) {
		return x.left == y.left && x.top == y.top && x.right == y.right &&
		       x.bottom == y.bottom;
	});
}

// Fills the background and solid parts of random frames
static void random_fills(double seconds)
{
	int n = 0;
	size_t largest = 0;

	for (double end = now() + seconds; now() < end; n++) {
		FrameOptions o;
		o.max_layers = ETNABLIT_MAX_LAYERS;
		RandomFrame r(o, 1024, 600);
		std::vector<etnablit_rect> want, drawn;
		Stream s;

		s.begin();
		for (const Step &step : make_plan(r.frame)) {
			s.flush();
			emit_fill(s, {&r.target, 1}, step.rects.data(), step.rects.size(), 0);
			want.insert(want.end(), step.rects.begin(), step.rects.end());
		}
		s.end();
		std::string e = check_stream(s, {{1, r.target_size}}, &drawn);
		CHECK(e.empty(), "frame %d: %s", n, e.c_str());
		CHECK(same(want, drawn), "frame %d: not all rectangles drawn", n);
		largest = std::max(largest, s.words.size() * 4);
	}
	printf("  %d jobs, at most %zu bytes\n", n, largest);

	// more rectangles than one draw command can hold
	etnablit_buffer b;
	size_t size = lay_out(b, 1000, 1, DRM_FORMAT_RGB565);
	std::vector<etnablit_rect> many, drawn;
	for (int i = 0; i < 1000; i++)
		many.push_back({i, 0, i + 1, 1});
	Stream s;
	s.begin();
	emit_fill(s, {&b, 1}, many.data(), many.size(), 0);
	s.end();
	std::string e = check_stream(s, {{1, size}}, &drawn);
	CHECK(e.empty(), "1000 rectangles: %s", e.c_str());
	CHECK(same(many, drawn), "1000 rectangles: %zu drawn", drawn.size());
}

// Whole frames, as compose() sends them
static void random_frames(double seconds)
{
	int n = 0, split = 0;
	size_t largest = 0;

	for (double end = now() + seconds; now() < end; n++) {
		FrameOptions o;
		o.max_layers = ETNABLIT_MAX_LAYERS;
		RandomFrame r(o, 200, 100);
		std::map<uint32_t, size_t> memory = {{1000, r.target_size}};
		std::vector<uint32_t> handles;
		for (size_t i = 0; i < r.layers.size(); i++) {
			handles.push_back(i);
			memory[i] = r.sizes[i];
		}
		const std::vector<Step> steps = make_plan(r.frame);
		memory[1001] = scratch_size(r.frame, steps);
		std::vector<Stream> jobs = emit_frame(r.frame, steps,
						      {1000, handles.data(), 1001});
		std::vector<etnablit_rect> drawn;
		for (const Stream &s : jobs) {
			std::vector<etnablit_rect> part;
			std::string e = check_stream(s, memory, &part);
			CHECK(e.empty(), "frame %d: %s", n, e.c_str());
			drawn.insert(drawn.end(), part.begin(), part.end());
			largest = std::max(largest, s.words.size() * 4);
		}
		// every planned rectangle in order, maybe split into vertical strips or with
		// work in scratch in between
		auto at = drawn.begin();
		for (const Step &step : steps)
			for (const etnablit_rect &want : step.rects) {
				bool found = false;
				while (at != drawn.end()) {
					if (at->left == want.left && at->top == want.top &&
					    at->bottom == want.bottom && at->right <= want.right) {
						auto cur = at;
						int32_t covered = want.left;
						while (cur != drawn.end() &&
						       cur->left == covered &&
						       cur->top == want.top &&
						       cur->bottom == want.bottom &&
						       cur->right <= want.right) {
							covered = cur->right;
							cur++;
							if (covered == want.right)
								break;
						}
						if (covered == want.right) {
							at = cur;
							found = true;
							break;
						}
					}
					at++;
				}
				CHECK(found, "frame %d: a rectangle is missing", n);
			}
		// then the correction for straight alpha
		if (r.frame.straight_alpha) {
			const std::vector<etnablit_rect> want = translucent_parts(r.frame);
			const size_t left = drawn.end() - at;
			CHECK(left >= want.size() &&
			      same({drawn.end() - std::min(left, want.size()), drawn.end()}, want),
			      "frame %d: the correction is missing", n);
		}
		split += jobs.size() > 1;
	}
	printf("  %d frames, at most %zu bytes per job, %d in several jobs\n", n, largest, split);

	// Crossing opaque bars cut each other into as many pieces as possible
	etnablit_buffer target, source;
	std::map<uint32_t, size_t> memory;
	memory[0] = lay_out(target, 1024, 600, DRM_FORMAT_XRGB8888);
	memory[1] = lay_out(source, 1024, 600, DRM_FORMAT_ARGB8888);
	std::vector<etnablit_layer> bars(ETNABLIT_MAX_LAYERS);
	std::vector<uint32_t> handles(ETNABLIT_MAX_LAYERS, 1);
	for (int i = 0; i < ETNABLIT_MAX_LAYERS; i++) {
		etnablit_layer &l = bars[i];
		l = {};
		l.alpha = 255;
		l.buffer = &source;
		l.dst = i < 8 ? etnablit_rect{0, 0, 1024, 600}
		      : i % 2 ? etnablit_rect{i * 30, 0, i * 30 + 10, 600}
			      : etnablit_rect{0, i * 18, 1024, i * 18 + 6};
		l.blend = i < 8 ? ETNABLIT_BLEND_PREMULTIPLIED : ETNABLIT_BLEND_NONE;
		l.crop = {0, 0, (float)(l.dst.right - l.dst.left),
			  (float)(l.dst.bottom - l.dst.top)};
	}
	etnablit_frame f = {&target, 0, bars.data(), ETNABLIT_MAX_LAYERS, false};
	std::vector<Stream> jobs = emit_frame(f, make_plan(f), {0, handles.data(), 0});
	for (const Stream &s : jobs) {
		std::string e = check_stream(s, memory);
		CHECK(e.empty(), "bars: %s", e.c_str());
	}
	CHECK(jobs.size() > 1, "the bars fit into one job; make this test harder");
}

// The engine reads row 32 - r backwards for the second half of a pixel, so the
// middle row must be the same both ways
static void kernels()
{
	for (uint32_t step = 1; step <= 4 << 16; step += 777) {
		int16_t k[kFilterRows][kFilterTaps];
		filter_kernel(step, k);
		for (int r = 0; r < kFilterRows; r++) {
			int sum = 0, low = 0;
			for (int t = 0; t < kFilterTaps; t++)
				sum += k[r][t], low = std::min<int>(low, k[r][t]);
			CHECK(sum == kFilterOne && !low, "step %u row %d: sum %d, lowest %d",
			      step, r, sum, low);
		}
		for (int t = 0; t < kFilterTaps; t++)
			CHECK(k[16][t] == k[16][kFilterTaps - 1 - t], "step %u is lopsided", step);
		CHECK(step > 1 << 16 || k[16][4] == kFilterOne, "step %u blurs", step);
	}
}

int main(int argc, char **argv)
{
	double seconds = test_setup(argc, argv);
	checker_finds_mistakes();
	kernels();
	costs();
	random_fills(seconds);
	random_frames(seconds);
	return test_result();
}
