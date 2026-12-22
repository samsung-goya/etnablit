// SPDX-License-Identifier: GPL-2.0-or-later
#include "player.h"

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <vector>

#include <drm/drm_fourcc.h>
#include <poll.h>
#include <unistd.h>

#include "device.h"
#include "display.h"
#include "etnablit.h"
#include "scene.h"
#include "video.h"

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

// The largest picture of the same shape in the middle of the screen
static etnablit_rect fit(const etnablit_rect &crop, int width, int height)
{
	const int cw = crop.right - crop.left, ch = crop.bottom - crop.top;
	const int w = std::min(width, height * cw / ch) & ~1;
	const int h = std::min(height, width * ch / cw) & ~1;
	const int x = (width - w) / 2 & ~1, y = (height - h) / 2 & ~1;
	return {x, y, x + w, y + h};
}

int play_video(const char *file, bool use_gpu, PlayerUi ui, double length,
	       const volatile sig_atomic_t *stop)
{
	Video video;
	Display display;
	eb2d::Device dev;
	Controls controls;
	etnablit *eb = nullptr;

	int ret = video.open(file);
	if (ret)
		return fail(file, ret);
	if ((ret = display.open()))
		return fail("no usable screen", ret);
	const int width = display.width(), height = display.height();
	const etnablit_rect dst = fit(video.crop(), width, height);

	std::vector<uint32_t> video_fb(video.buffers().size());
	if (!use_gpu) {
		Display::Update u;
		u.set_ui = u.set_video = true;
		u.crop = video.crop();
		u.dst = dst;
		u.bt709 = video.bt709();
		ret = display.use_video_plane();
		for (size_t i = 0; !ret && i < video_fb.size(); i++)
			ret = display.import(video.buffers()[i], &video_fb[i]);
		u.video_fb = video_fb[0];
		if (!ret)
			ret = display.test(u);
		if (ret)
			return fail("the display cannot show this video by itself", ret);
	}

	etnablit_buffer screen[2];
	uint32_t screen_fb[2];
	for (int i = 0; i < 2; i++) {
		ret = display.create_buffer(&screen[i], &screen_fb[i],
					    use_gpu ? DRM_FORMAT_XRGB8888 : DRM_FORMAT_ARGB8888);
		if (ret)
			return fail("screen buffer", ret);
	}
	if ((ret = dev.open(nullptr)) || (ret = etnablit_open(nullptr, &eb)))
		return fail("GPU", ret);
	if ((ret = controls.create(dev, width, height)))
		return fail("controls", ret);

	// Draws the controls over the video, or over a hole for it
	auto compose = [&](int target, int frame, const Controls::State &state, int *fence) {
		etnablit_layer layers[1 + Controls::kMaxLayers] = {};
		layers[0].buffer = use_gpu ? &video.buffers()[frame] : nullptr;
		const etnablit_rect &c = video.crop();
		layers[0].crop = {(float)c.left, (float)c.top, (float)c.right, (float)c.bottom};
		layers[0].dst = dst;
		layers[0].blend = ETNABLIT_BLEND_NONE;
		layers[0].yuv = video.bt709() ? ETNABLIT_BT709_LIMITED : ETNABLIT_BT601_LIMITED;
		layers[0].alpha = 255;
		layers[0].acquire_fence = -1;
		etnablit_frame f = {&screen[target], 0xff000000, layers, 1, !use_gpu};
		f.num_layers += controls.layers(state, layers + 1);
		return etnablit_compose(eb, &f, fence);
	};

	const double refresh = display.refresh_time(), frame_time = video.frame_time();
	const double kLead = 0.003;	// a commit needs this long before the refresh
	double last = 0;		// the latest known refresh
	double start = 0;		// when the first frame was due
	double first_time = 0, cpu = 0;
	unsigned decoded = 0;		// frames taken from the decoder
	unsigned shown = 0, late = 0, decoder_late = 0, skipped = 0, drawn = 0;
	int on_screen = -1, next = -1;	// video buffers
	int target = 0;
	int pending = -1;		// signals when the last commit is on the screen
	double pending_due = 0;
	Controls::State state = {}, wanted = {};
	bool ui_known = false;

	while (!*stop) {
		if ((ret = video.pump()))
			return fail("decoder", ret);
		if (video.ended())
			break;

		if (pending >= 0) {
			ret = eb2d::fence_wait(pending, 0);
			if (ret && ret != -ETIME)
				return fail("screen update", ret);
			if (!ret) {
				last = fence_time(pending);
				close(pending);
				pending = -1;
				if (next >= 0) {
					if (on_screen >= 0 && (ret = video.release(on_screen)))
						return fail("decoder", ret);
					on_screen = next;
					next = -1;
					if (!shown++)
						start = last;	// was a guess
					else
						late += last - pending_due > refresh;
				}
			}
		}

		double wake = 1;	// seconds from now
		if (pending < 0) {
			const double now = seconds(CLOCK_MONOTONIC);
			// when a commit made now would be on the screen
			const double at = last + ceil((now + kLead - last) / refresh) * refresh;
			auto due = [&](unsigned n) { return start + n * frame_time; };
			if (length && start && at - start >= length)
				break;

			// The newest frame that is nearer to this refresh than to the next
			int frame = -1;
			while (video.front() >= 0 && (!start || due(decoded) <= at + refresh / 2)) {
				if (frame >= 0) {
					skipped++;
					if ((ret = video.release(frame)))
						return fail("decoder", ret);
				}
				if (!start) {
					start = at;
					first_time = now;
					cpu = seconds(CLOCK_PROCESS_CPUTIME_ID);
				}
				frame = video.front();
				video.pop();
				pending_due = due(decoded++);
			}
			decoder_late += frame >= 0 && at - pending_due > refresh;

			if (start)
				wanted = ui == PlayerUi::kNone ? Controls::State{} :
					 ui == PlayerUi::kStill ? Controls::State{255, 255, 0} :
					 Controls::at(at - start);
			const bool new_ui = start && (!ui_known || !(wanted == state));

			Display::Update u;
			int fence = -1;
			const int source = frame >= 0 ? frame : on_screen;
			if (!use_gpu) {
				u.set_video = frame >= 0;
				u.video_fb = frame >= 0 ? video_fb[frame] : 0;
				u.crop = video.crop();
				u.dst = dst;
				u.bt709 = video.bt709();
			}
			if (new_ui || (use_gpu && frame >= 0)) {
				u.set_ui = true;
				if (use_gpu || !wanted.empty()) {
					ret = compose(target, source, wanted, &fence);
					if (ret)
						return fail("compose", ret);
					u.ui_fb = screen_fb[target];
					u.ui_fence = fence;
					target ^= 1;
					drawn++;
				}
				state = wanted;
				ui_known = true;
			}
			if (u.set_ui || u.set_video) {
				ret = display.commit(u, &pending);
				if (fence >= 0)
					close(fence);
				if (ret)
					return fail("show", ret);
				next = frame;
			} else if (start) {
				// Sleep until just after the refresh before the one where the
				// next frame belongs. Fades need every refresh.
				double until = ceil((due(decoded) - refresh / 2 - last) / refresh);
				wake = last + (until - 1) * refresh + 0.001 - now;
				if (ui == PlayerUi::kFade)
					wake = std::min(wake, 0.05);
				wake = std::max(wake, 0.001);
				if (video.front() < 0 && wake <= 0.001)
					wake = 0.1;	// the decoder is behind and wakes us
			}
		}

		pollfd fds[] = {{video.poll_fd(), POLLIN | POLLOUT, 0}, {pending, POLLIN, 0}};
		const timespec t = {(time_t)wake, (long)(fmod(wake, 1) * 1e9)};
		if (ppoll(fds, 2, &t, nullptr) < 0 && errno != EINTR)
			return fail("poll", -errno);
	}

	const double end = seconds(CLOCK_MONOTONIC);
	if (pending >= 0) {
		eb2d::fence_wait(pending, 1000);
		close(pending);
	}
	if (shown)
		printf("video by the %s: %u frames in %.1f s, %u late (%u because of the "
		       "decoder), %u skipped, %u decoding errors; "
		       "%u screens drawn by the GPU; %.2f ms of CPU time per frame\n",
		       use_gpu ? "GPU" : "display", shown, end - first_time, late, decoder_late,
		       skipped,
		       video.errors(), drawn,
		       (seconds(CLOCK_PROCESS_CPUTIME_ID) - cpu) * 1e3 / shown);
	etnablit_close(eb);
	return !shown;
}
