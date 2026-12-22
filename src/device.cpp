// SPDX-License-Identifier: GPL-2.0-or-later
#include "device.h"

#include <cerrno>
#include <cstdio>
#include <cstring>
#include <ctime>

#include <drm/drm.h>
#include <drm/etnaviv_drm.h>
#include <fcntl.h>
#include <linux/sync_file.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

namespace eb2d {

// An imported buffer is closed after this many frames without use.
static constexpr uint32_t kImportMaxAge = 8;

static int xioctl(int fd, unsigned long req, void *arg)
{
	int ret;

	do {
		ret = ioctl(fd, req, arg);
	} while (ret < 0 && (errno == EINTR || errno == EAGAIN));

	return ret < 0 ? -errno : 0;
}

Device::~Device()
{
	if (fd_ >= 0)
		::close(fd_);	// also releases every GEM handle
}

int Device::get_param(uint32_t param, uint64_t *value)
{
	drm_etnaviv_param req = {};
	req.pipe = pipe_;
	req.param = param;
	int ret = xioctl(fd_, DRM_IOCTL_ETNAVIV_GET_PARAM, &req);
	*value = req.value;
	return ret;
}

int Device::try_open(const char *path)
{
	fd_ = ::open(path, O_RDWR | O_CLOEXEC);
	if (fd_ < 0)
		return -errno;

	char name[32] = {};
	drm_version ver = {};
	ver.name = name;
	ver.name_len = sizeof(name) - 1;
	int ret = xioctl(fd_, DRM_IOCTL_VERSION, &ver);
	if (!ret && strcmp(name, "etnaviv"))
		ret = -ENODEV;

	// "pipe" is the index of a GPU core, not the 2D/3D pipe within it
	for (pipe_ = 0; !ret && pipe_ < ETNA_MAX_PIPES; pipe_++) {
		uint64_t v;
		if (get_param(ETNAVIV_PARAM_GPU_FEATURES_0, &v))
			continue;
		if (!(v & chipFeatures_PIPE_2D))
			continue;

		features_.bits[0] = v;
		for (int i = 1; i < 6; i++) {
			get_param(ETNAVIV_PARAM_GPU_FEATURES_0 + i, &v);
			features_.bits[i] = v;
		}
		get_param(ETNAVIV_PARAM_GPU_MODEL, &v);
		features_.model = v;
		get_param(ETNAVIV_PARAM_GPU_REVISION, &v);
		features_.revision = v;
		return 0;
	}

	::close(fd_);
	fd_ = -1;
	return ret ? ret : -ENODEV;
}

int Device::open(const char *node)
{
	if (node)
		return try_open(node);

	int first_error = -ENODEV;
	for (int minor = 128; minor < 192; minor++) {
		char path[32];
		snprintf(path, sizeof(path), "/dev/dri/renderD%d", minor);
		int ret = try_open(path);
		if (!ret)
			return 0;
		// report e.g. a permission problem rather than "no such device"
		if (first_error == -ENODEV && ret != -ENOENT)
			first_error = ret;
	}
	return first_error;
}

int Device::alloc(size_t size, uint32_t *handle)
{
	drm_etnaviv_gem_new req = {};
	req.size = size;
	req.flags = ETNA_BO_CACHED;
	int ret = xioctl(fd_, DRM_IOCTL_ETNAVIV_GEM_NEW, &req);
	*handle = req.handle;
	return ret;
}

int Device::cpu_begin(uint32_t handle, bool write)
{
	timespec now;
	clock_gettime(CLOCK_MONOTONIC, &now);

	drm_etnaviv_gem_cpu_prep req = {};
	req.handle = handle;
	req.op = ETNA_PREP_READ | (write ? ETNA_PREP_WRITE : 0);
	req.timeout.tv_sec = now.tv_sec + 5;
	req.timeout.tv_nsec = now.tv_nsec;
	return xioctl(fd_, DRM_IOCTL_ETNAVIV_GEM_CPU_PREP, &req);
}

int Device::cpu_end(uint32_t handle)
{
	drm_etnaviv_gem_cpu_fini req = {};
	req.handle = handle;
	return xioctl(fd_, DRM_IOCTL_ETNAVIV_GEM_CPU_FINI, &req);
}

void Device::close_handle(uint32_t handle)
{
	drm_gem_close req = {};
	req.handle = handle;
	xioctl(fd_, DRM_IOCTL_GEM_CLOSE, &req);
}

int Device::map(uint32_t handle, size_t size, void **ptr)
{
	drm_etnaviv_gem_info req = {};
	req.handle = handle;
	int ret = xioctl(fd_, DRM_IOCTL_ETNAVIV_GEM_INFO, &req);
	if (ret)
		return ret;
	*ptr = mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd_, req.offset);
	return *ptr == MAP_FAILED ? -errno : 0;
}

