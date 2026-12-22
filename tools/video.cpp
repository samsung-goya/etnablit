// SPDX-License-Identifier: GPL-2.0-or-later
#include "video.h"

#include <algorithm>
#include <cerrno>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include <drm/drm_fourcc.h>
#include <fcntl.h>
#include <linux/videodev2.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

static constexpr size_t kMaxUnit = 1024 * 1024;

static int xioctl(int fd, unsigned long req, void *arg)
{
	int ret;

	do {
		ret = ioctl(fd, req, arg);
	} while (ret < 0 && errno == EINTR);

	return ret < 0 ? -errno : 0;
}

static v4l2_buffer buffer(uint32_t type, uint32_t index)
{
	v4l2_buffer b = {};
	b.type = type;
	b.memory = V4L2_MEMORY_MMAP;
	b.index = index;
	return b;
}

// Starts a program and returns its output as a pipe
static int spawn(const char *const *argv, pid_t *pid)
{
	int fds[2];
	if (pipe2(fds, O_CLOEXEC))
		return -errno;
	*pid = fork();
	if (!*pid) {
		dup2(fds[1], 1);
		execvp(argv[0], const_cast<char *const *>(argv));
		_exit(127);
	}
	close(fds[1]);
	if (*pid < 0) {
		int ret = -errno;
		close(fds[0]);
		return ret;
	}
	return fds[0];
}

Video::~Video()
{
	if (ffmpeg_ > 0) {
		// not SIGTERM: it may be stuck writing to the pipe
		kill(ffmpeg_, SIGKILL);
		waitpid(ffmpeg_, nullptr, 0);
	}
	if (pipe_ >= 0)
		close(pipe_);
	for (const Input &i : inputs_)
		munmap(i.map, i.size);
	for (const etnablit_buffer &b : buffers_)
		close(b.fd[0]);
	if (fd_ >= 0)
		close(fd_);
}

int Video::probe(const char *file)
{
	const char *const argv[] = {"ffprobe", "-v", "error", "-select_streams", "v:0",
		"-show_entries", "stream=codec_name,width,height,r_frame_rate,color_space",
		"-of", "default=nw=1", file, nullptr};
	pid_t pid = -1;
	int out = spawn(argv, &pid);
	if (out < 0)
		return out;

	FILE *f = fdopen(out, "r");
	char line[128];
	int num = 0, den = 0;
	bool h264 = false, matrix = false;
	while (f && fgets(line, sizeof(line), f)) {
		sscanf(line, "width=%d", &width_);
		sscanf(line, "height=%d", &height_);
		sscanf(line, "r_frame_rate=%d/%d", &num, &den);
		h264 |= !strcmp(line, "codec_name=h264\n");
		if (!strncmp(line, "color_space=", 12) && strcmp(line + 12, "unknown\n")) {
			matrix = true;
			bt709_ = !strcmp(line + 12, "bt709\n");
		}
	}
	if (f)
		fclose(f);
	waitpid(pid, nullptr, 0);

	if (!h264 || width_ <= 0 || height_ <= 0 || num <= 0 || den <= 0)
		return -EINVAL;
	if (!matrix)
		bt709_ = height_ >= 720;	// what players assume
	frame_time_ = (double)den / num;
	return 0;
}

int Video::start_ffmpeg(const char *file)
{
	// the delimiters make it easy to find where one frame's data ends
	const char *const argv[] = {"ffmpeg", "-nostdin", "-v", "error", "-stream_loop", "-1",
		"-i", file, "-map", "0:v:0", "-c", "copy", "-bsf:v",
		"h264_mp4toannexb,h264_metadata=aud=insert", "-f", "h264", "-", nullptr};
	pipe_ = spawn(argv, &ffmpeg_);
	return std::min(pipe_, 0);
}

