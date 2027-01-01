# etnablit

etnablit merges the layers of a screen into one buffer with the 2D engine of a Vivante GPU. It works through the mainline `etnaviv` kernel driver and needs only a C++ runtime. It is meant for compositors, such as Android's drm_hwcomposer, and takes the place of vendor libraries like `libHWComposerGC.so`.

It was written for the Samsung Galaxy Tab 3 Lite (SM-T110, Marvell PXA986, GC1000 rev 5037), the only device it has been tested on. Other GPUs are accepted if they have a 2D engine with the PE20 feature. `etnablit-info` shows what yours has.

## Use

Describe a frame, ask if it can be drawn, and draw it. The whole API is in [etnablit.h](include/etnablit.h).

```c
#include <etnablit.h>

/* Draws a dialog at half opacity over an app. Returns a fence, or a negative errno. */
int draw(struct etnablit *eb, const struct etnablit_buffer *screen,
         const struct etnablit_buffer *app, int app_fence,
         const struct etnablit_buffer *dialog, int dialog_fence)
{
	struct etnablit_layer layers[2] = {
		{
			.buffer = app,
			.crop = {0, 0, app->width, app->height},
			.dst = {0, 0, screen->width, screen->height},	/* scaled to fit */
			.blend = ETNABLIT_BLEND_NONE,
			.alpha = 255,
			.acquire_fence = app_fence,
		}, {
			.buffer = dialog,
			.crop = {0, 0, dialog->width, dialog->height},
			.dst = {100, 100, 100 + dialog->width, 100 + dialog->height},
			.blend = ETNABLIT_BLEND_PREMULTIPLIED,
			.alpha = 128,
			.acquire_fence = dialog_fence,
		},
	};
	struct etnablit_frame frame = {.target = screen, .layers = layers, .num_layers = 2};
	enum etnablit_verdict why[2];
	int done;

	if (!etnablit_can_compose(eb, &frame, why))
		return -1;	/* why[] says which layer is the problem */
	int ret = etnablit_compose(eb, &frame, &done);
	return ret ? ret : done;
}
```

- **Buffers** are dma-bufs. etnablit keeps recently used ones mapped, so reuse the same few.
- **Fences** are sync files. The GPU waits for the acquire fences, so `etnablit_compose()` returns at once. The fence it gives back can go straight to KMS as `IN_FENCE_FD`, and it also says when the layers are no longer read.
- **File descriptors** always stay yours to close.
- **Threads:** use a context from one thread at a time.
- **If a layer cannot be drawn,** draw that layer some other way, for example with OpenGL ES, and pass the result in as one more layer.

### UI above a video plane

If the display can show the video itself, etnablit only has to draw the UI above it, and only when the UI changes:

1. Use a target with 8 bits of alpha, such as `ARGB8888`, and an opaque background.
2. Where the video is, add a solid layer with colour 0 and `ETNABLIT_BLEND_NONE`. It cuts a hole in the layers below it.
3. Add the layers above the video, such as controls and subtitles.
4. Set `straight_alpha` in the frame if the display multiplies by alpha itself (KMS blend mode "Coverage"), as the PXA986 does.

## What it can draw

| | |
|---|---|
| RGB | ARGB/XRGB/ABGR/XBGR/RGBA/BGRA8888, RGB565, BGR565, and most 4444 and 1555 formats |
| YUV (layers only) | NV12, NV21, YUV420, YVU420, YUYV, UYVY; BT.601 or BT.709, limited range; single or per-plane dma-bufs |
| Solid colours | yes, also transparent, for example to show a video plane below |
| Blending | none, premultiplied or coverage, plus an alpha value for the layer |
| Flips and rotation | all eight combinations |
| Scaling | enlarge by any factor, shrink up to 16× in each direction (chaining passes beyond 4×); optional single-pass `STRETCH_BLT` (`fast_scale` in the frame or a layer) for non-rotated RGB layers (~4× faster, nearest-neighbor, 0 scratch) |
| Dithering | optional 4×4 hardware ordered dithering (`frame.dither`) for RGB565/4444 targets |
| Damage | optional dirty rectangles (`frame.damage`, `num_damage`) to redraw only changed areas |
| Helpers | `etnablit_fill()`, `etnablit_copy()`, and `etnablit_blit()` (scale, rotate, YUV, dither) |
| Layers | up to 32 in a frame |

