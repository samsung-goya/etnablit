// SPDX-License-Identifier: GPL-2.0-or-later
#include "check_stream.h"

#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <optional>
#include <set>

using namespace eb2d;

static constexpr uint32_t kMaxWords = 128 * 1024 / 4;	// kernel limit
static constexpr uint32_t kDummy = 4;			// written after each draw

static std::string text(const char *format, ...)
{
	char buffer[200];
	va_list args;
	va_start(args, format);
	vsnprintf(buffer, sizeof(buffer), format, args);
	va_end(args);
	return buffer;
}

// Registers a job may set. Everything else is refused.
static const std::set<uint32_t> known = {
	kDummy, VIVS_GL_PIPE_SELECT, VIVS_GL_FLUSH_CACHE, VIVS_GL_SEMAPHORE_TOKEN,
	VIVS_DE_DEST_ADDRESS, VIVS_DE_DEST_STRIDE, VIVS_DE_DEST_ROTATION_CONFIG,
	VIVS_DE_DEST_CONFIG, VIVS_DE_ROP, VIVS_DE_CLIP_TOP_LEFT, VIVS_DE_CLIP_BOTTOM_RIGHT,
	VIVS_DE_ALPHA_CONTROL, VIVS_DE_PE_DITHER_LOW, VIVS_DE_PE_DITHER_HIGH,
	VIVS_DE_CLEAR_PIXEL_VALUE32, VIVS_DE_SRC_ADDRESS, VIVS_DE_SRC_STRIDE,
	VIVS_DE_SRC_ROTATION_CONFIG, VIVS_DE_SRC_CONFIG, VIVS_DE_SRC_ORIGIN, VIVS_DE_SRC_SIZE,
	VIVS_DE_SRC_ROTATION_HEIGHT, VIVS_DE_CONFIG, VIVS_DE_ROT_ANGLE, VIVS_DE_ALPHA_MODES,
	VIVS_DE_GLOBAL_SRC_COLOR, VIVS_DE_GLOBAL_DEST_COLOR, VIVS_DE_COLOR_MULTIPLY_MODES,
	VIVS_DE_PE_TRANSPARENCY, VIVS_DE_PE_CONTROL, VIVS_DE_PATTERN_MASK_LOW,
	VIVS_DE_PATTERN_MASK_HIGH, VIVS_DE_PATTERN_BG_COLOR, VIVS_DE_PATTERN_FG_COLOR,
	VIVS_DE_PATTERN_CONFIG, VIVS_DE_UPLANE_ADDRESS, VIVS_DE_UPLANE_STRIDE,
	VIVS_DE_VPLANE_ADDRESS, VIVS_DE_VPLANE_STRIDE, VIVS_DE_STRETCH_FACTOR_LOW,
	VIVS_DE_STRETCH_FACTOR_HIGH, VIVS_DE_VR_SOURCE_IMAGE_LOW, VIVS_DE_VR_SOURCE_IMAGE_HIGH,
	VIVS_DE_VR_SOURCE_ORIGIN_LOW, VIVS_DE_VR_SOURCE_ORIGIN_HIGH,
	VIVS_DE_VR_TARGET_WINDOW_LOW, VIVS_DE_VR_TARGET_WINDOW_HIGH, VIVS_DE_VR_CONFIG,
	VIVS_DE_VR_CONFIG_EX,
};
static const std::set<uint32_t> addresses = {
	VIVS_DE_DEST_ADDRESS, VIVS_DE_SRC_ADDRESS, VIVS_DE_UPLANE_ADDRESS,
	VIVS_DE_VPLANE_ADDRESS,
};

static constexpr uint32_t kKernelWords = 77;	// 17 rows of 9 coefficients

static bool is_kernel(uint32_t r)
{
	return r >= VIVS_DE_FILTER_KERNEL(0) && r < VIVS_DE_FILTER_KERNEL(kKernelWords);
}

