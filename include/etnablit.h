/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * etnablit: 2D composition on Vivante GPUs through the etnaviv kernel driver.
 *
 * Functions return 0 or a negative errno value. File descriptors stay owned by
 * the caller. Use one context from one thread at a time.
 */
#ifndef ETNABLIT_H
#define ETNABLIT_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

struct etnablit;

struct etnablit_caps {
	uint32_t model, revision;	/* e.g. 0x1000, 0x5037 */
	uint32_t features[6];		/* chipFeatures, then chipMinorFeatures0 to 4 */
	uint32_t max_size;		/* largest buffer width and height, in pixels */
	uint32_t pitch_align;		/* bytes */
};

/*
 * A dma-buf image. Planar YUV planes may share fd[0] (leave fd[1]/fd[2] as 0, -1, or
 * fd[0]) or reside in separate dma-bufs. Unused planes are ignored. The chroma pitch must
 * be the same as the luma pitch for NV12 and NV21, and half of it for YUV420 and YVU420.
 * The luma pitch of these must be at least 32.
 */
struct etnablit_buffer {
	uint32_t width, height;
	uint32_t format;		/* DRM_FORMAT_* */
	uint64_t modifier;		/* DRM_FORMAT_MOD_* */
	int fd[3];
	uint32_t offset[3];
	uint32_t pitch[3];
};

/* The right and bottom edges are not included. */
struct etnablit_rect {
	int32_t left, top, right, bottom;
};

enum etnablit_blend {
	ETNABLIT_BLEND_NONE,		/* replace; the pixels' own alpha is ignored
					 * when the layer's alpha is below 255 */
	ETNABLIT_BLEND_PREMULTIPLIED,
	ETNABLIT_BLEND_COVERAGE,	/* colour not yet multiplied by alpha */
};

/* Flips are applied before the clockwise rotation, as on Android. */
enum etnablit_transform {
	ETNABLIT_FLIP_X = 1,
	ETNABLIT_FLIP_Y = 2,
	ETNABLIT_ROT_90 = 4,
	ETNABLIT_ROT_180 = 3,
	ETNABLIT_ROT_270 = 7,
};

/* Ignored for RGB buffers. */
enum etnablit_yuv {
	ETNABLIT_BT601_LIMITED,
	ETNABLIT_BT709_LIMITED,
	ETNABLIT_YUV_OTHER,		/* anything else, e.g. full range */
};

struct etnablit_layer {
	const struct etnablit_buffer *buffer;	/* NULL for a solid colour */
	uint32_t color;			/* 0xAARRGGBB, blended like a pixel */
	struct {
		float left, top, right, bottom;
	} crop;				/* part of the buffer to show, in pixels */
	struct etnablit_rect dst;	/* may reach outside the target */
	uint32_t transform;		/* ETNABLIT_FLIP_X etc. */
	enum etnablit_blend blend;
	enum etnablit_yuv yuv;
	uint8_t alpha;			/* for the whole layer; 255 is opaque */
	int acquire_fence;		/* sync file, or -1 */
	bool fast_scale;		/* like etnablit_frame.fast_scale, for this layer */
};

#define ETNABLIT_MAX_LAYERS 32

struct etnablit_frame {
	const struct etnablit_buffer *target;
	uint32_t background;		/* 0xAARRGGBB, shown where no layer is. Behind
					 * layers, 0 costs nothing. So does any black
					 * if the target has no alpha. */
	const struct etnablit_layer *layers;	/* bottom to top */
	uint32_t num_layers;
	/*
	 * Normally the target's colours end up multiplied by its alpha. Set this for a
	 * display that multiplies them itself (KMS blend mode "Coverage"). The target
	 * must then have 8 bits of alpha. Costs one more pass over translucent areas.
	 */
	bool straight_alpha;
	/*
	 * Enable 4x4 hardware ordered dithering when writing to the target (reduces
	 * banding on RGB565 and 4444 targets at no extra GPU cost).
	 */
	bool dither;
	/*
	 * Optional dirty regions to redraw, in target pixels. When damage is NULL or
	 * num_damage is 0, the whole target is redrawn.
	 */
	const struct etnablit_rect *damage;
	uint32_t num_damage;
	/*
	 * Opt-in single-pass hardware stretch blit (STRETCH_BLT / FAST_SCALER) for scaled
	 * non-rotated RGB layers. Uses nearest-neighbor sampling with no scratch buffer
	 * (~2-4x faster than the separable filter). YUV and rotated layers automatically
	 * use the filter engine. Set it for a single layer instead to keep the others smooth,
	 * for example while a window is being resized.
	 */
	bool fast_scale;
};

/* Why a layer cannot be composed. */
enum etnablit_verdict {
	ETNABLIT_OK,
	ETNABLIT_BAD_FORMAT,
	ETNABLIT_BAD_MODIFIER,
	ETNABLIT_BAD_PITCH,		/* pitch or offset */
	ETNABLIT_BAD_SCALE,
	ETNABLIT_BAD_BLEND,
	ETNABLIT_BAD_TRANSFORM,
	ETNABLIT_BAD_COLOR,		/* YUV matrix or range */
	ETNABLIT_BAD_BOUNDS,		/* size, crop or destination */
};

/* render_node: e.g. "/dev/dri/renderD128", or NULL to find the GPU. */
int etnablit_open(const char *render_node, struct etnablit **out);
void etnablit_close(struct etnablit *eb);
const struct etnablit_caps *etnablit_get_caps(const struct etnablit *eb);

/*
 * Can this frame be composed? No file descriptors are needed yet, so they may be
 * -1. verdicts: receives one entry per layer, or NULL. If only some layers fail,
 * draw those some other way and pass the result back in as one more layer.
 *
 * Layers can be enlarged by any factor and shrunk up to 16x in each direction.
 */
bool etnablit_can_compose(struct etnablit *eb, const struct etnablit_frame *frame,
			  enum etnablit_verdict *verdicts);

/*
 * Draw a frame. Fails with -EINVAL if etnablit_can_compose() would say no.
 * out_fence_fd: receives a sync file that signals when the target is ready and the
 * layers are no longer read, or NULL to wait here.
 */
int etnablit_compose(struct etnablit *eb, const struct etnablit_frame *frame,
		     int *out_fence_fd);

/*
 * Helpers for single operations. They do not wait for fences first.
 *
 * Fill a rectangle with a colour given as 0xAARRGGBB, replacing what is there.
 * rect: NULL for the whole buffer.
 * out_fence_fd: receives a sync file to wait on, or NULL to wait here.
 */
int etnablit_fill(struct etnablit *eb, const struct etnablit_buffer *target,
		  const struct etnablit_rect *rect, uint32_t argb, int *out_fence_fd);

/*
 * Copy a rectangle to x, y in the target. rect: NULL for the whole source.
 * YUV sources are read as BT.601 limited range.
 */
int etnablit_copy(struct etnablit *eb, const struct etnablit_buffer *target, int32_t x,
		  int32_t y, const struct etnablit_buffer *source,
		  const struct etnablit_rect *rect, int *out_fence_fd);

/*
 * Scale, rotate, flip and/or colour-convert a single source rectangle into dst_rect.
 * src_rect: NULL for the whole source. dst_rect: NULL for the whole target.
 */
int etnablit_blit(struct etnablit *eb, const struct etnablit_buffer *target,
		  const struct etnablit_rect *dst_rect,
		  const struct etnablit_buffer *source,
		  const struct etnablit_rect *src_rect, uint32_t transform,
		  enum etnablit_yuv yuv, bool dither, int *out_fence_fd);

#ifdef __cplusplus
}
#endif

#endif
