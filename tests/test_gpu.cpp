// SPDX-License-Identifier: GPL-2.0-or-later
// Runs on the tablet. Usage: test_gpu [seconds per stress test]
#include <cerrno>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <memory>
#include <vector>

#include <drm/drm_fourcc.h>
#include <sys/mman.h>
#include <unistd.h>

#include "check.h"
#include "device.h"
#include "etnablit.h"
#include "plan.h"
#include "random_frame.h"
#include "reference.h"

using namespace eb2d;

static Device allocator;

struct Image {
	etnablit_buffer b = {};
	uint8_t *map = nullptr;
	uint32_t handle = 0;
	size_t size = 0;

	Image(const etnablit_buffer &layout, size_t bytes) : b(layout), size(bytes)
	{
		if (allocator.alloc(size, &handle) || allocator.export_fd(handle, &b.fd[0]) ||
		    allocator.map(handle, size, (void **)&map)) {
			printf("out of memory\n");
			exit(1);
		}
	}
	Image(uint32_t w, uint32_t h, uint32_t format) : Image(make_layout(w, h, format)) {}
	Image(const Image &) = delete;
	~Image()
	{
		munmap(map, size);
		close(b.fd[0]);
		allocator.close_handle(handle);
	}
	Planes planes() const { return {{map, map + b.offset[1], map + b.offset[2]}}; }
	void randomize()
	{
		allocator.cpu_begin(handle, true);
		for (size_t i = 0; i + 4 <= size; i += 4)
			*(uint32_t *)(map + i) = (uint32_t)rand() * 2654435761u;
		allocator.cpu_end(handle);
	}
	void set(uint8_t v)
	{
		allocator.cpu_begin(handle, true);
		memset(map, v, size);
		allocator.cpu_end(handle);
	}

private:
	static std::pair<etnablit_buffer, size_t> make_layout(uint32_t w, uint32_t h, uint32_t f)
	{
		etnablit_buffer b;
		size_t size = lay_out(b, w, h, f);
		return {b, size};
	}
	Image(const std::pair<etnablit_buffer, size_t> &l) : Image(l.first, l.second) {}
};

static etnablit *open_or_die()
{
	etnablit *eb;
	int ret = etnablit_open(nullptr, &eb);
	if (ret) {
		printf("open: %s\n", strerror(-ret));
		exit(1);
	}
	return eb;
}

static const char *name(uint32_t fourcc)
{
	static char text[4][5];
	static int next;
	char *s = text[next++ & 3];
	memcpy(s, &fourcc, 4);
	return s;
}

static uint32_t load_pixel(const uint8_t *p, uint32_t format)
{
	uint32_t v = 0;
	memcpy(&v, p, bytes_per_pixel(format));
	return v;
}

// Counts wrong pixels: the colour inside r, the byte `old` outside it
static int wrong(Image &im, const etnablit_rect &r, uint32_t argb, uint8_t old)
{
	const uint32_t f = im.b.format, bytes = bytes_per_pixel(f);
	// unused bits may hold anything
	const uint32_t mask = pack(f, {255, 255, 255, 255}) &
			      ~(bytes == 4 ? pack(f, {0, 0, 0, 0}) : 0);
	const uint32_t want = pack(f, unpack(DRM_FORMAT_ARGB8888, argb));
	int bad = 0;

	allocator.cpu_begin(im.handle, false);
	for (int y = 0; y < (int)im.b.height; y++)
		for (int x = 0; x < (int)im.b.width; x++) {
			uint32_t v = load_pixel(im.map + y * im.b.pitch[0] + x * bytes, f);
			bool in = x >= r.left && x < r.right && y >= r.top && y < r.bottom;
			uint32_t outside = (old * 0x01010101u) & (bytes == 2 ? 0xffff : ~0u);
			if ((in ? (v ^ want) & mask : v ^ outside) && !bad++ && failures < 20)
				printf("  %s (%d,%d) is %08x, expected %08x\n", name(f), x, y, v,
				       in ? want & mask : outside);
		}
	allocator.cpu_end(im.handle);
	return bad;
}

static void fill_formats()
{
	etnablit *eb = open_or_die();
	for (uint32_t f : kRgbFormats) {
		Image im(131, 67, f);
		for (uint32_t c : {0xff4080c0u, 0x00000000u, 0xffffffffu, 0x80123456u}) {
			im.set(0xa5);
			int ret = etnablit_fill(eb, &im.b, nullptr, c, nullptr);
			CHECK(!ret, "%s: %s", name(f), strerror(-ret));
			int bad = wrong(im, {0, 0, 131, 67}, c, 0xa5);
			CHECK(!bad, "%s colour %08x: %d wrong pixels", name(f), c, bad);
		}
	}
	etnablit_close(eb);
}

static void fill_random_rects(double seconds)
{
	etnablit *eb = open_or_die();
	int n = 0;
	for (double end = now() + seconds; now() < end; n++) {
		uint32_t f = kRgbFormats[pick(0, 13)];
		int w = 1 + rand() % 200, h = 1 + rand() % 100;
		Image im(w, h, f);
		etnablit_rect r;
		r.left = rand() % w;
		r.top = rand() % h;
		r.right = r.left + 1 + rand() % (w - r.left);
		r.bottom = r.top + 1 + rand() % (h - r.top);
		uint32_t c = (uint32_t)rand() * 2654435761u;
		im.set(n);
		int ret = etnablit_fill(eb, &im.b, &r, c, nullptr);
		CHECK(!ret, "%s", strerror(-ret));
		int bad = wrong(im, r, c, n);
		CHECK(!bad, "%s %dx%d rect %d,%d-%d,%d: %d wrong", name(f), w, h, r.left, r.top,
		      r.right, r.bottom, bad);
	}
	etnablit_close(eb);
	printf("  %d rectangles\n", n);
}