// Registers keep their value between jobs, even those of other programs, so a job
// has to set everything its commands depend on.
static const std::set<uint32_t> needed_by_clear = {
	VIVS_DE_DEST_ADDRESS, VIVS_DE_DEST_STRIDE, VIVS_DE_DEST_ROTATION_CONFIG,
	VIVS_DE_DEST_CONFIG, VIVS_DE_ROP, VIVS_DE_CLIP_TOP_LEFT, VIVS_DE_CLIP_BOTTOM_RIGHT,
	VIVS_DE_ALPHA_CONTROL, VIVS_DE_PE_DITHER_LOW, VIVS_DE_PE_DITHER_HIGH,
	VIVS_DE_CLEAR_PIXEL_VALUE32,
	// these do change what a clear writes
	VIVS_DE_GLOBAL_SRC_COLOR, VIVS_DE_GLOBAL_DEST_COLOR, VIVS_DE_COLOR_MULTIPLY_MODES,
	VIVS_DE_PE_TRANSPARENCY, VIVS_DE_PE_CONTROL,
};

static const std::set<uint32_t> needed_by_blit = {
	VIVS_DE_DEST_ADDRESS, VIVS_DE_DEST_STRIDE, VIVS_DE_DEST_ROTATION_CONFIG,
	VIVS_DE_DEST_CONFIG, VIVS_DE_ROP, VIVS_DE_CLIP_TOP_LEFT, VIVS_DE_CLIP_BOTTOM_RIGHT,
	VIVS_DE_ALPHA_CONTROL, VIVS_DE_ALPHA_MODES, VIVS_DE_PE_DITHER_LOW,
	VIVS_DE_PE_DITHER_HIGH, VIVS_DE_SRC_ADDRESS, VIVS_DE_SRC_STRIDE,
	VIVS_DE_SRC_ROTATION_CONFIG, VIVS_DE_SRC_CONFIG, VIVS_DE_SRC_ORIGIN, VIVS_DE_SRC_SIZE,
	VIVS_DE_SRC_ROTATION_HEIGHT, VIVS_DE_CONFIG, VIVS_DE_ROT_ANGLE,
	VIVS_DE_GLOBAL_SRC_COLOR, VIVS_DE_GLOBAL_DEST_COLOR, VIVS_DE_COLOR_MULTIPLY_MODES,
	VIVS_DE_PE_TRANSPARENCY, VIVS_DE_PE_CONTROL,
};
static const std::set<uint32_t> needed_by_brush = {
	VIVS_DE_PATTERN_MASK_LOW, VIVS_DE_PATTERN_MASK_HIGH, VIVS_DE_PATTERN_BG_COLOR,
	VIVS_DE_PATTERN_FG_COLOR, VIVS_DE_PATTERN_CONFIG,
};

// In addition to those of a blit
static const std::set<uint32_t> needed_by_filter = {
	VIVS_DE_UPLANE_ADDRESS, VIVS_DE_UPLANE_STRIDE, VIVS_DE_VPLANE_ADDRESS,
	VIVS_DE_VPLANE_STRIDE, VIVS_DE_STRETCH_FACTOR_LOW, VIVS_DE_STRETCH_FACTOR_HIGH,
	VIVS_DE_VR_SOURCE_IMAGE_LOW, VIVS_DE_VR_SOURCE_IMAGE_HIGH,
	VIVS_DE_VR_SOURCE_ORIGIN_LOW, VIVS_DE_VR_SOURCE_ORIGIN_HIGH,
	VIVS_DE_VR_TARGET_WINDOW_LOW, VIVS_DE_VR_TARGET_WINDOW_HIGH,
};

static uint32_t format_bytes(uint32_t de_format)
{
	switch (de_format) {
	case DE_FORMAT_A8R8G8B8:
	case DE_FORMAT_X8R8G8B8:
		return 4;
	case DE_FORMAT_R5G6B5:
	case DE_FORMAT_A4R4G4B4:
	case DE_FORMAT_X4R4G4B4:
	case DE_FORMAT_A1R5G5B5:
	case DE_FORMAT_X1R5G5B5:
		return 2;
	default:
		return 0;
	}
}

struct Rect {
	uint32_t left, top, right, bottom;
	bool empty() const { return left >= right || top >= bottom; }
};

