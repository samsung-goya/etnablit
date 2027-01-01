// SPDX-License-Identifier: GPL-2.0-or-later
#include "plan.h"

#include <algorithm>
#include <bit>
#include <cstdint>

#include "format.h"

namespace eb2d {

// Each filter pass handles up to 4x downscale; chaining two passes per axis reaches 16x.
static constexpr float kMaxDownscale = 16.0f;
static constexpr int32_t kMaxPosition = 32767;

static int32_t width(const etnablit_rect &r) { return r.right - r.left; }
static int32_t height(const etnablit_rect &r) { return r.bottom - r.top; }

bool is_unscaled(const etnablit_layer &l)
{
	if (!l.buffer)
		return true;

	int32_t w = width(l.dst), h = height(l.dst);
	if (l.transform & ETNABLIT_ROT_90)
		std::swap(w, h);
	// with a whole left and top, the matching size makes right and bottom whole too
	return l.crop.left == (int32_t)l.crop.left && l.crop.top == (int32_t)l.crop.top &&
	       l.crop.right - l.crop.left == w && l.crop.bottom - l.crop.top == h;
}

bool is_opaque(const etnablit_layer &l)
{
	if (l.alpha != 255)
		return false;
	if (l.blend == ETNABLIT_BLEND_NONE)
		return true;
	return l.buffer ? !find_format(l.buffer->format)->alpha : l.color >> 24 == 255;
}

bool is_invisible(const etnablit_layer &l)
{
	if (l.alpha == 0)
		return true;
	if (l.buffer)
		return false;
	return (l.blend == ETNABLIT_BLEND_PREMULTIPLIED && l.color == 0) ||
	       (l.blend == ETNABLIT_BLEND_COVERAGE && l.color >> 24 == 0);
}

etnablit_verdict check_layer(const etnablit_layer &l)
{
	const etnablit_rect &d = l.dst;

	if ((uint32_t)l.blend > ETNABLIT_BLEND_COVERAGE)
		return ETNABLIT_BAD_BLEND;
	if (l.transform > ETNABLIT_ROT_270)
		return ETNABLIT_BAD_TRANSFORM;
	for (int32_t v : {d.left, d.top, d.right, d.bottom})
		if (v < -kMaxPosition || v > kMaxPosition)
			return ETNABLIT_BAD_BOUNDS;
	if (width(d) <= 0 || height(d) <= 0)
		return ETNABLIT_BAD_BOUNDS;
	if (!l.buffer)
		return ETNABLIT_OK;

	if (width(d) > (int32_t)kMaxSize || height(d) > (int32_t)kMaxSize)
		return ETNABLIT_BAD_BOUNDS;
	etnablit_verdict v = check_buffer(*l.buffer);
	if (v != ETNABLIT_OK)
		return v;
	if (find_format(l.buffer->format)->yuv && l.yuv != ETNABLIT_BT601_LIMITED &&
	    l.yuv != ETNABLIT_BT709_LIMITED)
		return ETNABLIT_BAD_COLOR;

	// written so that a NaN fails
	const auto &c = l.crop;
	if (!(c.left >= 0 && c.top >= 0 && c.left < c.right && c.top < c.bottom &&
	      c.right <= l.buffer->width && c.bottom <= l.buffer->height))
		return ETNABLIT_BAD_BOUNDS;

	int32_t w = width(d), h = height(d);
	if (l.transform & ETNABLIT_ROT_90)
		std::swap(w, h);
	if (c.right - c.left > w * kMaxDownscale || c.bottom - c.top > h * kMaxDownscale)
		return ETNABLIT_BAD_SCALE;
	return ETNABLIT_OK;
}

// The edges of all rectangles cut the target into a grid. Within one cell, the
// same layers are visible everywhere.
class Grid {
public:
	Grid(const etnablit_frame &frame);
	// Bit 0 is the background, bit i + 1 is layer i
	enum Below { NOTHING, SOMETHING };
	std::vector<etnablit_rect> visible(int bit, Below below) const;
	std::vector<etnablit_rect> translucent(const etnablit_frame &frame) const;

private:
	// All cells for which wanted(cell) is true, merged into few rectangles
	template <typename F> std::vector<etnablit_rect> select(F wanted) const;