// Jobs from different contexts must not end up in each other's memory
static void contexts_are_separate(double seconds)
{
	const int N = 4;
	const etnablit_rect all = {0, 0, 128, 64};
	etnablit *eb[N];
	Image *im[N];
	uint32_t colour[N];
	int n = 0, opened = N;

	for (int i = 0; i < N; i++) {
		eb[i] = open_or_die();
		im[i] = new Image(128, 64, DRM_FORMAT_ARGB8888);
		colour[i] = i;
		CHECK(!etnablit_fill(eb[i], &im[i]->b, nullptr, i, nullptr), "fill");
	}
	for (double end = now() + seconds; now() < end; n++) {
		int k = rand() % N;
		if (rand() % 8 == 0) {	// a new process starts
			// The kernel keeps a context (of 512) until every buffer it used is
			// gone, so the buffer has to be replaced too.
			etnablit_close(eb[k]);
			delete im[k];
			eb[k] = open_or_die();
			im[k] = new Image(128, 64, DRM_FORMAT_ARGB8888);
			opened++;
		}
		colour[k] = 0x01000000u + n;
		CHECK(!etnablit_fill(eb[k], &im[k]->b, nullptr, colour[k], nullptr), "fill");
		for (int i = 0; i < N; i++) {
			int bad = wrong(*im[i], all, colour[i], 0);
			CHECK(!bad, "job %d in context %d: %d wrong pixels in %d", n, k, bad, i);
		}
	}
	for (int i = 0; i < N; i++) {
		etnablit_close(eb[i]);
		delete im[i];
	}
	printf("  %d jobs, %d contexts\n", n, opened);
}

static void bad_arguments()
{
	etnablit *eb = open_or_die();
	Image im(64, 64, DRM_FORMAT_ARGB8888);
	auto refused = [&](etnablit_buffer b, etnablit_rect r) {
		return etnablit_fill(eb, &b, &r, 0, nullptr) == -EINVAL;
	};
	etnablit_rect ok = {0, 0, 64, 64};
	etnablit_buffer b = im.b;
	CHECK(refused(b, {0, 0, 65, 64}), "too wide");
	CHECK(refused(b, {-1, 0, 64, 64}), "negative");
	CHECK(refused(b, {5, 5, 5, 9}), "empty");
	b.pitch[0] = 250;
	CHECK(refused(b, ok), "pitch");
	b = im.b;
	b.format = DRM_FORMAT_NV12;
	CHECK(refused(b, ok), "format");
	b = im.b;
	b.modifier = DRM_FORMAT_MOD_VIVANTE_TILED;
	CHECK(refused(b, ok), "modifier");
	// larger than the memory behind it
	b = im.b;
	b.height = 4096;
	CHECK(refused(b, {0, 0, 64, 4096}), "past the end of the target");

	etnablit_layer l = {};
	l.buffer = &b;
	l.crop = {0, 0, 64, 64};
	l.dst = ok;
	l.alpha = 255;
	l.acquire_fence = -1;
	etnablit_frame f = {&im.b, 0, &l, 1, false};
	CHECK(etnablit_can_compose(eb, &f, nullptr), "the description alone looks fine");
	CHECK(etnablit_compose(eb, &f, nullptr) == -EINVAL, "past the end of a layer");
	b = im.b;
	l.dst.right = 3;	// more than 16 to 1
	enum etnablit_verdict v = ETNABLIT_OK;
	CHECK(!etnablit_can_compose(eb, &f, &v) && v == ETNABLIT_BAD_SCALE, "scaling: %d", v);
	CHECK(etnablit_compose(eb, &f, nullptr) == -EINVAL, "scaling");
	l.dst = ok;
	// the last chroma plane is cut off
	etnablit_buffer yuv;
	size_t yuv_size = lay_out(yuv, 64, 64, DRM_FORMAT_YUV420);
	Image small(yuv, yuv_size);
	small.b.offset[2] += 16384;
	l.buffer = &small.b;
	CHECK(etnablit_can_compose(eb, &f, nullptr), "the description alone looks fine");
	CHECK(etnablit_compose(eb, &f, nullptr) == -EINVAL, "past the end of a chroma plane");
	l.buffer = &b;
	l.acquire_fence = im.b.fd[0];	// not a fence
	CHECK(etnablit_compose(eb, &f, nullptr) < 0, "a bad fence must be an error");
	std::vector<etnablit_layer> many(ETNABLIT_MAX_LAYERS + 1, l);
	f.layers = many.data();
	f.num_layers = many.size();
	CHECK(!etnablit_can_compose(eb, &f, nullptr), "too many layers");
	etnablit_close(eb);
}

// Largest difference per channel
struct Difference {
	int color = 0, alpha = 0;
	int x = 0, y = 0;	// of the first wrong pixel
	uint32_t got = 0, want = 0;
	int count = 0;		// pixels beyond the tolerance
	double mean = 0;	// signed, over all colour channels
};

// An error of one can change a 4 bit channel by a whole step, which is 17
static int steps(int tolerance, int bits)
{
	return bits ? tolerance * (255 / ((1 << bits) - 1)) + (tolerance && bits < 8) : 255;
}

// Tolerances are in units of 8 bit colour, before rounding to the target's format.
// straight: the image has straight alpha, but `want` does not. They are compared as the
// display would show them, because dividing by a low alpha enlarges any difference.
static Difference compare(const Image &im, const std::vector<uint8_t> &want, int color_tolerance,
			  int alpha_tolerance, bool straight = false)
{
	const uint32_t f = im.b.format, bytes = bytes_per_pixel(f);
	const Color low = unpack(f, 0);		// 255 where a channel is missing
	const int alpha_bits = low.a ? 0 : bytes == 4 ? 8 : unpack(f, 0x1000).a ? 4 : 1;
	const int color_bits = bytes == 4 ? 8 : alpha_bits == 4 || f == DRM_FORMAT_XRGB4444 ? 4 : 5;
	Difference d;

	color_tolerance = steps(color_tolerance, color_bits);
	alpha_tolerance = steps(alpha_tolerance, alpha_bits);
	allocator.cpu_begin(im.handle, false);
	for (int y = 0; y < (int)im.b.height; y++)
		for (int x = 0; x < (int)im.b.width; x++) {
			size_t at = y * im.b.pitch[0] + x * bytes;
			uint32_t v = load_pixel(im.map + at, f);
			uint32_t w = load_pixel(want.data() + at, f);
			Color a = unpack(f, v), b = unpack(f, w);
			if (straight) {
				for (int *k : {&a.r, &a.g, &a.b})
					*k = (*k * a.a + 127) / 255;
				// colours above alpha cannot be stored that way
				for (int *k : {&b.r, &b.g, &b.b})
					*k = std::min(*k, b.a);
			}
			int c = std::max({abs(a.r - b.r), abs(a.g - b.g), abs(a.b - b.b)});
			int alpha = abs(a.a - b.a);
			d.color = std::max(d.color, c);
			d.alpha = std::max(d.alpha, alpha);
			d.mean += a.r - b.r + a.g - b.g + a.b - b.b;
			if ((c > color_tolerance || alpha > alpha_tolerance) && !d.count++)
				d.x = x, d.y = y, d.got = v, d.want = w;
		}
	allocator.cpu_end(im.handle);
	d.mean /= 3.0 * im.b.width * im.b.height;
	return d;
}