// A rectangle of memory that a command reads or writes
struct Access {
	uint32_t handle;
	uint64_t offset, stride;
	uint64_t left, right;		// in bytes
	uint32_t top, bottom;
	bool write;
	unsigned command;

	uint64_t start() const { return offset + top * stride + left; }
	uint64_t end() const { return offset + (bottom - 1) * stride + right; }
	bool conflicts(const Access &o) const
	{
		if (handle != o.handle || !(write || o.write) || start() >= o.end() ||
		    o.start() >= end())
			return false;
		// In the same image, both can touch the same rows without meeting
		return offset != o.offset || stride != o.stride ||
		       (left < o.right && o.left < right && top < o.bottom && o.top < bottom);
	}
	bool same_pixels(const Access &o) const
	{
		return handle == o.handle && offset == o.offset && stride == o.stride &&
		       left == o.left && right == o.right && top == o.top && bottom == o.bottom;
	}
	// The engine reads garbage from a cache line that the same command writes to,
	// unless every pixel is written back to where it came from
	bool shares_line(const Access &o) const
	{
		return command == o.command && handle == o.handle && write != o.write &&
		       !same_pixels(o) &&
		       start() / 64 <= (o.end() - 1) / 64 && o.start() / 64 <= (end() - 1) / 64;
	}
};

class Checker {
public:
	Checker(const Stream &s, const std::map<uint32_t, size_t> &sizes) : s_(s), sizes_(sizes) {}
	std::string run();
	std::vector<etnablit_rect> drawn;

private:
	std::string load_state(size_t at);
	std::string draw(size_t at, unsigned count);
	std::string source(unsigned count, const Rect &target);
	std::string target(const Rect &r);
	std::string filter(uint32_t start);
	std::string kernel() const;
	std::string access(uint32_t address, uint32_t stride, uint32_t bytes, const Rect &r);
	std::string needs(const std::set<uint32_t> &regs) const;
	uint32_t reg(uint32_t r) const { return state_.at(r); }

	const Stream &s_;
	const std::map<uint32_t, size_t> &sizes_;
	std::map<uint32_t, uint32_t> state_;
	std::map<uint32_t, Reloc> bound_;	// address register to buffer
	std::map<uint32_t, Reloc> relocs_;	// by word
	std::optional<uint32_t> semaphore_;	// armed, waiting for a stall
	int dummies_ = 0;			// still expected after a draw
	std::vector<Access> unflushed_;
	unsigned command_ = 0;			// number of the current draw
	bool dirty_ = false;			// drawn since the last flush
	bool flushing_ = false;			// flushed, but not waited for
	bool chroma_ = false;			// read by a pass since the last flush
};

std::string Checker::load_state(size_t at)
{
	uint32_t header = s_.words[at];
	uint32_t count = header >> 16 & 0x3ff, r = (header & 0xffff) << 2;

	if (header & VIV_FE_LOAD_STATE_HEADER_FIXP)
		return "fixed point state load";
	if (!count || at + count >= s_.words.size())
		return "state load runs past the end";
	for (uint32_t i = 0; i < count; i++, r += 4) {
		uint32_t word = at + 1 + i, value = s_.words[word];
		auto reloc = relocs_.find(word);

		if (!known.count(r) && !is_kernel(r))
			return text("unknown register %05x", r);
		if (dummies_ && r != kDummy)
			return "draw without three dummy writes after it";
		if (r == kDummy && dummies_)
			dummies_--;
		if (addresses.count(r) != (reloc != relocs_.end()))
			return text("register %05x %s", r,
				    addresses.count(r) ? "needs a buffer" : "cannot take a buffer");
		if (reloc != relocs_.end()) {
			if (!sizes_.count(reloc->second.handle))
				return "unknown buffer";
			bound_[r] = reloc->second;
			relocs_.erase(reloc);
		}
		if (r == VIVS_GL_PIPE_SELECT && dirty_)
			return "pipe changed before a flush";
		if (r == VIVS_GL_FLUSH_CACHE)
			flushing_ = value & VIVS_GL_FLUSH_CACHE_PE2D;
		if (r == VIVS_GL_SEMAPHORE_TOKEN) {
			if (semaphore_)
				return "semaphore armed twice";
			semaphore_ = value;
		}
		state_[r] = value;
		if (r == VIVS_DE_VR_CONFIG) {
			std::string error = filter(value);
			if (!error.empty())
				return error;
		}
	}
	return "";
}