int Device::export_fd(uint32_t handle, int *fd)
{
	drm_prime_handle req = {};
	req.handle = handle;
	req.flags = DRM_CLOEXEC | DRM_RDWR;
	int ret = xioctl(fd_, DRM_IOCTL_PRIME_HANDLE_TO_FD, &req);
	*fd = ret ? -1 : req.fd;
	return ret;
}

int Device::import_fd(int fd, uint32_t *handle)
{
	drm_prime_handle req = {};
	req.fd = fd;
	int ret = xioctl(fd_, DRM_IOCTL_PRIME_FD_TO_HANDLE, &req);
	if (ret)
		return ret;
	*handle = req.handle;

	// The kernel returns the same handle again for a buffer that is still imported
	for (Import &i : imports_) {
		if (i.handle == req.handle) {
			i.last_used = frame_;
			return 0;
		}
	}
	imports_.push_back({req.handle, frame_});
	return 0;
}

void Device::age_imports()
{
	frame_++;
	for (size_t i = 0; i < imports_.size();) {
		if (frame_ - imports_[i].last_used > kImportMaxAge) {
			close_handle(imports_[i].handle);
			imports_[i] = imports_.back();
			imports_.pop_back();
		} else {
			i++;
		}
	}
}

int Device::submit(const Stream &s, int in_fence, int *out_fence)
{
	std::vector<drm_etnaviv_gem_submit_bo> bos;
	std::vector<drm_etnaviv_gem_submit_reloc> relocs;

	relocs.reserve(s.relocs.size());
	for (const Reloc &r : s.relocs) {
		size_t i = 0;
		while (i < bos.size() && bos[i].handle != r.handle)
			i++;
		if (i == bos.size()) {
			bos.push_back({});
			bos[i].handle = r.handle;
		}
		bos[i].flags |= r.write ? ETNA_SUBMIT_BO_WRITE : ETNA_SUBMIT_BO_READ;

		drm_etnaviv_gem_submit_reloc rel = {};
		rel.submit_offset = r.word * 4;
		rel.reloc_idx = i;
		rel.reloc_offset = r.offset;
		relocs.push_back(rel);
	}

	drm_etnaviv_gem_submit req = {};
	req.pipe = pipe_;
	req.exec_state = ETNA_PIPE_2D;
	req.nr_bos = bos.size();
	req.bos = (uintptr_t)bos.data();
	req.nr_relocs = relocs.size();
	req.relocs = (uintptr_t)relocs.data();
	req.stream_size = s.words.size() * 4;
	req.stream = (uintptr_t)s.words.data();
	req.fence_fd = in_fence;
	if (in_fence >= 0)
		req.flags |= ETNA_SUBMIT_FENCE_FD_IN;
	if (out_fence)
		req.flags |= ETNA_SUBMIT_FENCE_FD_OUT;

	int ret = xioctl(fd_, DRM_IOCTL_ETNAVIV_GEM_SUBMIT, &req);
	if (out_fence)
		*out_fence = ret ? -1 : req.fence_fd;
	return ret;
}

int fence_merge(int a, int b, int *out)
{
	sync_merge_data req = {};
	strcpy(req.name, "etnablit");
	req.fd2 = b;
	int ret = xioctl(a, SYNC_IOC_MERGE, &req);
	*out = ret ? -1 : req.fence;
	return ret;
}

int fence_wait(int fd, int timeout_ms)
{
	pollfd p = {fd, POLLIN, 0};
	int ret;

	do {
		ret = poll(&p, 1, timeout_ms);
	} while (ret < 0 && errno == EINTR);
	if (ret < 0)
		return -errno;
	if (!ret)
		return -ETIME;

	sync_file_info info = {};
	ret = xioctl(fd, SYNC_IOC_FILE_INFO, &info);
	if (ret)
		return ret;
	return info.status < 0 ? info.status : 0;
}

} // namespace eb2d
