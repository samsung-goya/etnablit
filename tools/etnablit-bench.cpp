// SPDX-License-Identifier: GPL-2.0-or-later
// Draws the same scene with the 2D engine and with OpenGL ES, and compares speed,
// CPU time and the pictures. Nothing is shown.
//   etnablit-bench [--native] [seconds per run]
// --native: the layers are already in the GPU's own layout, the best case for GLES
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <vector>

#include <drm/drm_fourcc.h>
#include <unistd.h>

#include "device.h"
#include "display.h"
#include "etnablit.h"
#include "gles.h"
#include "scene.h"

static constexpr int kWidth = 1024, kHeight = 600;

static eb2d::Device dev;
static etnablit *eb;
static Gles gles;
static Scene scene;
static etnablit_buffer target = {};

static double seconds(clockid_t clock)
{
	timespec t;
	clock_gettime(clock, &t);
	return t.tv_sec + t.tv_nsec * 1e-9;
}

static void check(const char *what, int ret)
{
	if (ret) {
		fprintf(stderr, "%s: %s\n", what, strerror(-ret));
		exit(1);
	}
}

static int compose(bool use_gles, unsigned frame, int *fence)
{
	etnablit_layer layers[Scene::kMaxLayers];
	etnablit_frame f = {&target, 0, layers, 0, false};
	f.num_layers = scene.layers(frame, layers);
	return use_gles ? gles.compose(&f, fence) : etnablit_compose(eb, &f, fence);
}

// One frame every 1/60 s, like on a screen
static void run(bool use_gles, double length)
{
	std::vector<double> times;
	for (int i = 0; i < 20; i++)
		check("compose", compose(use_gles, i, nullptr));

	double cpu = seconds(CLOCK_PROCESS_CPUTIME_ID);
	double start = seconds(CLOCK_MONOTONIC), next = start;
	unsigned frames = std::max(1.0, length * 60);
	for (unsigned i = 0; i < frames; i++) {
		int fence;
		double t = seconds(CLOCK_MONOTONIC);
		check("compose", compose(use_gles, i, &fence));
		check("wait", eb2d::fence_wait(fence, 5000));
		times.push_back(fence_time(fence) - t);
		close(fence);
		next = std::max(next + 1 / 60., seconds(CLOCK_MONOTONIC));
		timespec until = {(time_t)next, (long)((next - (time_t)next) * 1e9)};
		clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &until, nullptr);
	}
	double wall = seconds(CLOCK_MONOTONIC) - start;
	cpu = seconds(CLOCK_PROCESS_CPUTIME_ID) - cpu;
	std::sort(times.begin(), times.end());
	double sum = 0;
	for (double t : times)
		sum += t;
	printf("%-5s frame time: average %5.2f ms, 99%% below %5.2f ms   CPU: %4.2f ms per frame"
	       "   %.1f fps\n", use_gles ? "GLES" : "2D",
	       sum / frames * 1e3, times[frames * 99 / 100] * 1e3, cpu / frames * 1e3,
	       frames / wall);
}

static void compare_pictures(uint32_t handle, const uint8_t *map)
{
	int largest = 0;
	double sum = 0;
	std::vector<uint8_t> first;
	for (unsigned frame : {0u, 70u, 150u}) {
		for (bool use_gles : {false, true}) {
			check("compose", compose(use_gles, frame, nullptr));
			check("read", dev.cpu_begin(handle, false));
			if (!use_gles)
				first.assign(map, map + kWidth * kHeight * 4);
			for (int i = 0; use_gles && i < kWidth * kHeight * 4; i++)
				if (i % 4 != 3) {
					int d = abs(first[i] - map[i]);
					largest = std::max(largest, d);
					sum += d;
				}
			dev.cpu_end(handle);
		}
	}
	printf("the pictures differ by %.2f on average and %d at most, out of 255\n",
	       sum / (3 * 3 * kWidth * kHeight), largest);
}

int main(int argc, char **argv)
{
	double length = 8;
	bool native = false;
	for (int i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "--native"))
			native = true;
		else
			length = atof(argv[i]);
	}
	uint32_t handle;
	void *map;

	setvbuf(stdout, nullptr, _IOLBF, 0);
	check("GPU", dev.open(nullptr));
	check("GPU", etnablit_open(nullptr, &eb));
	check("OpenGL ES", gles.open(native));
	check("scene", scene.create(dev, kWidth, kHeight));
	target.width = kWidth;
	target.height = kHeight;
	target.format = DRM_FORMAT_XRGB8888;
	target.pitch[0] = kWidth * 4;
	check("target", dev.alloc(kWidth * kHeight * 4, &handle));
	check("target", dev.export_fd(handle, &target.fd[0]));
	check("target", dev.map(handle, kWidth * kHeight * 4, &map));

	printf("%s\n", gles.renderer());
	compare_pictures(handle, (const uint8_t *)map);
	// twice, to see how steady the numbers are
	for (int i = 0; i < 2; i++) {
		run(false, length);
		run(true, length);
	}
	etnablit_close(eb);
}