std::string Checker::needs(const std::set<uint32_t> &regs) const
{
	for (uint32_t r : regs)
		if (!state_.count(r))
			return text("register %05x was not set", r);
	return "";
}

// A blit reads a rectangle of the target rectangle's size, starting at the origin
std::string Checker::source(unsigned count, const Rect &target)
{
	const uint32_t width = target.right - target.left, height = target.bottom - target.top;
	uint32_t config = reg(VIVS_DE_SRC_CONFIG), stride = reg(VIVS_DE_SRC_STRIDE);
	uint32_t bytes = format_bytes(config >> 24 & 0x1f);
	uint32_t w = reg(VIVS_DE_SRC_ROTATION_CONFIG), h = reg(VIVS_DE_SRC_ROTATION_HEIGHT);
	uint32_t x = reg(VIVS_DE_SRC_ORIGIN) & 0xffff, y = reg(VIVS_DE_SRC_ORIGIN) >> 16;
	uint32_t angle = reg(VIVS_DE_ROT_ANGLE);
	bool brush = (reg(VIVS_DE_ROP) & 0xffff) == 0xf0f0;

	// anything but the source angle can hang the GPU
	if (angle & ~7u || (angle != DE_ROT_MODE_ROT0 && angle != DE_ROT_MODE_ROT270))
		return "unsafe rotation";
	if (!bytes || config & ~(0x1f000000u | VIVS_DE_SRC_CONFIG_SWIZZLE__MASK))
		return "bad source format";
	if (!w || !h || w > 0xffff || h > 0xffff || stride % 16 || stride > 0x3ffff ||
	    (uint64_t)w * bytes > stride)
		return "bad source size";
	if (bound_[VIVS_DE_SRC_ADDRESS].offset + (uint64_t)(h - 1) * stride + w * bytes >
	    sizes_.at(bound_[VIVS_DE_SRC_ADDRESS].handle))
		return "source outside the buffer";
	if (count > 1 && !brush)
		return "several rectangles would read the same source";
	if (angle)
		std::swap(w, h);
	if (x + width > w || y + height > h)
		return text("reads %ux%u at %u,%u of %ux%u", width, height, x, y, w, h);
	if (brush)
		return needs(needed_by_brush);
	Rect r = {x, y, x + width, y + height};
	if (angle)	// back to the buffer: right is up, down is right
		r = {y, w - (x + width), y + height, w - x};
	return access(VIVS_DE_SRC_ADDRESS, stride, bytes, r);
}

// Records that a command touches a rectangle, given in units of `bytes`
std::string Checker::access(uint32_t address, uint32_t stride, uint32_t bytes, const Rect &r)
{
	const Reloc &b = bound_[address];
	const bool write = address == VIVS_DE_DEST_ADDRESS;
	Access a = {b.handle, b.offset, stride, (uint64_t)r.left * bytes,
		    (uint64_t)r.right * bytes, r.top, r.bottom, write, command_};

	if (a.right > stride)
		return "rectangle wider than the pitch";
	if (a.end() > sizes_.at(b.handle))
		return write ? "rectangle outside the buffer" : "source outside the buffer";
	for (const Access &u : unflushed_) {
		if (a.shares_line(u))
			return "reads and writes the same cache line";
		if (a.conflicts(u) && !(a.command == u.command && a.same_pixels(u)))
			return write ? "draws over something that was not flushed"
				     : "reads something that was not flushed";
	}
	unflushed_.push_back(a);
	return "";
}