// Draws the frame on the GPU and the CPU. images[i] holds layer i, or nullptr.
static Difference run(etnablit *eb, etnablit_frame f, const std::vector<Image *> &images,
		      int color_tolerance, int alpha_tolerance)
{
	Image target(*f.target, f.target->pitch[0] * f.target->height);
	std::vector<uint8_t> want(target.size);
	std::vector<Planes> planes;

	target.set(0x5a);
	f.target = &target.b;
	int ret = etnablit_compose(eb, &f, nullptr);
	CHECK(!ret, "compose: %s", strerror(-ret));

	for (Image *im : images) {
		if (im)
			allocator.cpu_begin(im->handle, false);
		planes.push_back(im ? im->planes() : Planes{});
	}
	ref_render(f, planes.data(), {{want.data()}});
	for (Image *im : images)
		if (im)
			allocator.cpu_end(im->handle);
	// the engine's division is up to 3 off
	return compare(target, want, color_tolerance + (f.straight_alpha ? 3 : 0),
		       alpha_tolerance, f.straight_alpha);
}

static Difference one_layer(etnablit *eb, uint32_t target_format, Image &source,
			    etnablit_layer l, uint32_t background, int color_tolerance = 0,
			    int alpha_tolerance = 0)
{
	int w = source.b.width, h = source.b.height;
	etnablit_buffer t;

	if (l.transform & ETNABLIT_ROT_90)
		std::swap(w, h);
	lay_out(t, w + 5, h + 3, target_format);
	l.buffer = &source.b;
	l.crop = {0, 0, (float)source.b.width, (float)source.b.height};
	l.dst = {2, 1, 2 + w, 1 + h};
	l.acquire_fence = -1;
	etnablit_frame f = {&t, background, &l, 1, false};
	return run(eb, f, {&source}, color_tolerance, alpha_tolerance);
}

#define CHECK_SAME(d, ...)                                                             \
	do {                                                                           \
		if ((d).count) {                                                       \
			CHECK(false, __VA_ARGS__);                                     \
			if (failures < 20)                                             \
				printf("  %d pixels, first (%d,%d) %08x expected "     \
				       "%08x, largest error %d, alpha %d\n",           \
				       (d).count, (d).x, (d).y, (d).got, (d).want,     \
				       (d).color, (d).alpha);                          \
		}                                                                      \
	} while (0)

static void layer_formats()
{
	etnablit *eb = open_or_die();
	etnablit_layer l = {};
	l.alpha = 255;
	for (uint32_t from : kRgbFormats)
		for (uint32_t to : kRgbFormats) {
			Image source(67, 41, from);
			source.randomize();
			Difference d = one_layer(eb, to, source, l, 0xff204060);
			CHECK_SAME(d, "%s to %s", name(from), name(to));
		}
	etnablit_close(eb);
}

static void layer_transforms()
{
	etnablit *eb = open_or_die();
	etnablit_layer l = {};
	l.alpha = 255;
	for (uint32_t format : {DRM_FORMAT_ARGB8888, DRM_FORMAT_RGB565})
		for (l.transform = 0; l.transform < 8; l.transform++) {
			Image source(67, 41, format);
			source.randomize();
			Difference d = one_layer(eb, DRM_FORMAT_ARGB8888, source, l, 0);
			CHECK_SAME(d, "%s transform %u", name(format), l.transform);
		}
	etnablit_close(eb);
}

static void layer_blending()
{
	etnablit *eb = open_or_die();
	etnablit_layer l = {};
	int color = 0, alpha = 0;
	for (uint32_t format : {DRM_FORMAT_ARGB8888, DRM_FORMAT_XRGB8888, DRM_FORMAT_ARGB4444})
		for (int blend = 0; blend < 3; blend++)
			for (int a : {255, 254, 200, 128, 127, 60, 1, 0}) {
				Image source(128, 64, format);
				source.randomize();
				l.blend = (etnablit_blend)blend;
				l.alpha = a;
				// both alphas together depend on a rounding we only know to 1
				bool both = a != 255 && blend && format != DRM_FORMAT_XRGB8888;
				Difference d = one_layer(eb, DRM_FORMAT_ARGB8888, source, l,
							 0xc0ff8010, both, 2);
				CHECK_SAME(d, "%s blend %d alpha %d", name(format), blend, a);
				color = std::max(color, d.color);
				alpha = std::max(alpha, d.alpha);
			}
	printf("  largest error: colour %d, alpha %d\n", color, alpha);
	etnablit_close(eb);
}

static void random_layers(double seconds, bool filtered)
{
	etnablit *eb = open_or_die();
	const unsigned first = rand();
	int n = 0, color = 0, alpha = 0;
	for (double end = now() + seconds; now() < end; n++) {
		// so that one frame can be repeated; scrambled, because the frames of
		// neighbouring seeds are too much alike
		unsigned seed = (first + n) * 2654435761u;
		seed ^= seed >> 15;
		srand(seed);
		FrameOptions o;
		o.scaling = o.yuv = filtered;
		o.max_layers = n % 10 ? 6 : ETNABLIT_MAX_LAYERS;
		RandomFrame r(o, 160, 100);
		std::vector<std::unique_ptr<Image>> images;
		std::vector<Image *> list;
		const bool deep = bytes_per_pixel(r.target.format) == 4;
		int inexact = 0, blended = 0;

		for (size_t i = 0; i < r.layers.size(); i++) {
			etnablit_layer &l = r.layers[i];
			images.push_back(nullptr);
			if (l.buffer) {
				images[i] = std::make_unique<Image>(r.buffers[i], r.sizes[i]);
				images[i]->randomize();
				r.buffers[i] = images[i]->b;
			}
			list.push_back(images[i].get());
			blended += l.alpha != 255 || l.blend != ETNABLIT_BLEND_NONE;
			// With few bits, an error of one step can become two when another
			// layer is blended on top: 24 and 33 are neighbours in 5 bits, and
			// a little less of each, 23 and 32, are not.
			if ((l.alpha != 255 && l.blend != ETNABLIT_BLEND_NONE) ||
			    (!deep && inexact && !is_opaque(l)))
				inexact++;
		}
		// On noise, 1/64 of a pixel makes a difference of 4 in each direction.
		// Rounding and YUV conversion add up to 4 more.
		int filter = filtered ? 16 : 0;
		Difference d = run(eb, r.frame, list, inexact + filter, 2 * blended + filter);
		CHECK_SAME(d, "frame seed %u: %zu layers on %s %ux%u", seed, r.layers.size(),
			   name(r.target.format), r.target.width, r.target.height);
		if (deep) {
			color = std::max(color, d.color);
			alpha = std::max(alpha, d.alpha);
		}
	}
	printf("  %d frames, largest error with 8 bit colour: %d, alpha %d\n", n, color, alpha);
	etnablit_close(eb);
}