Limits to plan for:

- **Linear buffers only.** Allocate layers as linear. Tiled ones get `ETNABLIT_BAD_MODIFIER`.
- **Pitches** must be a multiple of 16 bytes, and buffers at most 8192×8192.
- **RGBX8888 and BGRX8888** are missing because the engine damages a colour channel. Use the versions with alpha and `ETNABLIT_BLEND_NONE`.
- **No colour management:** no colour matrix, HDR or full-range YUV.

## Speed

Measured on the SM-T110 with `etnablit-demo` and `etnablit-bench`: 4 to 6 layers at 1024×600, 60 frames per second, GPU at 624 MHz, December 2026.

| | GPU time per frame | CPU time per frame | On the screen |
|---|---|---|---|
| etnablit | 9.7 to 11.0 ms | 0.3 to 0.6 ms | 60 fps |
| OpenGL ES, layers in the GPU's own layout | 15 ms | 0.8 ms | 60 fps |
| OpenGL ES, linear layers | 20 to 26 ms | 0.6 to 0.9 ms | 37 to 50 fps |

For video, the display plane saves the most. Playing a 1572×1080 H.264 film at 24 fps with `etnablit-demo --video`:

| | GPU switched on |
|---|---|
| Video on the overlay plane, nothing above it | never |
| Video on the overlay plane, controls fading in and out | 14 % of the time |
| Video drawn by the GPU, same controls | all the time |

On battery, OpenGL ES in its best case (the second row) pulled the battery voltage down 2.1 to 2.5 times as far below a still screen as etnablit did. That compares only the power for drawing, not for the whole tablet, and comes from one 7-minute run.

What matters most is the number of pixels drawn. Parts of a layer hidden behind an opaque one cost nothing, so use `ETNABLIT_BLEND_NONE` or a format without alpha wherever a layer is opaque, and pass `frame.damage` when only part of the screen changed (e.g., redrawing a `1024×48` bar takes `0.9 ms` instead of `6.8 ms`). A layer scaled in one direction usually needs one pass, and in both directions two; on GPUs with `ENHANCE_VR` (such as GC1000 rev 5037), etnablit selects 3/5/7/9-tap filtering automatically and uses a 16-bit `RGB565` intermediate scratch buffer for opaque 16-bit targets.

## Kernel

Linux with `etnaviv`. The GC1000 rev 5037 needs a fix that is not upstream: "drm/etnaviv: select the 3D pipe before switching MMUv2 page tables". **Do not use etnablit on this GPU without it:** when several programs use the GPU, a job can draw into another program's memory, or over kernel data. "drm/etnaviv: fix the FE idle wait length" is worth having as well: without it, an idle GPU can take 1 to 2 ms to notice a new job.

To show UI above the PXA986's video plane, the display driver needs "drm/mmp: support a blended primary plane above the overlay", also not upstream.

The kernel does not check 2D commands on GPUs with an MMUv2. etnablit's tests do it instead.

## Build and test

```sh
meson setup build && meson compile -C build
meson test -C build          # needs no GPU
```

To build for the tablet and run there over SSH (`TABLET=user@host` picks another address):

```sh
podman build --platform linux/arm/v7 -t etnablit-armv7 -f tools/Containerfile.armv7 tools
tools/tablet.sh build
tools/tablet.sh run test_gpu 5         # seconds per random test
```