std::string Checker::target(const Rect &r)
{
	uint32_t bytes = format_bytes(reg(VIVS_DE_DEST_CONFIG) & 0x1f);
	uint32_t stride = reg(VIVS_DE_DEST_STRIDE);
	uint32_t clip0 = reg(VIVS_DE_CLIP_TOP_LEFT), clip1 = reg(VIVS_DE_CLIP_BOTTOM_RIGHT);

	command_++;
	if (!bound_[VIVS_DE_DEST_ADDRESS].write)
		return "target buffer not marked as written";
	if (!bytes)
		return "unknown target format";
	if (reg(VIVS_DE_DEST_ROTATION_CONFIG))
		return "rotated target";
	if (!stride || stride % 16 || stride > 0x3ffff)
		return "bad target pitch";
	if (r.empty())
		return "empty rectangle";
	if (r.left < (clip0 & 0xffff) || r.top < clip0 >> 16 || r.right > (clip1 & 0xffff) ||
	    r.bottom > clip1 >> 16)
		return "rectangle outside the clip";
	return access(VIVS_DE_DEST_ADDRESS, stride, bytes, r);
}

std::string Checker::kernel() const
{
	for (uint32_t row = 0; row < 17; row++) {
		int sum = 0;
		for (uint32_t i = row * 9; i < row * 9 + 9; i++) {
			auto word = state_.find(VIVS_DE_FILTER_KERNEL(i / 2));
			if (word == state_.end())
				return "filter kernel was not set";
			sum += (int16_t)(word->second >> (i % 2 * 16));
		}
		if (sum != 1 << 14)
			return text("filter kernel row %u adds up to %d", row, sum);
	}
	return "";
}

