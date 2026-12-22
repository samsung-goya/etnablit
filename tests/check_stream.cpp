// SPDX-License-Identifier: GPL-2.0-or-later
#include "check_stream.h"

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
	VIVS_DE_CLEAR_PIXEL_VALUE32,
};
static const std::set<uint32_t> addresses = {VIVS_DE_DEST_ADDRESS};

// Registers keep their value between jobs, even those of other programs, so a job
// has to set everything its commands depend on.
static const std::set<uint32_t> needed_by_clear = {
	VIVS_DE_DEST_ADDRESS, VIVS_DE_DEST_STRIDE, VIVS_DE_DEST_ROTATION_CONFIG,
	VIVS_DE_DEST_CONFIG, VIVS_DE_ROP, VIVS_DE_CLIP_TOP_LEFT, VIVS_DE_CLIP_BOTTOM_RIGHT,
	VIVS_DE_ALPHA_CONTROL, VIVS_DE_PE_DITHER_LOW, VIVS_DE_PE_DITHER_HIGH,
	VIVS_DE_CLEAR_PIXEL_VALUE32,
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

class Checker {
public:
	Checker(const Stream &s, const std::map<uint32_t, size_t> &sizes) : s_(s), sizes_(sizes) {}
	std::string run();
	std::vector<etnablit_rect> drawn;

private:
	std::string load_state(size_t at);
	std::string draw(size_t at, unsigned count);
	uint32_t reg(uint32_t r) const { return state_.at(r); }

	const Stream &s_;
	const std::map<uint32_t, size_t> &sizes_;
	std::map<uint32_t, uint32_t> state_;
	std::map<uint32_t, Reloc> bound_;	// address register to buffer
	std::map<uint32_t, Reloc> relocs_;	// by word
	std::optional<uint32_t> semaphore_;	// armed, waiting for a stall
	int dummies_ = 0;			// still expected after a draw
	bool dirty_ = false;			// drawn since the last flush
	bool flushing_ = false;			// flushed, but not waited for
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

		if (!known.count(r))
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
	}
	return "";
}

std::string Checker::draw(size_t at, unsigned count)
{
	if (!state_.count(VIVS_GL_PIPE_SELECT) || reg(VIVS_GL_PIPE_SELECT) != 1)
		return "draw without selecting the 2D pipe";
	if (!count || at + 2 + count * 2 > s_.words.size())
		return "bad rectangle count";
	if (!state_.count(VIVS_DE_DEST_CONFIG))
		return "draw without a target";
	if ((reg(VIVS_DE_DEST_CONFIG) & VIVS_DE_DEST_CONFIG_COMMAND__MASK) !=
	    VIVS_DE_DEST_CONFIG_COMMAND_CLEAR)
		return "command not supported by this checker yet";
	for (uint32_t r : needed_by_clear)
		if (!state_.count(r))
			return text("register %05x was not set", r);

	const Reloc &target = bound_[VIVS_DE_DEST_ADDRESS];
	uint32_t bytes = format_bytes(reg(VIVS_DE_DEST_CONFIG) & 0x1f);
	uint32_t stride = reg(VIVS_DE_DEST_STRIDE);
	uint32_t clip0 = reg(VIVS_DE_CLIP_TOP_LEFT), clip1 = reg(VIVS_DE_CLIP_BOTTOM_RIGHT);
	if (!target.write)
		return "target buffer not marked as written";
	if (!bytes)
		return "unknown target format";
	if (reg(VIVS_DE_DEST_ROTATION_CONFIG))
		return "rotated target";
	if (!stride || stride % 16 || stride > 0x3ffff)
		return "bad target pitch";

	for (unsigned i = 0; i < count; i++) {
		uint32_t a = s_.words[at + 2 + i * 2], b = s_.words[at + 3 + i * 2];
		uint32_t left = a & 0xffff, top = a >> 16, right = b & 0xffff, bottom = b >> 16;

		if (left >= right || top >= bottom)
			return "empty rectangle";
		if (left < (clip0 & 0xffff) || top < clip0 >> 16 || right > (clip1 & 0xffff) ||
		    bottom > clip1 >> 16)
			return "rectangle outside the clip";
		if ((uint64_t)right * bytes > stride)
			return "rectangle wider than the pitch";
		uint64_t end = target.offset + (uint64_t)(bottom - 1) * stride + right * bytes;
		if (end > sizes_.at(target.handle))
			return "rectangle outside the buffer";
		drawn.push_back({(int)left, (int)top, (int)right, (int)bottom});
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
				dirty_ = flushing_ = false;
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