| Program | What it does |
|---|---|
| `test_reference`, `test_plan`, `test_stream` | check the planner and every command sent to the GPU, on any computer |
| `tools/check-pc.sh` | the same with memory checks, in a container |
| `test_gpu` | compares what the GPU draws with a simple CPU renderer |
| `test_fence` | composes behind a fence that is still pending; needs the screen |
| `etnablit-info` | shows the GPU's features |
| `etnablit-demo [--gles \| --gles-native] [seconds]` | shows an animated screen |
| `etnablit-demo --video FILE [--video-gpu] [--ui none\|still\|fade] [seconds]` | plays an H.264 file on the overlay plane with controls above it, or with the GPU to compare; needs `ffmpeg` and a V4L2 decoder |
| `etnablit-bench [--native] [seconds]` | compares with OpenGL ES |

The random tests print a seed. Pass it as the second argument to repeat a run.

## How it works

1. `plan.cpp` cuts the screen into rectangles and drops everything hidden.
2. `scale.cpp` works out the filter passes for scaled and YUV layers.
3. `emit.cpp` writes the GPU commands.
4. `device.cpp` imports the buffers and submits the job.

## drm_hwcomposer

[EtnablitBackend.cpp](docs/EtnablitBackend.cpp) is a sketch of a backend, about 460 lines. It compiles against drm_hwcomposer `af35ba1` (December 2026), but it **has never run on Android**.

Video goes straight to an overlay plane if the display accepts it. The other layers, the UI, are merged into one buffer above it, with a hole for the video. Everything else is drawn by the GPU, as before.

It adds two classes and leaves the rest of drm_hwcomposer alone:

1. **`EtnablitPlanner`** runs when SurfaceFlinger asks how each layer will be drawn. It asks `etnablit_can_compose()` and leaves the rest to SurfaceFlinger. SurfaceFlinger draws into one buffer, so the layers between two of its own have to go there too. If there is a YUV layer, the planner first tries it on an overlay plane with a KMS test commit. It draws the video with the GPU if the display refuses, or if SurfaceFlinger needs layers both below and above it.
2. **`EtnablitCommitSink`** runs when the frame is shown. It calls `etnablit_compose()` with the UI layers and SurfaceFlinger's buffer, then commits the result on the primary plane with the GPU's fence. If only the video changed, it shows the last UI buffer again and the GPU does nothing. A video alone on the screen needs no UI buffer at all.

Release fences need no work: drm_hwcomposer hands out the one that signals when the next frame is on the screen, and by then the GPU has long finished reading.

To try it:

1. Add the file to `backend/` and to the build, together with etnablit's `src/*.cpp`. The library needs C++20 and the include paths `include`, `src` and `uapi`; the backend itself needs only `include`.
2. It registers under the name `mmp`, the PXA986 display driver, so it is picked automatically. Change the name for another display.
3. Make gralloc allocate linear buffers that the GPU can use.

Expect to work on these:

- **Framebuffer errors in the log.** drm_hwcomposer tries to turn every layer into a display framebuffer. The PXA986 display refuses some of them, such as NV12 and buffers that are not physically contiguous. The backend does not need them, but each attempt costs time and a log line. Giving the pipeline an importer that skips layers, as the Qualcomm backend does, would solve it.
- **Video formats.** The PXA986 overlay takes only `YUV420` and `YVU420` in physically contiguous memory, limited range and not rotated. A decoder that gives out NV12 has to be told to use one of these, or the GPU draws the video. There is one overlay, so a second video is always drawn by the GPU.
- **GPU failures.** If `etnablit_compose()` fails, the frame is dropped. A real backend should send the next one to SurfaceFlinger.

## Licence

GPL-2.0-or-later. The files in `src/regs` and `uapi` come from other projects and carry their own notices.

drm_hwcomposer is under Apache-2.0, which can be combined with the GPL only from version 3 on. A composer service that contains etnablit must therefore be distributed under GPLv3, and cannot also contain closed libraries.