// Writing VR_CONFIG runs the filter engine
std::string Checker::filter(uint32_t start)
{
	if (!state_.count(VIVS_GL_PIPE_SELECT) || reg(VIVS_GL_PIPE_SELECT) != 1)
		return "draw without selecting the 2D pipe";
	std::string error = needs(needed_by_blit);
	if (error.empty())
		error = needs(needed_by_filter);
	if (error.empty())
		error = kernel();
	if (!error.empty())
		return error;

	const bool vertical = start == VIVS_DE_VR_CONFIG_START_VERTICAL_BLIT;
	const uint32_t command = reg(VIVS_DE_DEST_CONFIG) & VIVS_DE_DEST_CONFIG_COMMAND__MASK;
	if (start > 1 || command != (vertical ? VIVS_DE_DEST_CONFIG_COMMAND_VER_FILTER_BLT
					      : VIVS_DE_DEST_CONFIG_COMMAND_HOR_FILTER_BLT))
		return "filter and target command do not match";
	if (reg(VIVS_DE_ROT_ANGLE) || reg(VIVS_DE_CONFIG))
		return "the filter cannot rotate or mirror";

	const uint32_t i0 = reg(VIVS_DE_VR_SOURCE_IMAGE_LOW);
	const uint32_t i1 = reg(VIVS_DE_VR_SOURCE_IMAGE_HIGH);
	const uint32_t w0 = reg(VIVS_DE_VR_TARGET_WINDOW_LOW);
	const uint32_t w1 = reg(VIVS_DE_VR_TARGET_WINDOW_HIGH);
	const Rect image = {i0 & 0xffff, i0 >> 16, i1 & 0xffff, i1 >> 16};
	const Rect window = {w0 & 0xffff, w0 >> 16, w1 & 0xffff, w1 >> 16};
	const uint32_t step_x = reg(VIVS_DE_STRETCH_FACTOR_LOW);
	const uint32_t step_y = reg(VIVS_DE_STRETCH_FACTOR_HIGH);

	error = target(window);
	if (!error.empty())
		return error;
	drawn.push_back({(int)window.left, (int)window.top, (int)window.right,
			 (int)window.bottom});
	if (image.empty())
		return "empty source image";
	if ((vertical ? step_x : step_y) != 1 << 16)
		return "scales along the wrong axis";
	if (!(vertical ? step_y : step_x) || (vertical ? step_y : step_x) > 4 << 16)
		return "bad scale";

	// every sample must be inside the image, give or take the rounding of the step
	auto inside = [](uint32_t origin, uint32_t step, uint32_t n, uint32_t low,
			 uint32_t high) {
		uint64_t last = origin + (uint64_t)step * (n - 1);
		return origin >= low << 16 && last <= ((uint64_t)high << 16) + n;
	};
	if (!inside(reg(VIVS_DE_VR_SOURCE_ORIGIN_LOW), step_x, window.right - window.left,
		    image.left, image.right) ||
	    !inside(reg(VIVS_DE_VR_SOURCE_ORIGIN_HIGH), step_y, window.bottom - window.top,
		    image.top, image.bottom))
		return "samples outside the source image";

	// Half the size, rounded outwards
	const Rect half = {image.left / 2, image.top / 2, (image.right + 1) / 2,
			   (image.bottom + 1) / 2};
	const Rect pairs = {image.left / 2, image.top, (image.right + 1) / 2, image.bottom};
	const uint32_t stride = reg(VIVS_DE_SRC_STRIDE), u = reg(VIVS_DE_UPLANE_STRIDE);
	const uint32_t v = reg(VIVS_DE_VPLANE_STRIDE);
	const uint32_t format = reg(VIVS_DE_SRC_CONFIG) >> 24 & 0x1f;
	if (stride % 16)
		return "bad source size";
	const bool yuv = !format_bytes(format);
	if (yuv && chroma_)
		return "chroma cache was not flushed";
	chroma_ |= yuv;
	// the engine derives the chroma pitch from the first plane
	if ((format == DE_FORMAT_NV12 && u != stride) ||
	    (format == DE_FORMAT_YV12 && (u != stride / 2 || v != stride / 2)))
		return "bad chroma pitch";
	if ((format == DE_FORMAT_NV12 || format == DE_FORMAT_YV12) && stride < 32)
		return "pitch too small for planar YUV";
	switch (format) {
	case DE_FORMAT_YUY2:
	case DE_FORMAT_UYVY:
		error = access(VIVS_DE_SRC_ADDRESS, stride, 4, pairs);
		break;
	case DE_FORMAT_NV12:
		error = access(VIVS_DE_SRC_ADDRESS, stride, 1, image);
		if (error.empty())
			error = access(VIVS_DE_UPLANE_ADDRESS, u, 2, half);
		break;
	case DE_FORMAT_YV12:
		error = access(VIVS_DE_SRC_ADDRESS, stride, 1, image);
		if (error.empty())
			error = access(VIVS_DE_UPLANE_ADDRESS, u, 1, half);
		if (error.empty())
			error = access(VIVS_DE_VPLANE_ADDRESS, v, 1, half);
		break;
	default:
		if (!format_bytes(format))
			return "bad source format";
		error = access(VIVS_DE_SRC_ADDRESS, stride, format_bytes(format), image);
	}
	dirty_ = true;
	flushing_ = false;
	return error;
}

