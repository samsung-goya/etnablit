// SPDX-License-Identifier: GPL-2.0-or-later
// A typical tablet screen, animated: a wallpaper that moves sideways, a scrolling
// list, two translucent bars, and a dialog that fades in and out over a dimmed screen.
#pragma once

#include "device.h"
#include "etnablit.h"

class Scene {
public:
	static constexpr int kMaxLayers = 6;

	// Returns 0 or -errno
	int create(eb2d::Device &dev, int width, int height);
	// Fills in the layers of a frame and returns how many there are
	int layers(unsigned frame, etnablit_layer *out) const;

private:
	int width_ = 0, height_ = 0;
	etnablit_buffer wallpaper_ = {}, list_ = {}, status_ = {}, nav_ = {}, dialog_ = {};
};
