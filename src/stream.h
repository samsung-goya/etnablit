// SPDX-License-Identifier: GPL-2.0-or-later
// Command stream builder for the 2D pipe.
#pragma once

#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <vector>

#include "regs/cmdstream.xml.h"
#include "regs/common.xml.h"
#include "regs/state.xml.h"
#include "regs/state_2d.xml.h"

namespace eb2d {

struct Reloc {
	uint32_t word;		// index into Stream::words
	uint32_t handle;	// GEM handle
	uint32_t offset;	// bytes into the buffer
	bool write;
};

// One GPU job. Every command starts on a 64-bit boundary, as the front end requires.
class Stream {
public:
	std::vector<uint32_t> words;
	std::vector<Reloc> relocs;

	// Every job must sit between begin() and end(). This core ignores a page table
	// switch while the 2D pipe is selected, and the kernel does not know that: the
	// next job, from any process, would then draw into this process's memory. So a
	// job selects the 2D pipe itself and leaves the 3D pipe selected.
	void begin() { select_pipe(VIVS_GL_PIPE_SELECT_PIPE(1)); }
	void end()
	{
		flush();
		select_pipe(VIVS_GL_PIPE_SELECT_PIPE(0));
	}

	void clear()
	{
		words.clear();
		relocs.clear();
	}

	void state(uint32_t reg, uint32_t value) { states(reg, &value, 1); }

	void states(uint32_t reg, std::initializer_list<uint32_t> v)
	{
		states(reg, v.begin(), v.size());
	}

	void states(uint32_t reg, const uint32_t *v, size_t n)
	{
		header(reg, n);
		for (size_t i = 0; i < n; i++)
			words.push_back(v[i]);
		align();
	}

	void address(uint32_t reg, uint32_t handle, uint32_t offset, bool write)
	{
		header(reg, 1);
		relocs.push_back({(uint32_t)words.size(), handle, offset, write});
		words.push_back(offset);
	}

	// Rectangles for the command set in DEST_CONFIG; 1 to 255 of them.
	void draw_begin(unsigned count)
	{
		words.push_back(VIV_FE_DRAW_2D_HEADER_OP_DRAW_2D |
				VIV_FE_DRAW_2D_HEADER_COUNT(count));
		words.push_back(0);
	}
	void draw_rect(int x1, int y1, int x2, int y2)
	{
		words.push_back(VIV_FE_DRAW_2D_TOP_LEFT_X(x1) | VIV_FE_DRAW_2D_TOP_LEFT_Y(y1));
		words.push_back(VIV_FE_DRAW_2D_BOTTOM_RIGHT_X(x2) |
				VIV_FE_DRAW_2D_BOTTOM_RIGHT_Y(y2));
	}
	// The 2D engine wants three dummy state writes after each draw.
	void draw_end()
	{
		for (int i = 0; i < 3; i++)
			state(4, 0);
	}

	// Write back the 2D cache and wait, so the next draw can read the result.
	void flush()
	{
		state(VIVS_GL_FLUSH_CACHE, VIVS_GL_FLUSH_CACHE_PE2D);
		sync_pe();
	}

private:
	void select_pipe(uint32_t pipe)
	{
		sync_pe();
		state(VIVS_GL_PIPE_SELECT, pipe);
	}
	void sync_pe()
	{
		uint32_t token = VIVS_GL_SEMAPHORE_TOKEN_FROM(SYNC_RECIPIENT_FE) |
				 VIVS_GL_SEMAPHORE_TOKEN_TO(SYNC_RECIPIENT_PE);
		state(VIVS_GL_SEMAPHORE_TOKEN, token);
		words.push_back(VIV_FE_STALL_HEADER_OP_STALL);
		words.push_back(token);
	}
	void header(uint32_t reg, size_t n)
	{
		words.push_back(VIV_FE_LOAD_STATE_HEADER_OP_LOAD_STATE |
				VIV_FE_LOAD_STATE_HEADER_COUNT(n) |
				VIV_FE_LOAD_STATE_HEADER_OFFSET(reg >> 2));
	}
	void align()
	{
		if (words.size() & 1)
			words.push_back(0);
	}
};

} // namespace eb2d
