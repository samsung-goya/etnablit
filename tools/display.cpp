// SPDX-License-Identifier: GPL-2.0-or-later
#include "display.h"

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <vector>

#include <drm/drm.h>
#include <drm/drm_fourcc.h>
#include <drm/drm_mode.h>
#include <fcntl.h>
#include <linux/sync_file.h>
#include <sys/ioctl.h>
#include <unistd.h>

static int xioctl(int fd, unsigned long req, void *arg)
{
	int ret;

	do {
		ret = ioctl(fd, req, arg);
	} while (ret < 0 && (errno == EINTR || errno == EAGAIN));

	return ret < 0 ? -errno : 0;
}

Display::~Display()
{
	if (fd_ >= 0)
		close(fd_);	// frees the buffers and brings the text console back
}

// Returns the id of a property, or 0
uint32_t Display::property(uint32_t object, uint32_t type, const char *name, uint64_t *value)
{
	drm_mode_obj_get_properties get = {};
	get.obj_id = object;
	get.obj_type = type;
	if (xioctl(fd_, DRM_IOCTL_MODE_OBJ_GETPROPERTIES, &get))
		return 0;

	std::vector<uint32_t> ids(get.count_props);
	std::vector<uint64_t> values(get.count_props);
	get.props_ptr = (uintptr_t)ids.data();
	get.prop_values_ptr = (uintptr_t)values.data();
	if (xioctl(fd_, DRM_IOCTL_MODE_OBJ_GETPROPERTIES, &get))
		return 0;

	for (size_t i = 0; i < ids.size(); i++) {
		drm_mode_get_property p = {};
		p.prop_id = ids[i];
		if (!xioctl(fd_, DRM_IOCTL_MODE_GETPROPERTY, &p) && !strcmp(p.name, name)) {
			if (value)
				*value = values[i];
			return ids[i];
		}
	}
	return 0;
}

int Display::find_plane(int crtc_index)
{
	drm_mode_get_plane_res res = {};
	int ret = xioctl(fd_, DRM_IOCTL_MODE_GETPLANERESOURCES, &res);
	if (ret)
		return ret;
	std::vector<uint32_t> planes(res.count_planes);
	res.plane_id_ptr = (uintptr_t)planes.data();
	ret = xioctl(fd_, DRM_IOCTL_MODE_GETPLANERESOURCES, &res);
	if (ret)
		return ret;

	for (uint32_t id : planes) {
		drm_mode_get_plane p = {};
		uint64_t type;
		p.plane_id = id;
		if (xioctl(fd_, DRM_IOCTL_MODE_GETPLANE, &p) ||
		    !(p.possible_crtcs & 1u << crtc_index))
			continue;
		if (property(id, DRM_MODE_OBJECT_PLANE, "type", &type) && type == 1 /* primary */) {
			plane_ = id;
			return 0;
		}
	}
	return -ENODEV;
}

int Display::find_pipe()
{
	drm_mode_card_res res = {};
	int ret = xioctl(fd_, DRM_IOCTL_MODE_GETRESOURCES, &res);
	if (ret)
		return ret;
	std::vector<uint32_t> connectors(res.count_connectors), crtcs(res.count_crtcs);
	res.connector_id_ptr = (uintptr_t)connectors.data();
	res.crtc_id_ptr = (uintptr_t)crtcs.data();
	res.count_fbs = res.count_encoders = 0;
	ret = xioctl(fd_, DRM_IOCTL_MODE_GETRESOURCES, &res);
	if (ret)
		return ret;

	for (uint32_t id : connectors) {
		drm_mode_get_connector c = {};
		c.connector_id = id;
		if (xioctl(fd_, DRM_IOCTL_MODE_GETCONNECTOR, &c) || c.connection != 1 ||
		    !c.count_modes || !c.count_encoders)
			continue;
		std::vector<drm_mode_modeinfo> modes(c.count_modes);
		std::vector<uint32_t> encoders(c.count_encoders);
		c.modes_ptr = (uintptr_t)modes.data();
		c.encoders_ptr = (uintptr_t)encoders.data();
		c.count_props = 0;
		ret = xioctl(fd_, DRM_IOCTL_MODE_GETCONNECTOR, &c);
		if (ret)
			return ret;

		drm_mode_get_encoder e = {};
		e.encoder_id = encoders[0];
		ret = xioctl(fd_, DRM_IOCTL_MODE_GETENCODER, &e);
		if (ret)
			return ret;
		for (size_t i = 0; i < crtcs.size(); i++) {
			if (!(e.possible_crtcs & 1u << i) || find_plane(i))
				continue;
			drm_mode_create_blob blob = {};
			blob.data = (uintptr_t)&modes[0];
			blob.length = sizeof(modes[0]);
			ret = xioctl(fd_, DRM_IOCTL_MODE_CREATEPROPBLOB, &blob);
			if (ret)
				return ret;
			connector_ = id;
			crtc_ = crtcs[i];
			mode_blob_ = blob.blob_id;
			width_ = modes[0].hdisplay;
			height_ = modes[0].vdisplay;
			return 0;
		}
	}
	return -ENODEV;
}

