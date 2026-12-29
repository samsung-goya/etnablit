// SPDX-License-Identifier: GPL-2.0-or-later
// Thin wrapper around the etnaviv DRM driver. Functions return 0 or -errno.
#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

#include <drm/etnaviv_drm.h>

#include "stream.h"

namespace eb2d {

struct Features {
	uint32_t model, revision;
	uint32_t bits[6];	// chipFeatures, chipMinorFeatures0..4
};

class Device {
public:
	Device() = default;
	~Device();
	Device(const Device &) = delete;
	Device &operator=(const Device &) = delete;

	// node: render node path, or nullptr to pick the first etnaviv core with a 2D pipe
	int open(const char *node);

	const Features &features() const { return features_; }

	// Buffers for tests and tools. CPU access must sit between cpu_begin() and
	// cpu_end(). They are cached, because on the PXA986 an "uncached" mapping can
	// read old data from the L2 cache.
	int alloc(size_t size, uint32_t *handle);
	int cpu_begin(uint32_t handle, bool write);
	int cpu_end(uint32_t handle);
	void close_handle(uint32_t handle);
	int map(uint32_t handle, size_t size, void **ptr);
	int export_fd(uint32_t handle, int *fd);

	// dma-buf fd to GEM handle. Handles stay open while they keep being used,
	// because mapping a buffer into the GPU for every frame is slow.
	int import_fd(int fd, uint32_t *handle);
	// Call once per frame: closes imports that have not been used for a while.
	void age_imports();

	// in_fence may be -1. out_fence may be nullptr.
	int submit(const Stream &s, int in_fence, int *out_fence);

private:
	struct Import {
		uint32_t handle;
		uint32_t last_used;
	};

	int try_open(const char *path);
	int get_param(uint32_t param, uint64_t *value);

	int fd_ = -1;
	uint32_t pipe_ = 0;
	uint32_t frame_ = 0;
	Features features_ = {};
	std::vector<Import> imports_;
	std::vector<drm_etnaviv_gem_submit_bo> bos_;
	std::vector<drm_etnaviv_gem_submit_reloc> relocs_;
};

int fence_merge(int a, int b, int *out);
// 0 when signalled cleanly, -ETIME on timeout, or the error the GPU job ended with
int fence_wait(int fd, int timeout_ms);

} // namespace eb2d
