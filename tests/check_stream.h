// SPDX-License-Identifier: GPL-2.0-or-later
// The kernel does not check command streams on this GPU, so the tests do.
#pragma once

#include <map>
#include <string>
#include <vector>

#include "etnablit.h"
#include "stream.h"

// sizes: GEM handle to size in bytes. Returns an empty string if the job is safe.
// drawn: receives the rectangles of all draws, in order.
std::string check_stream(const eb2d::Stream &s, const std::map<uint32_t, size_t> &sizes,
			 std::vector<etnablit_rect> *drawn = nullptr);