ssize_t Video::next_unit(uint8_t *dst, size_t max)
{
	size_t end = 0, from = 4;
	for (;;) {
		const uint8_t *d = data_.data();
		const size_t size = data_.size();
		for (; from + 3 < size && !end; from++)
			if (!d[from] && !d[from + 1] && d[from + 2] == 1 &&
			    (d[from + 3] & 31) == 9 /* delimiter */)
				end = d[from - 1] ? from : from - 1;
		if (end || pipe_ended_)
			break;

		data_.resize(size + 65536);
		ssize_t n = read(pipe_, &data_[size], 65536);
		if (n < 0 && errno != EINTR)
			return -errno;
		pipe_ended_ = !n;
		data_.resize(size + std::max<ssize_t>(n, 0));
	}
	if (!end)
		end = data_.size();
	if (end > max)
		return -E2BIG;
	memcpy(dst, data_.data(), end);
	data_.erase(data_.begin(), data_.begin() + end);
	return end;
}

int Video::find_decoder()
{
	for (int i = 0; i < 16; i++) {
		char path[32];
		snprintf(path, sizeof(path), "/dev/video%d", i);
		fd_ = ::open(path, O_RDWR | O_NONBLOCK | O_CLOEXEC);
		if (fd_ < 0)
			continue;

		// A decoder takes H.264 in and gives pictures out
		bool in = false, out = false;
		v4l2_fmtdesc d = {};
		d.type = V4L2_BUF_TYPE_VIDEO_OUTPUT;
		for (; !xioctl(fd_, VIDIOC_ENUM_FMT, &d); d.index++)
			in |= d.pixelformat == V4L2_PIX_FMT_H264;
		d = {};
		d.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
		for (; !xioctl(fd_, VIDIOC_ENUM_FMT, &d); d.index++)
			out |= d.pixelformat == V4L2_PIX_FMT_YUV420;
		if (in && out)
			return 0;
		close(fd_);
		fd_ = -1;
	}
	return -ENODEV;
}

int Video::feed(uint32_t index)
{
	v4l2_buffer b = buffer(V4L2_BUF_TYPE_VIDEO_OUTPUT, index);
	ssize_t size = next_unit(inputs_[index].map, inputs_[index].size);
	if (size < 0)
		return size;
	if (size) {
		b.bytesused = size;
		return xioctl(fd_, VIDIOC_QBUF, &b);
	}
	if (draining_)
		return 0;
	draining_ = true;
	v4l2_decoder_cmd stop = {};
	stop.cmd = V4L2_DEC_CMD_STOP;
	return xioctl(fd_, VIDIOC_DECODER_CMD, &stop);
}

int Video::setup_input()
{
	int type = V4L2_BUF_TYPE_VIDEO_OUTPUT;
	v4l2_format f = {};
	f.type = type;
	f.fmt.pix.width = width_;
	f.fmt.pix.height = height_;
	f.fmt.pix.pixelformat = V4L2_PIX_FMT_H264;
	f.fmt.pix.sizeimage = kMaxUnit;
	int ret = xioctl(fd_, VIDIOC_S_FMT, &f);
	v4l2_requestbuffers r = {};
	r.count = 4;
	r.type = type;
	r.memory = V4L2_MEMORY_MMAP;
	if (!ret)
		ret = xioctl(fd_, VIDIOC_REQBUFS, &r);
	for (uint32_t i = 0; !ret && i < r.count; i++) {
		v4l2_buffer b = buffer(type, i);
		ret = xioctl(fd_, VIDIOC_QUERYBUF, &b);
		if (ret)
			break;
		void *map = mmap(nullptr, b.length, PROT_READ | PROT_WRITE, MAP_SHARED, fd_,
				 b.m.offset);
		if (map == MAP_FAILED)
			return -errno;
		inputs_.push_back({(uint8_t *)map, b.length});
	}
	for (uint32_t i = 0; !ret && i < r.count; i++)
		ret = feed(i);
	// The headers are queued by now, so this also parses them
	return ret ? ret : xioctl(fd_, VIDIOC_STREAMON, &type);
}