std::string Checker::draw(size_t at, unsigned count)
{
	if (!state_.count(VIVS_GL_PIPE_SELECT) || reg(VIVS_GL_PIPE_SELECT) != 1)
		return "draw without selecting the 2D pipe";
	if (!count || at + 2 + count * 2 > s_.words.size())
		return "bad rectangle count";
	if (!state_.count(VIVS_DE_DEST_CONFIG))
		return "draw without a target";
	uint32_t command = reg(VIVS_DE_DEST_CONFIG) & VIVS_DE_DEST_CONFIG_COMMAND__MASK;
	bool blit = command == VIVS_DE_DEST_CONFIG_COMMAND_BIT_BLT;
	bool stretch = command == VIVS_DE_DEST_CONFIG_COMMAND_STRETCH_BLT;
	if (!blit && !stretch && command != VIVS_DE_DEST_CONFIG_COMMAND_CLEAR)
		return "not a draw command";
	std::string error = needs(blit || stretch ? needed_by_blit : needed_by_clear);
	if (error.empty() && stretch)
		error = needs({VIVS_DE_STRETCH_FACTOR_LOW, VIVS_DE_STRETCH_FACTOR_HIGH});
	if (!error.empty())
		return error;

	for (unsigned i = 0; i < count; i++) {
		uint32_t a = s_.words[at + 2 + i * 2], b = s_.words[at + 3 + i * 2];
		Rect r = {a & 0xffff, a >> 16, b & 0xffff, b >> 16};

		if (stretch) {
			if (reg(VIVS_DE_ROT_ANGLE) || reg(VIVS_DE_CONFIG))
				return "stretch blit cannot rotate or mirror";
			if (!reg(VIVS_DE_STRETCH_FACTOR_LOW) || !reg(VIVS_DE_STRETCH_FACTOR_HIGH))
				return "bad scale";
			uint32_t c0 = reg(VIVS_DE_CLIP_TOP_LEFT), c1 = reg(VIVS_DE_CLIP_BOTTOM_RIGHT);
			Rect clipped = {std::max(r.left, c0 & 0xffff), std::max(r.top, c0 >> 16),
					std::min(r.right, c1 & 0xffff), std::min(r.bottom, c1 >> 16)};
			error = target(clipped);
			if (error.empty()) {
				uint32_t sz = reg(VIVS_DE_SRC_SIZE);
				Rect sr = {0, 0, sz & 0xffff, sz >> 16};
				error = source(1, sr);
			}
			if (!error.empty())
				return error;
			drawn.push_back({(int)clipped.left, (int)clipped.top, (int)clipped.right,
					 (int)clipped.bottom});
		} else {
			error = target(r);
			if (error.empty() && blit)
				error = source(count, r);
			if (!error.empty())
				return error;
			drawn.push_back({(int)r.left, (int)r.top, (int)r.right, (int)r.bottom});
		}
	}
	dummies_ = 3;
	dirty_ = true;
	flushing_ = false;
	return "";
}

std::string Checker::run()
{
	const std::vector<uint32_t> &w = s_.words;

	if (w.empty() || w.size() % 2 || w.size() > kMaxWords)
		return "bad stream size";
	for (const Reloc &r : s_.relocs) {
		if (r.word >= w.size() || relocs_.count(r.word))
			return "bad relocation";
		relocs_[r.word] = r;
	}

	for (size_t at = 0; at < w.size();) {
		uint32_t op = w[at] & 0xf8000000;
		size_t length;
		std::string error;

		if (semaphore_ && op != VIV_FE_STALL_HEADER_OP_STALL)
			return "semaphore without a stall";
		if (dummies_ && op != VIV_FE_LOAD_STATE_HEADER_OP_LOAD_STATE)
			return "draw without three dummy writes after it";
		switch (op) {
		case VIV_FE_LOAD_STATE_HEADER_OP_LOAD_STATE:
			length = 1 + (w[at] >> 16 & 0x3ff);
			error = load_state(at);
			break;
		case VIV_FE_DRAW_2D_HEADER_OP_DRAW_2D:
			length = 2 + (w[at] >> 8 & 0xff) * 2;
			error = draw(at, w[at] >> 8 & 0xff);
			break;
		case VIV_FE_STALL_HEADER_OP_STALL:
			length = 2;
			if (!semaphore_ || *semaphore_ != w[at + 1])
				return "stall without its semaphore";	// waits forever
			semaphore_.reset();
			if (flushing_)
				dirty_ = flushing_ = chroma_ = false, unflushed_.clear();
			break;
		default:
			return text("unknown command %08x", w[at]);
		}
		if (!error.empty())
			return text("word %zu: ", at) + error;
		at += (length + 1) & ~(size_t)1;
	}
	if (dummies_)
		return "draw without three dummy writes after it";
	if (semaphore_)
		return "semaphore without a stall";
	if (dirty_)
		return "job ends without a flush";
	if (!relocs_.empty())
		return "relocation outside an address register";
	if (!state_.count(VIVS_GL_PIPE_SELECT) || reg(VIVS_GL_PIPE_SELECT) != 0)
		return "job leaves the 2D pipe selected";
	return "";
}

std::string check_stream(const Stream &s, const std::map<uint32_t, size_t> &sizes,
			 std::vector<etnablit_rect> *drawn)
{
	Checker c(s, sizes);
	std::string error = c.run();
	if (drawn)
		*drawn = c.drawn;
	return error;
}
