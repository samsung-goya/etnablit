// SPDX-License-Identifier: GPL-2.0-or-later
// Checks the generated commands, and that the checker itself notices mistakes.
#include "check.h"
#include "check_stream.h"
#include "emit.h"
#include "format.h"
#include "plan.h"
#include "random_frame.h"

using namespace eb2d;

static void checker_finds_mistakes()
{
	etnablit_buffer b;
	size_t size = lay_out(b, 64, 32, DRM_FORMAT_ARGB8888);
	const std::map<uint32_t, size_t> memory = {{7, size}};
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
		emit_layer(s, t, l, 7, &all, 1);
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
		emit_layer(s, t, l, 7, &all, 1);
		s.draw_begin(2);
		s.draw_rect(0, 0, 8, 8);
		s.draw_rect(8, 0, 16, 8);
		s.draw_end();
		s.end();
	});
	refused("was not flushed", [&](Stream &s) {
		s.begin();
		emit_fill(s, t, &all, 1, 0);
		emit_layer(s, t, l, 7, &all, 1);
		s.end();
	});
	refused("source outside", [&](Stream &s) {
		etnablit_buffer big = b;
		big.height = 40;
		l.buffer = &big;
		blit(s, 0);
		l.buffer = &b;
	});
	refused("bad stream size", [&](Stream &s) {
		good(s);
		s.words.push_back(0);
	});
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
		o.scaling = o.yuv = false;
		RandomFrame r(o, 200, 100);
		std::map<uint32_t, size_t> memory = {{1000, r.target_size}};
		std::vector<uint32_t> handles;
		for (size_t i = 0; i < r.layers.size(); i++) {
			handles.push_back(i);
			memory[i] = r.sizes[i];
		}
		std::vector<Stream> jobs = emit_frame(r.frame, 1000, handles.data());
		for (const Stream &s : jobs) {
			std::string e = check_stream(s, memory);
			CHECK(e.empty(), "frame %d: %s", n, e.c_str());
			largest = std::max(largest, s.words.size() * 4);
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
	etnablit_frame f = {&target, 0, bars.data(), ETNABLIT_MAX_LAYERS};
	std::vector<Stream> jobs = emit_frame(f, 0, handles.data());
	for (const Stream &s : jobs) {
		std::string e = check_stream(s, memory);
		CHECK(e.empty(), "bars: %s", e.c_str());
	}
	CHECK(jobs.size() > 1, "the bars fit into one job; make this test harder");
}

int main(int argc, char **argv)
{
	double seconds = test_setup(argc, argv);
	checker_finds_mistakes();
	random_fills(seconds);
	random_frames(seconds);
	return test_result();
}
