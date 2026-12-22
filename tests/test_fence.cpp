// SPDX-License-Identifier: GPL-2.0-or-later
// Runs on the tablet. Composes behind a fence that is still pending: the one of a
// screen update, which another driver signals at the next refresh.
#include <algorithm>
#include <cerrno>
#include <cstring>
#include <unistd.h>

#include <drm/drm_fourcc.h>

#include "check.h"
#include "device.h"
#include "display.h"
#include "etnablit.h"

using namespace eb2d;

static Display display;
static Device allocator;
static etnablit_buffer screen[2], source, target, unrelated;
static uint32_t fb[2];
static int shown;

static void die(const char *what, int ret)
{
	printf("%s: %s\n", what, strerror(-ret));
	exit(1);
}

static etnablit_buffer image()
{
	etnablit_buffer b = {};
	uint32_t handle;
	b.width = 1024;
	b.height = 600;
	b.format = DRM_FORMAT_XRGB8888;
	b.pitch[0] = 4096;
	int ret = allocator.alloc(4096 * 600, &handle);
	if (!ret)
		ret = allocator.export_fd(handle, &b.fd[0]);
	if (ret)
		die("alloc", ret);
	return b;
}

// Returns just after a refresh, with a fence that signals at the next one
static int next_refresh()
{
	int first, second;
	int ret = display.show(fb[shown ^= 1], -1, &first);
	if (ret)
		die("show", ret);
	ret = fence_wait(first, 1000);
	close(first);
	if (!ret)
		ret = display.show(fb[shown ^= 1], -1, &second);
	if (ret)
		die("show", ret);
	return second;
}

static int compose(etnablit *eb, int acquire)
{
	etnablit_layer l = {};
	l.buffer = &source;
	l.crop = {0, 0, 1024, 600};
	l.dst = {0, 0, 1024, 600};
	l.alpha = 255;
	l.acquire_fence = acquire;
	etnablit_frame f = {&target, 0, &l, 1, false};
	int done = -1;
	int ret = etnablit_compose(eb, &f, &done);
	if (ret)
		die("compose", ret);
	return done;
}

int main()
{
	etnablit *a, *b;
	int ret = display.open();
	if (!ret)
		ret = allocator.open(nullptr);
	if (!ret)
		ret = etnablit_open(nullptr, &a);
	if (!ret)
		ret = etnablit_open(nullptr, &b);
	if (ret)
		die("open", ret);
	source = image();
	target = image();
	unrelated = image();
	for (int i = 0; i < 2; i++) {
		ret = display.create_buffer(&screen[i], &fb[i], DRM_FORMAT_XRGB8888);
		if (!ret)
			ret = etnablit_fill(a, &screen[i], nullptr, 0xff203040, nullptr);
		if (ret)
			die("screen buffer", ret);
	}

	// waking the GPU takes most of a refresh
	int warm = compose(a, -1);
	CHECK(!fence_wait(warm, 1000), "first job");
	close(warm);

	double free_time = 1, held_time = 1, call = 0;
	for (int i = 0; i < 60; i++) {
		// without the fence, the job must finish while the refresh is pending
		int refresh = next_refresh();
		double start = now();
		int done = compose(a, -1);
		CHECK(!fence_wait(done, 1000), "free job");
		free_time = std::min(free_time, fence_time(done) - start);
		CHECK(fence_wait(refresh, 0) == -ETIME, "the refresh came too early to test");
		close(done);
		fence_wait(refresh, 1000);
		close(refresh);

		// with it, the call must return at once and the job must wait
		refresh = next_refresh();
		start = now();
		done = compose(a, refresh);
		call = std::max(call, now() - start);
		CHECK(fence_wait(refresh, 0) == -ETIME, "compose waited for the fence");

		// other contexts must not be held up
		int other = -1;
		CHECK(!etnablit_fill(b, &unrelated, nullptr, 0, &other), "fill");
		CHECK(!fence_wait(other, 1000), "other job");
		CHECK(fence_wait(refresh, 0) == -ETIME, "the held job held up another context");

		CHECK(!fence_wait(done, 1000), "held job");
		double signalled = fence_time(refresh);
		CHECK(signalled > 0, "finished before the fence signalled");
		held_time = std::min(held_time, fence_time(done) - signalled);
		close(other);
		close(done);
		close(refresh);
	}
	CHECK(held_time > free_time * 0.5, "the job started before the fence");
	printf("job alone %.2f ms; behind a fence it ends %.2f ms after the signal; "
	       "the call took %.2f ms at most\n",
	       free_time * 1e3, held_time * 1e3, call * 1e3);
	etnablit_close(a);
	etnablit_close(b);
	return test_result();
}
