// SPDX-License-Identifier: GPL-2.0-or-later
#include "scene.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>

#include <drm/drm_fourcc.h>
#include <sys/mman.h>

using namespace eb2d;

// Draws premultiplied ARGB with the CPU
struct Painter {
	uint32_t *pixels;
	int w, h;

	// argb: not premultiplied. Corners are rounded and smooth.
	void rect(int x, int y, int rw, int rh, float radius, uint32_t argb)
	{
		for (int py = std::max(y, 0); py < std::min(y + rh, h); py++)
			for (int px = std::max(x, 0); px < std::min(x + rw, w); px++) {
				float dx = std::max({x + radius - px - 0.5f,
						     px + 0.5f - (x + rw - radius), 0.f});
				float dy = std::max({y + radius - py - 0.5f,
						     py + 0.5f - (y + rh - radius), 0.f});
				float cover = radius ? std::clamp(radius + 0.5f - hypotf(dx, dy),
								  0.f, 1.f) : 1;
				blend(pixels[py * w + px], argb, cover);
			}
	}
	// grey bars in place of a line of text
	void text(int x, int y, int size, int length, uint32_t argb)
	{
		for (int end = x + length; x < end;) {
			int word = size + rand() % (size * 4);
			rect(x, y, std::min(word, end - x), size * 2 / 3, size / 4.f, argb);
			x += word + size / 2;
		}
	}

private:
	static void blend(uint32_t &dst, uint32_t argb, float cover)
	{
		float a = (argb >> 24) / 255.f * cover;
		uint32_t out = 0;
		for (int shift = 0; shift < 32; shift += 8) {
			float s = shift == 24 ? 255 : (argb >> shift & 255);
			out |= (uint32_t)lrintf(s * a + (dst >> shift & 255) * (1 - a)) << shift;
		}
		dst = out;
	}
};

template <typename F>
static int draw(Device &dev, etnablit_buffer *b, int w, int h, uint32_t format, F paint)
{
	uint32_t handle;
	void *map;
	const size_t size = (size_t)w * h * 4;

	*b = {};
	b->width = w;
	b->height = h;
	b->format = format;
	b->pitch[0] = w * 4;
	int ret = dev.alloc(size, &handle);
	if (!ret)
		ret = dev.export_fd(handle, &b->fd[0]);
	if (!ret)
		ret = dev.map(handle, size, &map);
	if (!ret)
		ret = dev.cpu_begin(handle, true);
	if (ret)
		return ret;
	Painter p = {(uint32_t *)map, w, h};
	std::fill(p.pixels, p.pixels + w * h, 0);
	paint(p);
	ret = dev.cpu_end(handle);
	munmap(map, size);
	return ret;
}

static int draw_dialog(Device &dev, etnablit_buffer *b)
{
	return draw(dev, b, 512, 280, DRM_FORMAT_ARGB8888, [](Painter &p) {
		for (int i = 0; i < 12; i++)	// shadow
			p.rect(i, i, p.w - 2 * i, p.h - 2 * i, 20, 0x0c000000);
		p.rect(12, 12, p.w - 24, p.h - 24, 12, 0xffffffff);
		p.text(40, 44, 26, 300, 0xff202020);
		for (int i = 0; i < 3; i++)
			p.text(40, 100 + i * 28, 16, 420, 0xff606060);
		p.rect(p.w - 160, p.h - 76, 120, 40, 6, 0xff2070d0);
	});
}

int Scene::create(Device &dev, int width, int height)
{
	width_ = width;
	height_ = height;
	srand(1);	// the same picture every time

	int ret = draw(dev, &wallpaper_, width * 5 / 4, height, DRM_FORMAT_XRGB8888,
		       [](Painter &p) {
		for (int y = 0; y < p.h; y++)
			for (int x = 0; x < p.w; x++)
				p.pixels[y * p.w + x] = 0xff000000 |
					(40 + 60 * x / p.w) << 16 | (60 + 80 * y / p.h) << 8 | 130;
		// upright stripes show tearing well
		for (int x = 0; x < p.w; x += 160)
			p.rect(x, 0, 24, p.h, 0, 0x30ffffff);
	});
	if (!ret)
		ret = draw(dev, &list_, width, height * 2, DRM_FORMAT_ARGB8888, [](Painter &p) {
			for (int y = 0; y < p.h; y += 100) {
				p.rect(24, y + 6, p.w - 48, 88, 10, 0xfffafafa);
				p.rect(40, y + 18, 64, 64, 32,
				       0xff404040 + ((uint32_t)rand() & 0x7f7f7f));
				p.text(124, y + 26, 20, 400, 0xff202020);
				p.text(124, y + 56, 15, 700, 0xff808080);
			}
		});
	if (!ret)
		ret = draw(dev, &status_, width, 24, DRM_FORMAT_ARGB8888, [](Painter &p) {
			p.rect(0, 0, p.w, p.h, 0, 0x90000000);
			p.text(12, 7, 14, 160, 0xffffffff);
			p.text(p.w - 120, 7, 14, 108, 0xffffffff);
		});
	if (!ret)
		ret = draw(dev, &nav_, width, 48, DRM_FORMAT_ARGB8888, [](Painter &p) {
			p.rect(0, 0, p.w, p.h, 0, 0x90000000);
			for (int i = -1; i < 2; i++)
				p.rect(p.w / 2 + i * 160 - 12, 12, 24, 24, i ? 4 : 12, 0xffffffff);
		});
	if (!ret)
		ret = draw_dialog(dev, &dialog_);
	return ret;
}