int Display::try_card(const char *path)
{
	fd_ = ::open(path, O_RDWR | O_CLOEXEC);
	if (fd_ < 0)
		return -errno;

	drm_set_client_cap planes = {DRM_CLIENT_CAP_UNIVERSAL_PLANES, 1};
	drm_set_client_cap atomic = {DRM_CLIENT_CAP_ATOMIC, 1};
	int ret = xioctl(fd_, DRM_IOCTL_SET_CLIENT_CAP, &planes);
	if (!ret)
		ret = xioctl(fd_, DRM_IOCTL_SET_CLIENT_CAP, &atomic);
	if (!ret)
		ret = find_pipe();
	if (ret) {
		close(fd_);
		fd_ = -1;
	}
	return ret;
}

int Display::open()
{
	for (int i = 0; i < 16; i++) {
		char path[32];
		snprintf(path, sizeof(path), "/dev/dri/card%d", i);
		if (!try_card(path))
			return 0;
	}
	return -ENODEV;
}

int Display::create_buffer(etnablit_buffer *b, uint32_t *fb)
{
	drm_mode_create_dumb dumb = {};
	dumb.width = width_;
	dumb.height = height_;
	dumb.bpp = 32;
	int ret = xioctl(fd_, DRM_IOCTL_MODE_CREATE_DUMB, &dumb);
	if (ret)
		return ret;

	drm_prime_handle prime = {};
	prime.handle = dumb.handle;
	prime.flags = DRM_CLOEXEC | DRM_RDWR;
	ret = xioctl(fd_, DRM_IOCTL_PRIME_HANDLE_TO_FD, &prime);
	if (ret)
		return ret;

	drm_mode_fb_cmd2 cmd = {};
	cmd.width = width_;
	cmd.height = height_;
	cmd.pixel_format = DRM_FORMAT_XRGB8888;
	cmd.handles[0] = dumb.handle;
	cmd.pitches[0] = dumb.pitch;
	ret = xioctl(fd_, DRM_IOCTL_MODE_ADDFB2, &cmd);
	if (ret) {
		close(prime.fd);
		return ret;
	}

	*b = {};
	b->width = width_;
	b->height = height_;
	b->format = DRM_FORMAT_XRGB8888;
	b->fd[0] = prime.fd;
	b->pitch[0] = dumb.pitch;
	*fb = cmd.fb_id;
	return 0;
}

int Display::show(uint32_t fb, int in_fence, int *out_fence)
{
	const uint32_t P = DRM_MODE_OBJECT_PLANE, C = DRM_MODE_OBJECT_CRTC;
	int32_t fence = -1;
	// grouped by object, as the kernel wants them
	const struct {
		uint32_t object, type;
		const char *name;
		uint64_t value;
	} props[kProps] = {
		{plane_, P, "FB_ID", fb},
		{plane_, P, "IN_FENCE_FD", (uint64_t)(int64_t)in_fence},
		{plane_, P, "CRTC_ID", crtc_},
		{plane_, P, "SRC_X", 0},
		{plane_, P, "SRC_Y", 0},
		{plane_, P, "SRC_W", (uint64_t)width_ << 16},
		{plane_, P, "SRC_H", (uint64_t)height_ << 16},
		{plane_, P, "CRTC_X", 0},
		{plane_, P, "CRTC_Y", 0},
		{plane_, P, "CRTC_W", width_},
		{plane_, P, "CRTC_H", height_},
		{crtc_, C, "OUT_FENCE_PTR", (uintptr_t)&fence},
		{crtc_, C, "MODE_ID", mode_blob_},
		{crtc_, C, "ACTIVE", 1},
		{connector_, DRM_MODE_OBJECT_CONNECTOR, "CRTC_ID", crtc_},
	};
	uint32_t objects[] = {plane_, crtc_, connector_}, counts[] = {11, 3, 1};
	uint64_t values[kProps];
	for (int i = 0; i < kProps; i++) {
		values[i] = props[i].value;
		if (!prop_ids_[i])
			prop_ids_[i] = property(props[i].object, props[i].type, props[i].name,
						nullptr);
		if (!prop_ids_[i])
			return -ENOENT;
	}

	drm_mode_atomic req = {};
	req.flags = mode_set_ ? DRM_MODE_ATOMIC_NONBLOCK : DRM_MODE_ATOMIC_ALLOW_MODESET;
	req.count_objs = 3;
	req.objs_ptr = (uintptr_t)objects;
	req.count_props_ptr = (uintptr_t)counts;
	req.props_ptr = (uintptr_t)prop_ids_;
	req.prop_values_ptr = (uintptr_t)values;
	int ret = xioctl(fd_, DRM_IOCTL_MODE_ATOMIC, &req);
	if (!ret)
		mode_set_ = true;
	*out_fence = ret ? -1 : fence;
	return ret;
}

double fence_time(int fd)
{
	sync_fence_info fences[8] = {};
	sync_file_info info = {};
	info.num_fences = 8;
	info.sync_fence_info = (uintptr_t)fences;
	if (xioctl(fd, SYNC_IOC_FILE_INFO, &info) || info.status != 1)
		return 0;

	uint64_t last = 0;
	for (uint32_t i = 0; i < info.num_fences && i < 8; i++)
		last = std::max<uint64_t>(last, fences[i].timestamp_ns);
	return last * 1e-9;
}
