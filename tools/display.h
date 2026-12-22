// SPDX-License-Identifier: GPL-2.0-or-later
// Shows a full-screen buffer, and optionally a video below it, through atomic KMS.
// Functions return 0 or -errno.
#pragma once

#include <cstdint>
#include <vector>

#include "etnablit.h"

class Display {
public:
	Display() = default;
	~Display();
	Display(const Display &) = delete;
	Display &operator=(const Display &) = delete;

	// Uses the first card with a connected screen, in the screen's preferred mode
	int open();
	uint32_t width() const { return width_; }
	uint32_t height() const { return height_; }

	double refresh_time() const { return refresh_time_; }	// seconds

	// A screen buffer, XRGB8888 or ARGB8888. It is freed with the display.
	int create_buffer(etnablit_buffer *b, uint32_t *fb, uint32_t format);
	// Makes someone else's buffer known to the display
	int import(const etnablit_buffer &b, uint32_t *fb);

	// What changes at a refresh. A plane that is not mentioned keeps what it shows
	// and costs nothing.
	struct Update {
		bool set_ui = false;
		uint32_t ui_fb = 0;	// 0: switch the plane off
		int ui_fence = -1;	// show it once this has signalled

		bool set_video = false;
		uint32_t video_fb = 0;	// 0: switch the plane off
		etnablit_rect crop = {}, dst = {};
		bool bt709 = false;
	};
	// Puts the video below the UI, which then needs straight alpha and opaque pixels
	// everywhere outside the video. -EOPNOTSUPP if the display cannot do that.
	int use_video_plane();
	// Would commit() accept this?
	int test(const Update &update) { return submit(update, true, nullptr); }
	// The last commit must have finished. out_fence signals when the change is on the
	// screen, so the buffers that were there before are free again.
	int commit(const Update &update, int *out_fence) { return submit(update, false, out_fence); }
	// The same for one full-screen buffer
	int show(uint32_t fb, int in_fence, int *out_fence);

private:
	int try_card(const char *path);
	int find_pipe();
	int find_planes(int crtc_index);
	uint32_t property(uint32_t object, uint32_t type, const char *name, uint64_t *value);
	int submit(const Update &update, bool test, int *out_fence);

	struct Known {
		uint32_t object;
		const char *name;
		uint32_t id;
	};

	int fd_ = -1;
	uint32_t width_ = 0, height_ = 0;
	double refresh_time_ = 0;
	uint32_t connector_ = 0, crtc_ = 0, plane_ = 0, video_plane_ = 0, mode_blob_ = 0;
	bool mode_set_ = false, video_below_ = false;
	std::vector<Known> known_;	// property ids, looked up once
};

// When a sync file signalled, in seconds on CLOCK_MONOTONIC. 0 if it has not yet.
double fence_time(int fd);
