// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <csignal>

enum class PlayerUi { kNone, kStill, kFade };

// Plays a file for some seconds (0: until *stop is set) and prints how it went.
// use_gpu: draw the video with the GPU instead of handing it to the display.
// Returns the exit status of the program.
int play_video(const char *file, bool use_gpu, PlayerUi ui, double length,
	       const volatile sig_atomic_t *stop);