// One layer that fills a target of w x h
static Difference scaled(etnablit *eb, Image &source, etnablit_layer l, int w, int h,
			 int color_tolerance)
{
	etnablit_buffer t;
	lay_out(t, w, h, DRM_FORMAT_ARGB8888);
	l.buffer = &source.b;
	l.dst = {0, 0, w, h};
	l.alpha = 255;
	l.acquire_fence = -1;
	etnablit_frame f = {&t, 0, &l, 1, false};
	return run(eb, f, {&source}, color_tolerance, color_tolerance);
}

static void yuv_formats()
{
	etnablit *eb = open_or_die();
	int worst = 0;
	for (uint32_t format : kYuvFormats)
		for (int matrix = 0; matrix < 2; matrix++) {
			Image source(67, 41, format);
			source.randomize();
			etnablit_layer l = {};
			l.crop = {0, 0, 67, 41};
			l.yuv = (etnablit_yuv)matrix;
			Difference d = scaled(eb, source, l, 67, 41, 2);
			CHECK_SAME(d, "%s matrix %d", name(format), matrix);
			worst = std::max(worst, d.color);
		}
	printf("  largest error: %d\n", worst);

	// copying converts as well
	Image source(67, 41, DRM_FORMAT_NV21), target(67, 41, DRM_FORMAT_RGB565);
	source.randomize();
	CHECK(!etnablit_copy(eb, &target.b, 0, 0, &source.b, nullptr, nullptr), "copy");
	etnablit_layer l = {};
	l.buffer = &source.b;
	l.crop = {0, 0, 67, 41};
	l.dst = {0, 0, 67, 41};
	l.alpha = 255;
	etnablit_frame f = {&target.b, 0, &l, 1, false};
	std::vector<uint8_t> want(target.size);
	allocator.cpu_begin(source.handle, false);
	Planes planes = source.planes();
	ref_render(f, &planes, {{want.data()}});
	allocator.cpu_end(source.handle);
	Difference d = compare(target, want, 2, 0);
	CHECK_SAME(d, "copy from YUV");
	etnablit_close(eb);
}

static void scaling()
{
	etnablit *eb = open_or_die();
	const struct {
		float left, top, right, bottom;
		int w, h;
	} cases[] = {
		{0, 0, 64, 40, 128, 40},   {0, 0, 64, 40, 64, 80},   {0, 0, 64, 40, 128, 80},
		{0, 0, 64, 40, 32, 20},	   {0, 0, 64, 40, 16, 10},   {0, 0, 64, 40, 99, 13},
		{3.25, 2.5, 35.25, 22.5, 32, 20}, {7, 5, 8, 6, 50, 30}, {0, 0, 64, 40, 700, 500},
		{10.5, 3, 60.75, 39, 77, 36},
	};
	for (uint32_t format : {DRM_FORMAT_ARGB8888, DRM_FORMAT_RGB565, DRM_FORMAT_NV12})
		for (auto &c : cases) {
			Image source(64, 40, format);
			source.randomize();
			etnablit_layer l = {};
			l.crop = {c.left, c.top, c.right, c.bottom};
			Difference d = scaled(eb, source, l, c.w, c.h, 12);
			printf("  %s %gx%g to %dx%d: largest error %d, mean %.2f\n", name(format),
			       c.right - c.left, c.bottom - c.top, c.w, c.h, d.color, d.mean);
			CHECK_SAME(d, "%s to %dx%d", name(format), c.w, c.h);
			CHECK(fabs(d.mean) < 1.5, "mean error %.2f", d.mean);
		}

	// Small steps must not add up to an error at the far end
	etnablit_layer l = {};
	Image wide(301, 9, DRM_FORMAT_ARGB8888), tall(9, 301, DRM_FORMAT_ARGB8888);
	wide.randomize();
	tall.randomize();
	l.crop = {0, 0, 301, 9};
	Difference d = scaled(eb, wide, l, 2000, 11, 16);
	CHECK_SAME(d, "wide");
	l.crop = {0, 0, 9, 301};
	d = scaled(eb, tall, l, 11, 2000, 16);
	CHECK_SAME(d, "tall");
	etnablit_close(eb);
}

// The filter blends into the target by itself, or draws where nothing is below
static void filtered_blending()
{
	etnablit *eb = open_or_die();
	int worst = 0;
	for (uint32_t background : {0xc0ff8010u, 0u})
		for (uint32_t format : {DRM_FORMAT_ABGR8888, DRM_FORMAT_XRGB8888, DRM_FORMAT_NV12})
			for (int blend = 0; blend < 3; blend++)
				for (int alpha : {255, 128, 60})
					for (uint32_t transform : {0u, 5u}) {
						Image source(64, 40, format);
						source.randomize();
						etnablit_buffer t;
						lay_out(t, 90, 80, DRM_FORMAT_ARGB8888);
						etnablit_layer l = {};
						l.buffer = &source.b;
						l.crop = {1.5, 0, 64, 39.25};
						l.dst = {4, 3, 81, 73};
						l.blend = (etnablit_blend)blend;
						l.alpha = alpha;
						l.transform = transform;
						l.acquire_fence = -1;
						etnablit_frame f = {&t, background, &l, 1, false};
						Difference d = run(eb, f, {&source}, 12, 12);
						CHECK_SAME(d, "%s blend %d alpha %d transform %u "
							   "over %08x", name(format), blend, alpha,
							   transform, background);
						worst = std::max(worst, d.color);
					}
	printf("  largest error: %d\n", worst);
	etnablit_close(eb);
}

