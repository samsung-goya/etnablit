// SPDX-License-Identifier: GPL-2.0-or-later
// Runs on the tablet. Usage: test_gpu [seconds per stress test]
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>

#include <drm/drm_fourcc.h>
#include <sys/mman.h>
#include <unistd.h>

#include "check.h"
#include "device.h"
#include "etnablit.h"

using namespace eb2d;

static Device allocator;

struct Image {
	etnablit_buffer b = {};
	uint8_t *map = nullptr;
	uint32_t handle = 0;
	size_t size = 0;

	Image(uint32_t w, uint32_t h, uint32_t format, uint32_t bytes)
	{
		b.width = w;
		b.height = h;
		b.format = format;
		b.pitch[0] = (w * bytes + 15) & ~15u;
		size = b.pitch[0] * h;
		if (allocator.alloc(size, &handle) || allocator.export_fd(handle, &b.fd[0]) ||
		    allocator.map(handle, size, (void **)&map)) {
			printf("out of memory\n");
			exit(1);
		}
	}
	~Image()
	{
		munmap(map, size);
		close(b.fd[0]);
		allocator.close_handle(handle);
	}
	void set(uint8_t v)
	{
		allocator.cpu_begin(handle, true);
		memset(map, v, size);
		allocator.cpu_end(handle);
	}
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

struct Format {
	const char *name;
	uint32_t fourcc, bytes;
	uint32_t mask;	// bits that must match; X bits may hold anything
};
static const Format formats[] = {
	{"ARGB8888", DRM_FORMAT_ARGB8888, 4, 0xffffffff},
	{"XRGB8888", DRM_FORMAT_XRGB8888, 4, 0x00ffffff},
	{"ABGR8888", DRM_FORMAT_ABGR8888, 4, 0xffffffff},
	{"XBGR8888", DRM_FORMAT_XBGR8888, 4, 0x00ffffff},
	{"RGB565", DRM_FORMAT_RGB565, 2, 0xffff},
};

static uint32_t pack(const Format &f, uint32_t argb)
{
	uint32_t r = argb >> 16 & 255, g = argb >> 8 & 255, b = argb & 255;
	if (f.bytes == 2)
		return r >> 3 << 11 | g >> 2 << 5 | b >> 3;
	if (f.fourcc == DRM_FORMAT_ABGR8888 || f.fourcc == DRM_FORMAT_XBGR8888)
		return (argb & 0xff000000) | b << 16 | g << 8 | r;
	return argb;
}

// Counts wrong pixels: `want` inside r, the byte `old` outside it
static int wrong(Image &im, const Format &f, const etnablit_rect &r, uint32_t want, uint8_t old)
{
	int bad = 0;
	allocator.cpu_begin(im.handle, false);
	for (int y = 0; y < (int)im.b.height; y++)
		for (int x = 0; x < (int)im.b.width; x++) {
			uint32_t v = 0;
			memcpy(&v, im.map + y * im.b.pitch[0] + x * f.bytes, f.bytes);
			bool in = x >= r.left && x < r.right && y >= r.top && y < r.bottom;
			uint32_t w = in ? want : old * 0x01010101u;
			uint32_t mask = in ? f.mask : f.bytes == 2 ? 0xffff : ~0u;
			if ((v ^ w) & mask && !bad++ && failures < 20)
				printf("  %s (%d,%d) is %08x, expected %08x\n", f.name, x, y, v, w & mask);
		}
	allocator.cpu_end(im.handle);
	return bad;
}

static void fill_formats()
{
	etnablit *eb = open_or_die();
	for (const Format &f : formats) {
		Image im(131, 67, f.fourcc, f.bytes);
		for (uint32_t c : {0xff4080c0u, 0x00000000u, 0xffffffffu, 0x80123456u}) {
			im.set(0xa5);
			int ret = etnablit_fill(eb, &im.b, nullptr, c, nullptr);
			CHECK(!ret, "%s: %s", f.name, strerror(-ret));
			int bad = wrong(im, f, {0, 0, 131, 67}, pack(f, c), 0xa5);
			CHECK(!bad, "%s colour %08x: %d wrong pixels", f.name, c, bad);
		}
	}
	etnablit_close(eb);
}

static void fill_random_rects(double seconds)
{
	etnablit *eb = open_or_die();
	int n = 0;
	for (double end = now() + seconds; now() < end; n++) {
		const Format &f = formats[rand() % 5];
		int w = 1 + rand() % 200, h = 1 + rand() % 100;
		Image im(w, h, f.fourcc, f.bytes);
		etnablit_rect r;
		r.left = rand() % w;
		r.top = rand() % h;
		r.right = r.left + 1 + rand() % (w - r.left);
		r.bottom = r.top + 1 + rand() % (h - r.top);
		uint32_t c = (uint32_t)rand() * 2654435761u;
		im.set(n);
		int ret = etnablit_fill(eb, &im.b, &r, c, nullptr);
		CHECK(!ret, "%s", strerror(-ret));
		int bad = wrong(im, f, r, pack(f, c), n);
		CHECK(!bad, "%s %dx%d rect %d,%d-%d,%d: %d wrong", f.name, w, h, r.left, r.top,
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
		im[i] = new Image(128, 64, DRM_FORMAT_ARGB8888, 4);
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
			im[k] = new Image(128, 64, DRM_FORMAT_ARGB8888, 4);
			opened++;
		}
		colour[k] = 0x01000000u + n;
		CHECK(!etnablit_fill(eb[k], &im[k]->b, nullptr, colour[k], nullptr), "fill");
		for (int i = 0; i < N; i++) {
			int bad = wrong(*im[i], formats[0], all, colour[i], 0);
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
	Image im(64, 64, DRM_FORMAT_ARGB8888, 4);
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
	puts("contexts_are_separate");
	contexts_are_separate(seconds);
	return test_result();
}