int Video::setup_output()
{
	int type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
	v4l2_format f = {};
	f.type = type;
	int ret = xioctl(fd_, VIDIOC_G_FMT, &f);
	if (ret)
		return ret;
	// The default is NV12, which the overlay cannot show
	f.fmt.pix.pixelformat = V4L2_PIX_FMT_YUV420;
	ret = xioctl(fd_, VIDIOC_S_FMT, &f);
	if (ret)
		return ret;
	const int width = f.fmt.pix.width, height = f.fmt.pix.height;
	const uint32_t pitch = f.fmt.pix.bytesperline;

	crop_ = {0, 0, width, height};
	v4l2_selection sel = {};
	sel.type = type;
	sel.target = V4L2_SEL_TGT_COMPOSE;
	if (!xioctl(fd_, VIDIOC_G_SELECTION, &sel))
		crop_ = {sel.r.left, sel.r.top, sel.r.left + (int)sel.r.width,
			 sel.r.top + (int)sel.r.height};

	v4l2_control min = {V4L2_CID_MIN_BUFFERS_FOR_CAPTURE, 0};
	if (xioctl(fd_, VIDIOC_G_CTRL, &min))
		min.value = 8;
	v4l2_requestbuffers r = {};
	r.count = min.value + 8;	// H.264 may reorder, and we hold some
	r.type = type;
	r.memory = V4L2_MEMORY_MMAP;
	ret = xioctl(fd_, VIDIOC_REQBUFS, &r);
	for (uint32_t i = 0; !ret && i < r.count; i++) {
		v4l2_exportbuffer e = {};
		e.type = type;
		e.index = i;
		e.flags = O_RDWR | O_CLOEXEC;
		ret = xioctl(fd_, VIDIOC_EXPBUF, &e);
		if (ret)
			break;
		etnablit_buffer b = {};
		b.width = width;
		b.height = height;
		b.format = DRM_FORMAT_YUV420;
		b.fd[0] = b.fd[1] = b.fd[2] = e.fd;
		b.pitch[0] = pitch;
		b.pitch[1] = b.pitch[2] = pitch / 2;
		b.offset[1] = pitch * height;
		b.offset[2] = b.offset[1] + pitch / 2 * (height / 2);
		buffers_.push_back(b);
		ret = release(i);
	}
	return ret ? ret : xioctl(fd_, VIDIOC_STREAMON, &type);
}

int Video::open(const char *file)
{
	int ret = probe(file);
	if (!ret)
		ret = find_decoder();
	if (!ret)
		ret = start_ffmpeg(file);
	if (!ret)
		ret = setup_input();
	if (!ret)
		ret = setup_output();
	return ret;
}

int Video::release(int index)
{
	v4l2_buffer b = buffer(V4L2_BUF_TYPE_VIDEO_CAPTURE, index);
	return xioctl(fd_, VIDIOC_QBUF, &b);
}

int Video::pump()
{
	int ret;
	while (!draining_) {
		v4l2_buffer b = buffer(V4L2_BUF_TYPE_VIDEO_OUTPUT, 0);
		ret = xioctl(fd_, VIDIOC_DQBUF, &b);
		if (ret == -EAGAIN)
			break;
		if (!ret)
			ret = feed(b.index);
		if (ret)
			return ret;
	}
	while (!ended_ && ready_.size() < kReady) {
		v4l2_buffer b = buffer(V4L2_BUF_TYPE_VIDEO_CAPTURE, 0);
		ret = xioctl(fd_, VIDIOC_DQBUF, &b);
		if (ret == -EAGAIN)
			break;
		if (ret == -EPIPE) {
			ended_ = true;
			break;
		}
		if (ret)
			return ret;
		errors_ += !!(b.flags & V4L2_BUF_FLAG_ERROR);
		ended_ = b.flags & V4L2_BUF_FLAG_LAST;
		if (b.bytesused)
			ready_.push_back(b.index);
		else if ((ret = release(b.index)))
			return ret;
	}
	return 0;
}