	std::vector<int32_t> x_, y_;
	std::vector<uint64_t> cells_;
};

static void sort_unique(std::vector<int32_t> &v)
{
	std::sort(v.begin(), v.end());
	v.erase(std::unique(v.begin(), v.end()), v.end());
}

Grid::Grid(const etnablit_frame &frame)
{
	const int32_t w = frame.target->width, h = frame.target->height;
	etnablit_rect clipped[ETNABLIT_MAX_LAYERS];
	uint64_t shown = 0, opaque = 1;

	x_ = {0, w};
	y_ = {0, h};
	std::vector<etnablit_rect> dmg;
	if (frame.damage && frame.num_damage) {
		dmg.reserve(frame.num_damage);
		for (uint32_t i = 0; i < frame.num_damage; i++) {
			const etnablit_rect &d = frame.damage[i];
			etnablit_rect c = {std::max(d.left, 0), std::max(d.top, 0),
					   std::min(d.right, w), std::min(d.bottom, h)};
			if (width(c) > 0 && height(c) > 0) {
				dmg.push_back(c);
				x_.insert(x_.end(), {c.left, c.right});
				y_.insert(y_.end(), {c.top, c.bottom});
			}
		}
	}
	for (uint32_t i = 0; i < frame.num_layers; i++) {
		const etnablit_layer &l = frame.layers[i];
		etnablit_rect &c = clipped[i];

		c = {std::max(l.dst.left, 0), std::max(l.dst.top, 0),
		     std::min(l.dst.right, w), std::min(l.dst.bottom, h)};
		if (is_invisible(l) || width(c) <= 0 || height(c) <= 0)
			continue;
		shown |= 2ull << i;
		if (is_opaque(l))
			opaque |= 2ull << i;
		x_.insert(x_.end(), {c.left, c.right});
		y_.insert(y_.end(), {c.top, c.bottom});
	}
	sort_unique(x_);
	sort_unique(y_);

	const size_t columns = x_.size() - 1;
	cells_.assign(columns * (y_.size() - 1), 1);
	for (uint32_t i = 0; i < frame.num_layers; i++) {
		if (!(shown & 2ull << i))
			continue;
		for (size_t y = 0; y + 1 < y_.size(); y++)
			for (size_t x = 0; x < columns; x++)
				if (x_[x] >= clipped[i].left && x_[x] < clipped[i].right &&
				    y_[y] >= clipped[i].top && y_[y] < clipped[i].bottom)
					cells_[y * columns + x] |= 2ull << i;
	}
	// The background is opaque, so there always is a topmost opaque bit
	for (uint64_t &cell : cells_)
		cell &= ~0ull << (63 - std::countl_zero(cell & opaque));

	// Blending over transparent black changes nothing, so it need not be drawn first.
	// Without alpha in the target, any black will do.
	const uint32_t seen = find_format(frame.target->format)->alpha ? ~0u : 0xffffff;
	if (!(frame.background & seen))
		for (uint64_t &cell : cells_)
			if (cell != 1)
				cell &= ~1ull;

	if (frame.damage && frame.num_damage) {
		for (size_t y = 0; y + 1 < y_.size(); y++)
			for (size_t x = 0; x < columns; x++) {
				bool hit = false;
				for (const etnablit_rect &d : dmg) {
					if (x_[x] >= d.left && x_[x] < d.right &&
					    y_[y] >= d.top && y_[y] < d.bottom) {
						hit = true;
						break;
					}
				}
				if (!hit)
					cells_[y * columns + x] = 0;
			}
	}
}

std::vector<etnablit_rect> Grid::visible(int bit, Below below) const
{
	return select([=](uint64_t cell) {
		bool lowest = !(cell & ((1ull << bit) - 1));
		return (cell >> bit & 1) && lowest == (below == NOTHING);
	});
}

std::vector<etnablit_rect> Grid::translucent(const etnablit_frame &frame) const
{
	return select([&](uint64_t cell) {
		// outside the damage, where the last frame was already corrected
		if (!cell)
			return false;
		// The result is as opaque as the lowest layer in the cell
		const int lowest = std::countr_zero(cell);
		const etnablit_layer *l = lowest ? &frame.layers[lowest - 1] : nullptr;
		if (l && l->buffer)
			return !is_opaque(*l) || find_format(l->buffer->format)->alpha;
		if (l && !is_opaque(*l))
			return true;
		const uint32_t color = l ? l->color : frame.background;
		// a hole with nothing in it has no colour to correct
		return color >> 24 != 255 && !(color == 0 && std::has_single_bit(cell));
	});
}

template <typename F> std::vector<etnablit_rect> Grid::select(F pick) const
{
	const size_t columns = x_.size() - 1;
	auto wanted = [&](size_t x, size_t y) { return pick(cells_[y * columns + x]); };
	std::vector<etnablit_rect> out;

	for (size_t y = 0; y + 1 < y_.size(); y++) {
		for (size_t x = 0; x < columns; x++) {
			if (!wanted(x, y))
				continue;
			size_t start = x;
			while (x < columns && wanted(x, y))
				x++;
			etnablit_rect r = {x_[start], y_[y], x_[x], y_[y + 1]};

			// extend a rectangle that ends right above this one
			auto above = std::find_if(out.begin(), out.end(), [&](auto &a) {
				return a.bottom == r.top && a.left == r.left &&
				       a.right == r.right;
			});
			if (above != out.end())
				above->bottom = r.bottom;
			else
				out.push_back(r);
		}
	}
	return out;
}

static std::vector<Step> build_steps(const Grid &grid, const etnablit_frame &frame)
{
	std::vector<Step> steps;

	for (int i = -1; i < (int)frame.num_layers; i++) {
		Step s = {i, grid.visible(i + 1, Grid::NOTHING)};
		s.bare = s.rects.size();
		std::vector<etnablit_rect> rest = grid.visible(i + 1, Grid::SOMETHING);
		s.rects.insert(s.rects.end(), rest.begin(), rest.end());
		if (!s.rects.empty())
			steps.push_back(std::move(s));
	}
	return steps;
}

std::vector<Step> make_plan(const etnablit_frame &frame)
{
	return build_steps(Grid(frame), frame);
}

std::vector<etnablit_rect> translucent_parts(const etnablit_frame &frame)
{
	return Grid(frame).translucent(frame);
}

FramePlan plan_frame(const etnablit_frame &frame)
{
	Grid grid(frame);
	FramePlan p;
	p.steps = build_steps(grid, frame);
	if (frame.straight_alpha)
		p.translucent = grid.translucent(frame);
	return p;
}

} // namespace eb2d
