// SPDX-License-Identifier: GPL-2.0-or-later
// Decodes H.264 with the V4L2 decoder into buffers that the display and the GPU can
// read directly. ffmpeg only unpacks the file. Functions return 0 or -errno.
#pragma once

#include <cstdint>
#include <deque>
#include <vector>

#include <sys/types.h>

#include "etnablit.h"

class Video {
public:
	Video() = default;
	~Video();
	Video(const Video &) = delete;
	Video &operator=(const Video &) = delete;

	// Plays the file again and again
	int open(const char *file);

	// The decoder's buffers (YUV420) and the part of them that holds the picture
	const std::vector<etnablit_buffer> &buffers() const { return buffers_; }
	const etnablit_rect &crop() const { return crop_; }
	bool bt709() const { return bt709_; }
	double frame_time() const { return frame_time_; }	// seconds

	// Moves data in and out of the decoder without waiting for it
	int pump();
	// Wait for POLLIN | POLLOUT on this before the next pump(). -1: nothing to wait for
	int poll_fd() const { return ready_.size() < kReady && !ended_ ? fd_ : -1; }

	// The next frame in display order as an index into buffers(), or -1 if there is
	// none yet. Give it back with release() when nothing reads it any more.
	int front() const { return ready_.empty() ? -1 : ready_.front(); }
	void pop() { ready_.pop_front(); }
	int release(int index);

	bool ended() const { return ended_ && ready_.empty(); }
	unsigned errors() const { return errors_; }

private:
	static constexpr size_t kReady = 3;	// decoded frames to hold
	struct Input {
		uint8_t *map;
		size_t size;
	};

	int probe(const char *file);
	int start_ffmpeg(const char *file);
	int find_decoder();
	int setup_input();
	int setup_output();
	int feed(uint32_t index);
	// One access unit, or 0 at the end of the stream
	ssize_t next_unit(uint8_t *dst, size_t max);

	int fd_ = -1, pipe_ = -1;
	pid_t ffmpeg_ = -1;
	int width_ = 0, height_ = 0;
	double frame_time_ = 0;
	bool bt709_ = false, pipe_ended_ = false, draining_ = false, ended_ = false;
	unsigned errors_ = 0;
	std::vector<uint8_t> data_;	// read from the pipe, not decoded yet
	std::vector<Input> inputs_;
	std::vector<etnablit_buffer> buffers_;
	etnablit_rect crop_ = {};
	std::deque<int> ready_;
};