// Small YUV pieces next to each other, to catch chroma left over from another piece
static void yuv_neighbours(double seconds)
{
	etnablit *eb = open_or_die();
	int n = 0;
	for (double end = now() + seconds; now() < end; n++) {
		const int w = 40, h = pick(4, 20);
		etnablit_layer l[3] = {};
		std::unique_ptr<Image> images[3];
		std::vector<Image *> list;
		for (int k = 0; k < 3; k++) {
			int x = pick(0, w - 2), y = pick(0, h - 2);
			int cx = pick(0, 6), cy = pick(0, 6);
			l[k].dst = {x, y, pick(x + 1, w), pick(y + 1, h)};
			int cw = l[k].dst.right - x, ch = l[k].dst.bottom - y;
			images[k] = std::make_unique<Image>(cx + cw + 2, cy + ch + 2,
							    kYuvFormats[pick(0, 5)]);
			images[k]->randomize();
			l[k].buffer = &images[k]->b;
			l[k].crop = {(float)cx, (float)cy, (float)(cx + cw), (float)(cy + ch)};
			l[k].alpha = 255;
			l[k].acquire_fence = -1;
			list.push_back(images[k].get());
		}
		etnablit_buffer t;
		lay_out(t, w, h, DRM_FORMAT_ARGB8888);
		etnablit_frame f = {&t, 0, l, 3, false};
		Difference d = run(eb, f, list, 2, 0);
		CHECK_SAME(d, "frame %d", n);
	}
	printf("  %d frames\n", n);
	etnablit_close(eb);
}

static void copies(double seconds)
{
	etnablit *eb = open_or_die();
	int n = 0;
	for (double end = now() + seconds; now() < end; n++) {
		uint32_t format = kRgbFormats[pick(0, 13)];
		Image source(pick(1, 200), pick(1, 100), format);
		Image target(pick(1, 200), pick(1, 100), format);
		int w = pick(1, std::min(source.b.width, target.b.width));
		int h = pick(1, std::min(source.b.height, target.b.height));
		int sx = pick(0, source.b.width - w), sy = pick(0, source.b.height - h);
		int x = pick(0, target.b.width - w), y = pick(0, target.b.height - h);
		int bytes = bytes_per_pixel(format);

		source.randomize();
		target.set(0x5a);
		etnablit_rect r = {sx, sy, sx + w, sy + h};
		int ret = etnablit_copy(eb, &target.b, x, y, &source.b, &r, nullptr);
		CHECK(!ret, "%s", strerror(-ret));

		std::vector<uint8_t> want(target.size, 0x5a);
		allocator.cpu_begin(source.handle, false);
		for (int i = 0; i < h; i++)
			for (int k = 0; k < w; k++) {
				Color c = unpack(format, load_pixel(source.map + (sy + i) *
						 source.b.pitch[0] + (sx + k) * bytes, format));
				uint32_t v = pack(format, c);
				memcpy(want.data() + (y + i) * target.b.pitch[0] +
				       (x + k) * bytes, &v, bytes);
			}
		allocator.cpu_end(source.handle);
		Difference d = compare(target, want, 0, 0);
		CHECK_SAME(d, "copy %d: %s %dx%d", n, name(format), w, h);
	}
	printf("  %d copies\n", n);
	etnablit_close(eb);
}

// A typical screen at the panel's size: app, two bars, a translucent dialog
struct Screen {
	std::vector<std::unique_ptr<Image>> images;
	std::vector<Image *> list;
	std::vector<etnablit_layer> layers;
	etnablit_buffer target;
	etnablit_frame frame;

	Screen()
	{
		lay_out(target, 1024, 600, DRM_FORMAT_XRGB8888);
		add({0, 0, 1024, 600}, DRM_FORMAT_XBGR8888, ETNABLIT_BLEND_NONE, 255);
		add({0, 25, 1024, 552}, DRM_FORMAT_ABGR8888, ETNABLIT_BLEND_PREMULTIPLIED, 255);
		add({0, 0, 1024, 25}, DRM_FORMAT_ABGR8888, ETNABLIT_BLEND_PREMULTIPLIED, 255);
		add({0, 552, 1024, 600}, DRM_FORMAT_ABGR8888, ETNABLIT_BLEND_PREMULTIPLIED, 255);
		add({212, 150, 812, 450}, DRM_FORMAT_ABGR8888, ETNABLIT_BLEND_PREMULTIPLIED, 200);
		frame = {&target, 0, layers.data(), (uint32_t)layers.size(), false};
	}
	void add(etnablit_rect d, uint32_t format, etnablit_blend blend, uint8_t alpha)
	{
		int w = d.right - d.left, h = d.bottom - d.top;
		images.push_back(std::make_unique<Image>(w, h, format));
		images.back()->randomize();
		list.push_back(images.back().get());
		etnablit_layer l = {};
		l.buffer = &images.back()->b;
		l.crop = {0, 0, (float)w, (float)h};
		l.dst = d;
		l.blend = blend;
		l.alpha = alpha;
		l.acquire_fence = -1;
		layers.push_back(l);
	}
};

static void full_screen()
{
	etnablit *eb = open_or_die();
	Screen s;
	Difference d = run(eb, s.frame, s.list, 1, 255);
	CHECK_SAME(d, "full screen");

	Image target(1024, 600, DRM_FORMAT_XRGB8888);
	s.frame.target = &target.b;
	const int n = 100;
	clock_t cpu = clock();
	double start = now();
	for (int i = 0; i < n; i++)
		CHECK(!etnablit_compose(eb, &s.frame, nullptr), "compose");
	printf("  1024x600, 5 layers: %.2f ms per frame, of which %.2f ms on the CPU\n",
	       (now() - start) * 1000 / n, (clock() - cpu) * 1000.0 / CLOCKS_PER_SEC / n);
	etnablit_close(eb);
}

// A 720p video that fills the screen, under two bars
static void video()
{
	etnablit *eb = open_or_die();
	Screen s;
	Image frame(1280, 720, DRM_FORMAT_NV12), target(1024, 600, DRM_FORMAT_XRGB8888);
	frame.randomize();
	s.layers[1].buffer = &frame.b;
	s.layers[1].crop = {0, 0, 1280, 720};
	s.layers[1].dst = {0, 0, 1024, 600};
	s.list[1] = &frame;
	s.frame.layers = &s.layers[1];
	s.frame.num_layers = 3;
	s.list.erase(s.list.begin());
	s.list.resize(3);
	Difference d = run(eb, s.frame, s.list, 14, 255);
	CHECK_SAME(d, "video");

	s.frame.target = &target.b;
	const int n = 50;
	double start = now();
	for (int i = 0; i < n; i++)
		CHECK(!etnablit_compose(eb, &s.frame, nullptr), "compose");
	printf("  1280x720 NV12 to 1024x600 and two bars: %.2f ms per frame\n",
	       (now() - start) * 1000 / n);
	etnablit_close(eb);
}

