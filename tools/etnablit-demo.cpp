// SPDX-License-Identifier: GPL-2.0-or-later
// Shows the animated scene on the screen, one new frame per refresh.
//   etnablit-demo [--gles | --gles-native] [seconds]
// --gles-native: the layers are already in the GPU's own layout, the best case for GLES
//
// Or plays an H.264 file with controls over it that come and go.
//   etnablit-demo --video FILE [--video-gpu] [--ui none|still|fade] [seconds]
// The display shows the decoder's buffers itself, and the GPU only draws the controls,
// when they change. --video-gpu: the GPU draws the video too, to compare.
#include <cerrno>
#include <cmath>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>

#include <drm/drm_fourcc.h>
#include <unistd.h>

#include "device.h"
#include "display.h"
#include "etnablit.h"
#ifdef HAVE_GLES
#include "gles.h"
#endif
#include "player.h"
#include "scene.h"

static volatile sig_atomic_t stop;

static double seconds(clockid_t clock)
{
	timespec t;
	clock_gettime(clock, &t);
	return t.tv_sec + t.tv_nsec * 1e-9;
}

static int fail(const char *what, int ret)
{
	fprintf(stderr, "%s: %s\n", what, strerror(-ret));
	return 1;
}

int main(int argc, char **argv)
{
	bool use_gles = false, native = false;
	double length = 0;	// 0: until stopped
	const char *video = nullptr;
	bool video_gpu = false;
	PlayerUi ui = PlayerUi::kFade;
	for (int i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "--gles"))
			use_gles = true;
		else if (!strcmp(argv[i], "--gles-native"))
			use_gles = native = true;
		else if (!strcmp(argv[i], "--video") && i + 1 < argc)
			video = argv[++i];
		else if (!strcmp(argv[i], "--video-gpu"))
			video_gpu = true;
		else if (!strcmp(argv[i], "--ui") && i + 1 < argc) {
			i++;
			ui = !strcmp(argv[i], "none") ? PlayerUi::kNone :
			     !strcmp(argv[i], "still") ? PlayerUi::kStill : PlayerUi::kFade;
		} else
			length = atof(argv[i]);
	}
	signal(SIGINT, [](int) { stop = 1; });
	signal(SIGTERM, [](int) { stop = 1; });
	if (video)
		return play_video(video, video_gpu, ui, length, &stop);

	Display display;
	eb2d::Device dev;
	Scene scene;
	etnablit *eb = nullptr;
	etnablit_buffer screen[2];
	uint32_t fb[2];

	int ret = display.open();
	if (ret)
		return fail("no usable screen", ret);
	for (int i = 0; i < 2; i++)
		if ((ret = display.create_buffer(&screen[i], &fb[i], DRM_FORMAT_XRGB8888)))
			return fail("screen buffer", ret);
	if ((ret = dev.open(nullptr)) || (ret = etnablit_open(nullptr, &eb)))
		return fail("GPU", ret);
	if ((ret = scene.create(dev, display.width(), display.height())))
		return fail("scene", ret);
#ifdef HAVE_GLES
	Gles gles;
	if (use_gles && (ret = gles.open(native)))
		return fail("OpenGL ES", ret);
#else
	if (use_gles || native)
		return fail("--gles", -ENOTSUP);
#endif

	double start = 0, cpu = 0, last = 0, refresh = 1;
	unsigned frame = 0, late = 0;
	int shown = -1;		// signals when the last frame is on the screen
	while (!stop && (!start || !length || last - start < length)) {
		etnablit_layer layers[Scene::kMaxLayers];
		etnablit_frame f = {&screen[frame & 1], 0, layers, 0, false};
		f.num_layers = scene.layers(frame, layers);
		// This buffer is still on the screen until then, so the GPU has to wait
		layers[0].acquire_fence = shown;

		int done;
#ifdef HAVE_GLES
		ret = use_gles ? gles.compose(&f, &done) : etnablit_compose(eb, &f, &done);
#else
		ret = etnablit_compose(eb, &f, &done);
#endif
		if (ret)
			return fail("compose", ret);

		if (shown >= 0) {
			if ((ret = eb2d::fence_wait(shown, 1000)))
				return fail("screen update", ret);
			double t = fence_time(shown);
			close(shown);
			if (frame > 10) {	// the first ones include setting things up
				if (!start) {
					start = t;
					cpu = seconds(CLOCK_PROCESS_CPUTIME_ID);
				} else {
					refresh = fmin(refresh, t - last);
					late += lround((t - last) / refresh) - 1;
				}
			}
			last = t;
		}
		if ((ret = display.show(fb[frame & 1], done, &shown)))
			return fail("show", ret);
		close(done);
		frame++;
	}
	if (last > start && start)
		printf("%s: %.1f fps, %u refreshes missed in %.0f s, %.2f ms of CPU time per frame\n",
		       native ? "GLES, native layers" : use_gles ? "GLES" : "2D", (frame - 12) / (last - start), late, last - start,
		       (seconds(CLOCK_PROCESS_CPUTIME_ID) - cpu) * 1e3 / (frame - 12));
	etnablit_close(eb);
}
