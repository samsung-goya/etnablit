// SPDX-License-Identifier: GPL-2.0-or-later
// Shows full-screen buffers through atomic KMS. Functions return 0 or -errno.
#pragma once

#include <cstdint>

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

	// An XRGB8888 screen buffer. It is freed with the display.
	int create_buffer(etnablit_buffer *b, uint32_t *fb);

	// Shows fb once in_fence has signalled (-1: at once). The last commit must have
	// finished. out_fence signals when fb is on the screen, so the buffer that was
	// there before is free again.
	int show(uint32_t fb, int in_fence, int *out_fence);

private:
	int try_card(const char *path);
	int find_pipe();
	int find_plane(int crtc_index);
	uint32_t property(uint32_t object, uint32_t type, const char *name, uint64_t *value);

	int fd_ = -1;
	uint32_t width_ = 0, height_ = 0;
	uint32_t connector_ = 0, crtc_ = 0, plane_ = 0, mode_blob_ = 0;
	bool mode_set_ = false;
	static constexpr int kProps = 15;
	uint32_t prop_ids_[kProps] = {};
};

// When a sync file signalled, in seconds on CLOCK_MONOTONIC. 0 if it has not yet.
double fence_time(int fd);