// A player's controls over a hole for the video: they fade in, so all alphas occur
static void hole()
{
	etnablit *eb = open_or_die();
	Image bar(1000, 80, DRM_FORMAT_ARGB8888);
	etnablit_buffer t;
	etnablit_layer l[3] = {};
	etnablit_frame f = {&t, 0xff000000, l, 3, true};

	lay_out(t, 1024, 600, DRM_FORMAT_ARGB8888);
	allocator.cpu_begin(bar.handle, true);
	for (int y = 0; y < 80; y++)
		for (int x = 0; x < 1000; x++) {
			uint32_t a = x * 255 / 999, c = y * a / 79;
			((uint32_t *)(bar.map + y * bar.b.pitch[0]))[x] =
				a << 24 | c << 16 | (a - c) << 8 | a;
		}
	allocator.cpu_end(bar.handle);
	for (etnablit_layer &k : l) {
		k.alpha = 255;
		k.acquire_fence = -1;
	}
	l[0].color = 0xff203040;		// the app
	l[0].dst = {0, 0, 1024, 600};
	l[1].dst = {0, 12, 1024, 588};		// the hole
	l[2].buffer = &bar.b;
	l[2].blend = ETNABLIT_BLEND_PREMULTIPLIED;
	l[2].crop = {0, 0, 1000, 80};
	l[2].dst = {12, 530, 1012, 610};	// half over the hole, half below it
	for (int alpha : {255, 200, 128, 60, 1}) {
		l[2].alpha = alpha;
		Difference d = run(eb, f, {nullptr, nullptr, &bar}, 1, 1);
		CHECK_SAME(d, "controls at %d", alpha);
	}

	Image target(1024, 600, DRM_FORMAT_ARGB8888);
	f.target = &target.b;
	l[2].alpha = 255;
	for (bool straight : {false, true}) {
		f.straight_alpha = straight;
		const int n = 50;
		double start = now();
		for (int i = 0; i < n; i++)
			CHECK(!etnablit_compose(eb, &f, nullptr), "compose");
		printf("  controls over a hole, %s alpha: %.2f ms per frame\n",
		       straight ? "straight" : "premultiplied", (now() - start) * 1000 / n);
	}
	allocator.cpu_begin(target.handle, false);
	CHECK(*(uint32_t *)(target.map + 300 * target.b.pitch[0] + 2000) == 0,
	      "the hole must be empty");
	allocator.cpu_end(target.handle);

	t.format = DRM_FORMAT_XRGB8888;
	f.target = &t;
	CHECK(!etnablit_can_compose(eb, &f, nullptr), "straight alpha without any alpha");
	t.format = DRM_FORMAT_ARGB4444;
	CHECK(!etnablit_can_compose(eb, &f, nullptr), "straight alpha with 4 bits");
	etnablit_close(eb);
}

// Two contexts hand buffers to each other without waiting on the CPU
static void fences()
{
	etnablit *a = open_or_die(), *b = open_or_die();
	Image middle(1024, 600, DRM_FORMAT_XRGB8888), last(1024, 600, DRM_FORMAT_XRGB8888);
	int pending = 0;

	for (int i = 0; i < 20; i++) {
		uint32_t color = 0xff000000u | (uint32_t)rand();
		int first = -1, done = -1;
		CHECK(!etnablit_fill(a, &middle.b, nullptr, color, &first) && first >= 0, "fill");

		// the same fence twice, so that merging is used too
		etnablit_layer l[2] = {};
		for (int k = 0; k < 2; k++) {
			l[k].buffer = &middle.b;
			l[k].crop = {0, 0, 1024, 300};
			l[k].dst = {0, k * 300, 1024, k * 300 + 300};
			l[k].alpha = 255;
			l[k].acquire_fence = first;
		}
		etnablit_frame f = {&last.b, 0, l, 2, false};
		CHECK(!etnablit_compose(b, &f, &done) && done >= 0, "compose");
		pending += fence_wait(done, 0) == -ETIME;
		CHECK(!fence_wait(done, 3000), "wait");
		CHECK(!fence_wait(first, 0), "the first job must be finished as well");
		int bad = wrong(last, {0, 0, 1024, 600}, color, 0);
		CHECK(!bad, "round %d: %d wrong pixels", i, bad);
		close(first);
		close(done);
	}
	CHECK(pending, "compose always waited for the GPU");
	etnablit_close(a);
	etnablit_close(b);
}