// Part of a buffer, or a solid colour, at x, y
static etnablit_layer layer(const etnablit_buffer *b, int left, int top, int x, int y, int w,
			    int h)
{
	etnablit_layer l = {};
	l.buffer = b;
	l.crop = {(float)left, (float)top, (float)left + w, (float)top + h};
	l.dst = {x, y, x + w, y + h};
	l.blend = ETNABLIT_BLEND_PREMULTIPLIED;
	l.alpha = 255;
	l.acquire_fence = -1;
	return l;
}

int Scene::layers(unsigned frame, etnablit_layer *out) const
{
	int n = 0;
	auto add = [&](auto... args) {
		out[n] = layer(args...);
		return &out[n++];
	};
	// goes from 0 to range and back
	auto swing = [&](int range, int step) {
		int at = frame * step % (2 * range);
		return at < range ? at : 2 * range - at;
	};

	add(&wallpaper_, swing(width_ / 4 - 1, 2), 0, 0, 0, width_, height_)->blend =
		ETNABLIT_BLEND_NONE;
	add(&list_, 0, swing(height_, 5), 0, 0, width_, height_);
	add(&status_, 0, 0, 0, 0, width_, 24);
	add(&nav_, 0, 0, 0, height_ - 48, width_, 48);

	// the dialog fades in, stays, fades out and stays away: 4 seconds in all
	const int phase = frame % 240;
	const int alpha = std::clamp(std::min(phase - 60, 240 - phase) * 255 / 20, 0, 255);
	if (alpha) {
		etnablit_layer *dim = add(nullptr, 0, 0, 0, 0, width_, height_);
		dim->color = (uint32_t)(alpha * 100 / 255) << 24;
		add(&dialog_, 0, 0, (width_ - 512) / 2, (height_ - 280) / 2, 512, 280)->alpha =
			alpha;
	}
	return n;
}

Controls::State Controls::at(double seconds)
{
	const double t = fmod(seconds, 20);
	// fades in at start and is gone at end
	auto fade = [t](double start, double end) {
		return (uint8_t)lrint(std::clamp(std::min(t - start, end - t) / 0.3, 0., 1.) * 255);
	};
	return {fade(4, 16), fade(6, 18), fade(9, 13)};
}

int Controls::create(Device &dev, int width, int height)
{
	width_ = width;
	height_ = height;
	srand(2);

	int ret = draw(dev, &bar_, width - 64, 88, DRM_FORMAT_ARGB8888, [](Painter &p) {
		p.rect(0, 0, p.w, p.h, 20, 0xa0101418);
		p.rect(32, 24, p.w - 64, 6, 3, 0x60ffffff);
		p.rect(32, 24, (p.w - 64) / 3, 6, 3, 0xff40a0ff);
		p.rect(32 + (p.w - 64) / 3 - 9, 18, 18, 18, 9, 0xffffffff);
		p.rect(p.w / 2 - 12, 46, 8, 28, 2, 0xffffffff);
		p.rect(p.w / 2 + 4, 46, 8, 28, 2, 0xffffffff);
		p.text(32, 54, 16, 90, 0xffffffff);
		p.text(p.w - 122, 54, 16, 90, 0xffffffff);
	});
	if (!ret)
		ret = draw(dev, &subtitle_, 520, 44, DRM_FORMAT_ARGB8888, [](Painter &p) {
			p.rect(0, 0, p.w, p.h, 6, 0x80000000);
			p.text(20, 13, 26, p.w - 40, 0xffffffff);
		});
	return ret ? ret : draw_dialog(dev, &dialog_);
}

int Controls::layers(const State &state, etnablit_layer *out) const
{
	int n = 0;
	auto add = [&](const etnablit_buffer &b, int y, uint8_t alpha) {
		if (!alpha)
			return;
		out[n] = layer(&b, 0, 0, (width_ - (int)b.width) / 2, y, b.width, b.height);
		out[n++].alpha = alpha;
	};
	add(subtitle_, height_ - 176, state.subtitle);
	add(bar_, height_ - 112, state.bar);
	if (state.dialog) {
		out[n] = layer(nullptr, 0, 0, 0, 0, width_, height_);
		out[n++].color = (uint32_t)(state.dialog * 100 / 255) << 24;
	}
	add(dialog_, (height_ - 280) / 2, state.dialog);
	return n;
}