static void new_features()
{
	etnablit *eb = open_or_die();

	// 1. Damage rects: only the dirty region is overwritten
	{
		Image target(256, 128, DRM_FORMAT_ARGB8888);
		target.set(0x5a);
		etnablit_layer l = {};
		l.color = 0xff112233;
		l.dst = {0, 0, 256, 128};
		l.alpha = 255;
		l.acquire_fence = -1;
		etnablit_rect dmg = {50, 40, 200, 100};
		etnablit_frame f = {};
		f.target = &target.b;
		f.layers = &l;
		f.num_layers = 1;
		f.damage = &dmg;
		f.num_damage = 1;
		CHECK(!etnablit_compose(eb, &f, nullptr), "damage compose");
		int bad = wrong(target, dmg, 0xff112233, 0x5a);
		CHECK(!bad, "damage rect: %d wrong pixels", bad);
	}

	// 2. Hardware 2D dithering on RGB565
	{
		Image src(128, 32, DRM_FORMAT_XRGB8888);
		allocator.cpu_begin(src.handle, true);
		for (int y = 0; y < 32; y++)
			for (int x = 0; x < 128; x++) {
				uint32_t g = (uint32_t)(x * 2);
				((uint32_t *)(src.map + y * src.b.pitch[0]))[x] =
					0xff000000u | g << 16 | g << 8 | g;
			}
		allocator.cpu_end(src.handle);
		Image nodith(128, 32, DRM_FORMAT_RGB565), dith(128, 32, DRM_FORMAT_RGB565);
		CHECK(!etnablit_blit(eb, &nodith.b, nullptr, &src.b, nullptr, 0,
				     ETNABLIT_BT601_LIMITED, false, nullptr),
		      "blit no dither");
		CHECK(!etnablit_blit(eb, &dith.b, nullptr, &src.b, nullptr, 0,
				     ETNABLIT_BT601_LIMITED, true, nullptr),
		      "blit dither");
		allocator.cpu_begin(nodith.handle, false);
		allocator.cpu_begin(dith.handle, false);
		int diffs = 0;
		for (int y = 0; y < 32; y++)
			for (int x = 0; x < 128; x++) {
				uint16_t a = ((uint16_t *)(nodith.map + y * nodith.b.pitch[0]))[x];
				uint16_t b = ((uint16_t *)(dith.map + y * dith.b.pitch[0]))[x];
				diffs += a != b;
			}
		allocator.cpu_end(dith.handle);
		allocator.cpu_end(nodith.handle);
		CHECK(diffs > 0, "dithering had no effect on RGB565 gradient");
	}

	// 3. >4x downscaling (8x and 16x) via etnablit_blit
	{
		Image src(512, 320, DRM_FORMAT_NV12);
		src.randomize();
		for (int div : {8, 16}) {
			Image dst(512 / div, 320 / div, DRM_FORMAT_RGB565);
			CHECK(!etnablit_blit(eb, &dst.b, nullptr, &src.b, nullptr, 0,
					     ETNABLIT_BT709_LIMITED, true, nullptr),
			      "downscale %dx", div);
		}
	}

	// 4. Multi-fd planar YUV420 (3 separate dma-bufs)
	{
		Image y_buf(64, 40, DRM_FORMAT_ARGB8888);
		Image u_buf(64, 40, DRM_FORMAT_ARGB8888);
		Image v_buf(64, 40, DRM_FORMAT_ARGB8888);
		y_buf.randomize();
		u_buf.randomize();
		v_buf.randomize();
		etnablit_buffer yuv = {};
		yuv.width = 64;
		yuv.height = 40;
		yuv.format = DRM_FORMAT_YUV420;
		yuv.modifier = DRM_FORMAT_MOD_LINEAR;
		yuv.fd[0] = y_buf.b.fd[0];
		yuv.fd[1] = u_buf.b.fd[0];
		yuv.fd[2] = v_buf.b.fd[0];
		yuv.pitch[0] = 64;
		yuv.pitch[1] = 32;
		yuv.pitch[2] = 32;

		Image target(64, 40, DRM_FORMAT_ARGB8888);
		etnablit_layer l = {};
		l.buffer = &yuv;
		l.crop = {0, 0, 64, 40};
		l.dst = {0, 0, 64, 40};
		l.alpha = 255;
		l.acquire_fence = -1;
		etnablit_frame f = {};
		f.target = &target.b;
		f.layers = &l;
		f.num_layers = 1;
		CHECK(!etnablit_compose(eb, &f, nullptr), "multi-fd YUV420 compose");

		std::vector<uint8_t> want(target.size);
		allocator.cpu_begin(y_buf.handle, false);
		allocator.cpu_begin(u_buf.handle, false);
		allocator.cpu_begin(v_buf.handle, false);
		Planes planes = {{y_buf.map, u_buf.map, v_buf.map}};
		ref_render(f, &planes, {{want.data()}});
		allocator.cpu_end(v_buf.handle);
		allocator.cpu_end(u_buf.handle);
		allocator.cpu_end(y_buf.handle);
		Difference d = compare(target, want, 2, 0);
		CHECK_SAME(d, "multi-fd YUV420");
	}

	// 5. RGB565 video scaling + partial damage microbenchmarks
	{
		Screen s;
		Image frame(1280, 720, DRM_FORMAT_NV12), target(1024, 600, DRM_FORMAT_RGB565);
		frame.randomize();
		s.layers[1].buffer = &frame.b;
		s.layers[1].crop = {0, 0, 1280, 720};
		s.layers[1].dst = {0, 0, 1024, 600};
		s.frame.target = &target.b;
		s.frame.layers = &s.layers[1];
		s.frame.num_layers = 3;
		const int n = 50;
		double start = now();
		for (int i = 0; i < n; i++)
			CHECK(!etnablit_compose(eb, &s.frame, nullptr), "video rgb565");
		printf("  1280x720 NV12 to 1024x600 RGB565 + 2 bars: %.2f ms per frame\n",
		       (now() - start) * 1000 / n);

		etnablit_rect bar_dmg = {0, 552, 1024, 600};
		s.frame.damage = &bar_dmg;
		s.frame.num_damage = 1;
		start = now();
		for (int i = 0; i < n; i++)
			CHECK(!etnablit_compose(eb, &s.frame, nullptr), "damage bar");
		printf("  partial damage (1024x48 bar only): %.2f ms per frame\n",
		       (now() - start) * 1000 / n);
	}

	// 6. Opt-in fast_scale (STRETCH_BLT) correctness + speed on RGB565
	{
		Image src(64, 40, DRM_FORMAT_ARGB8888), dst(128, 80, DRM_FORMAT_ARGB8888);
		allocator.cpu_begin(src.handle, true);
		for (int y = 0; y < 40; y++)
			for (int x = 0; x < 64; x++) {
				uint32_t c = (y < 20) ? (x < 32 ? 0xffff0000u : 0xff00ff00u)
						      : (x < 32 ? 0xff0000ffu : 0xffffff00u);
				((uint32_t *)(src.map + y * src.b.pitch[0]))[x] = c;
			}
		allocator.cpu_end(src.handle);
		etnablit_layer l = {};
		l.buffer = &src.b;
		l.crop = {0, 0, 64, 40};
		l.dst = {0, 0, 128, 80};
		l.alpha = 255;
		l.acquire_fence = -1;
		etnablit_frame f = {};
		f.target = &dst.b;
		f.layers = &l;
		f.num_layers = 1;
		f.fast_scale = true;
		CHECK(!etnablit_compose(eb, &f, nullptr), "fast_scale compose");
		allocator.cpu_begin(dst.handle, false);
		auto px = [&](int x, int y) {
			return ((uint32_t *)(dst.map + y * dst.b.pitch[0]))[x];
		};
		CHECK(px(16, 10) == 0xffff0000u && px(96, 10) == 0xff00ff00u &&
		      px(16, 60) == 0xff0000ffu && px(96, 60) == 0xffffff00u,
		      "fast_scale quadrants: %08x %08x %08x %08x",
		      px(16, 10), px(96, 10), px(16, 60), px(96, 60));
		allocator.cpu_end(dst.handle);

		Image big(1920, 1080, DRM_FORMAT_RGB565), out(1024, 600, DRM_FORMAT_RGB565);
		l.buffer = &big.b;
		l.crop = {0, 0, 1920, 1080};
		l.dst = {0, 0, 1024, 600};
		f.target = &out.b;
		const int n = 40;
		for (bool fast : {false, true}) {
			f.fast_scale = fast;
			double start = now();
			for (int i = 0; i < n; i++)
				CHECK(!etnablit_compose(eb, &f, nullptr), "bench fast_scale");
			printf("  1080p->1024x600 RGB565 (%s): %.2f ms per frame\n",
			       fast ? "fast_scale STRETCH_BLT" : "9-tap FILTER_BLT",
			       (now() - start) * 1000 / n);
		}
	}

	etnablit_close(eb);
}

static std::vector<uint8_t> contents(Image &im)
{
	allocator.cpu_begin(im.handle, false);
	std::vector<uint8_t> v(im.map, im.map + im.size);
	allocator.cpu_end(im.handle);
	return v;
}

// Drawing a part of an unchanged frame again must not change any pixel
static void damage_straight_alpha(double seconds)
{
	etnablit *eb = open_or_die();
	int n = 0, translucent = 0;

	for (double end = now() + seconds; now() < end;) {
		FrameOptions o;
		o.scaling = o.yuv = false;
		RandomFrame r(o, 160, 100);
		if (!r.frame.straight_alpha)
			continue;
		n++;
		std::vector<std::unique_ptr<Image>> images(r.layers.size());
		for (size_t i = 0; i < r.layers.size(); i++) {
			if (!r.layers[i].buffer)
				continue;
			images[i] = std::make_unique<Image>(r.buffers[i], r.sizes[i]);
			images[i]->randomize();
			r.buffers[i] = images[i]->b;
		}
		Image t(r.target, r.target_size);
		const int w = t.b.width, h = t.b.height;
		etnablit_frame f = r.frame;
		f.target = &t.b;
		CHECK(!etnablit_compose(eb, &f, nullptr), "whole frame");
		const std::vector<uint8_t> before = contents(t);
		translucent += !plan_frame(f).translucent.empty();

		std::vector<etnablit_rect> damage(pick(1, 3));
		for (etnablit_rect &d : damage) {
			d.left = pick(0, w - 1);
			d.top = pick(0, h - 1);
			d.right = pick(d.left + 1, w);
			d.bottom = pick(d.top + 1, h);
		}
		f.damage = damage.data();
		f.num_damage = damage.size();
		CHECK(!etnablit_compose(eb, &f, nullptr), "damage");
		const std::vector<uint8_t> after = contents(t);

		int in = 0, out = 0;
		for (int y = 0; y < h; y++)
			for (int x = 0; x < w; x++) {
				size_t at = y * t.b.pitch[0] + x * 4;
				if (!memcmp(&before[at], &after[at], 4))
					continue;
				bool hit = false;
				for (const etnablit_rect &d : damage)
					hit |= x >= d.left && x < d.right && y >= d.top &&
					       y < d.bottom;
				(hit ? in : out)++;
			}
		CHECK(!in && !out, "frame %d: %d pixels changed inside the damage, %d outside",
		      n, in, out);
	}
	printf("  %d frames, %d with translucent parts\n", n, translucent);
	etnablit_close(eb);
}

// The same image twice, one above the other. Each half must look as if its setting
// applied to the whole frame.
static void fast_scale_one_layer(double seconds)
{
	etnablit *eb = open_or_die();
	int n = 0, differ = 0;

	for (double end = now() + seconds; now() < end; n++) {
		Image s(pick(20, 200), pick(20, 120), kRgbFormats[pick(0, 1)]);
		s.randomize();
		// never the size of the source
		const int w = pick(201, 400), h = pick(30, 200);
		etnablit_layer l[2] = {};
		for (int i = 0; i < 2; i++) {
			l[i].buffer = &s.b;
			l[i].crop = {0, 0, (float)s.b.width, (float)s.b.height};
			l[i].dst = {0, i * h, w, i * h + h};
			l[i].alpha = 255;
			l[i].acquire_fence = -1;
		}
		etnablit_frame f = {};
		f.layers = l;
		f.num_layers = 2;
		auto draw = [&](bool all, bool top, bool bottom) {
			Image t(w, 2 * h, DRM_FORMAT_XRGB8888);
			t.set(0);
			f.target = &t.b;
			f.fast_scale = all;
			l[0].fast_scale = top;
			l[1].fast_scale = bottom;
			CHECK(!etnablit_compose(eb, &f, nullptr), "compose");
			const std::vector<uint8_t> v = contents(t);
			const auto half = v.begin() + t.b.pitch[0] * h;
			return std::pair(std::vector<uint8_t>(v.begin(), half),
					 std::vector<uint8_t>(half, half + t.b.pitch[0] * h));
		};
		const auto smooth = draw(false, false, false), fast = draw(true, false, false);
		const auto top = draw(false, true, false), bottom = draw(false, false, true);
		differ += smooth.first != fast.first;
		CHECK(top.first == fast.first && top.second == smooth.second, "only the top");
		CHECK(bottom.first == smooth.first && bottom.second == fast.second,
		      "only the bottom");
		CHECK(draw(false, true, true) == fast, "both");
	}
	printf("  %d frames\n", n);
	CHECK(differ, "fast_scale made no difference");
	etnablit_close(eb);
}

int main(int argc, char **argv)
{
	double seconds = test_setup(argc, argv);

	if (allocator.open(nullptr))
		return 1;
	puts("fill_formats");
	fill_formats();
	puts("bad_arguments");
	bad_arguments();
	puts("fill_random_rects");
	fill_random_rects(seconds);
	puts("layer_formats");
	layer_formats();
	puts("layer_transforms");
	layer_transforms();
	puts("layer_blending");
	layer_blending();
	puts("yuv_formats");
	yuv_formats();
	puts("scaling");
	scaling();
	puts("filtered_blending");
	filtered_blending();
	puts("yuv_neighbours");
	yuv_neighbours(seconds);
	puts("random_layers");
	random_layers(seconds, false);
	puts("random_filtered_layers");
	random_layers(seconds, true);
	puts("copies");
	copies(seconds);
	puts("full_screen");
	full_screen();
	puts("video");
	video();
	puts("hole");
	hole();
	puts("fences");
	fences();
	puts("new_features");
	new_features();
	puts("damage_straight_alpha");
	damage_straight_alpha(seconds);
	puts("fast_scale_one_layer");
	fast_scale_one_layer(seconds);
	puts("contexts_are_separate");
	contexts_are_separate(seconds);
	return test_result();
}
