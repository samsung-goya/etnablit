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
	if (fd_ < 0)
		return;
	if (video_below_) {
		// The order outlives us, and other programs may expect the usual one
		video_below_ = false;
		Update off;
		off.set_ui = off.set_video = true;
		submit(off, false, nullptr);
	}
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

int Display::find_planes(int crtc_index)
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

	plane_ = video_plane_ = 0;
	for (uint32_t id : planes) {
		drm_mode_get_plane p = {};
		uint64_t type;
		p.plane_id = id;
		if (xioctl(fd_, DRM_IOCTL_MODE_GETPLANE, &p) ||
		    !(p.possible_crtcs & 1u << crtc_index) ||
		    !property(id, DRM_MODE_OBJECT_PLANE, "type", &type))
			continue;
		if (type == 1 /* primary */ && !plane_)
			plane_ = id;
		else if (type == 0 /* overlay */ && !video_plane_)
			video_plane_ = id;
	}
	return plane_ ? 0 : -ENODEV;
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
			if (!(e.possible_crtcs & 1u << i) || find_planes(i))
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
			refresh_time_ = modes[0].htotal * modes[0].vtotal /
					(modes[0].clock * 1e3);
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

int Display::create_buffer(etnablit_buffer *b, uint32_t *fb, uint32_t format)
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

	*b = {};
	b->width = width_;
	b->height = height_;
	b->format = format;
	b->fd[0] = prime.fd;
	b->pitch[0] = dumb.pitch;
	ret = import(*b, fb);
	if (ret)
		close(prime.fd);
	return ret;
}

int Display::import(const etnablit_buffer &b, uint32_t *fb)
{
	drm_prime_handle prime = {};
	prime.fd = b.fd[0];
	int ret = xioctl(fd_, DRM_IOCTL_PRIME_FD_TO_HANDLE, &prime);
	if (ret)
		return ret;

	drm_mode_fb_cmd2 cmd = {};
	cmd.width = b.width;
	cmd.height = b.height;
	cmd.pixel_format = b.format;
	for (int i = 0; i < 3 && b.pitch[i]; i++) {
		cmd.handles[i] = prime.handle;
		cmd.pitches[i] = b.pitch[i];
		cmd.offsets[i] = b.offset[i];
	}
	ret = xioctl(fd_, DRM_IOCTL_MODE_ADDFB2, &cmd);
	*fb = cmd.fb_id;
	return ret;
}

int Display::use_video_plane()
{
	const uint32_t P = DRM_MODE_OBJECT_PLANE;
	if (!video_plane_ || !property(plane_, P, "zpos", nullptr) ||
	    !property(video_plane_, P, "zpos", nullptr) ||
	    !property(plane_, P, "pixel blend mode", nullptr) ||
	    !property(video_plane_, P, "COLOR_ENCODING", nullptr))
		return -EOPNOTSUPP;
	video_below_ = true;
	return 0;
}

int Display::show(uint32_t fb, int in_fence, int *out_fence)
{
	Update u;
	u.set_ui = true;
	u.ui_fb = fb;
	u.ui_fence = in_fence;
	return commit(u, out_fence);
}

int Display::submit(const Update &u, bool test, int *out_fence)
{
	const uint32_t P = DRM_MODE_OBJECT_PLANE, C = DRM_MODE_OBJECT_CRTC;
	std::vector<uint32_t> objects, counts, ids;
	std::vector<uint64_t> values;
	int32_t fence = -1;
	bool missing = false;

	// The kernel wants the properties grouped by object
	auto set = [&](uint32_t object, uint32_t type, const char *name, uint64_t value) {
		auto k = std::find_if(known_.begin(), known_.end(), [&](const Known &k) {
			return k.object == object && !strcmp(k.name, name);
		});
		if (k == known_.end())
			k = known_.insert(k, {object, name, property(object, type, name, nullptr)});
		missing |= !k->id;
		if (objects.empty() || objects.back() != object) {
			objects.push_back(object);
			counts.push_back(0);
		}
		counts.back()++;
		ids.push_back(k->id);
		values.push_back(value);
	};
	auto set_plane = [&](uint32_t plane, uint32_t fb, const etnablit_rect &crop,
			     const etnablit_rect &dst) {
		set(plane, P, "FB_ID", fb);
		set(plane, P, "CRTC_ID", fb ? crtc_ : 0);
		if (!fb)
			return;
		set(plane, P, "SRC_X", (uint64_t)crop.left << 16);
		set(plane, P, "SRC_Y", (uint64_t)crop.top << 16);
		set(plane, P, "SRC_W", (uint64_t)(crop.right - crop.left) << 16);
		set(plane, P, "SRC_H", (uint64_t)(crop.bottom - crop.top) << 16);
		set(plane, P, "CRTC_X", (uint64_t)(int64_t)dst.left);
		set(plane, P, "CRTC_Y", (uint64_t)(int64_t)dst.top);
		set(plane, P, "CRTC_W", dst.right - dst.left);
		set(plane, P, "CRTC_H", dst.bottom - dst.top);
	};

	if (u.set_ui) {
		const etnablit_rect all = {0, 0, (int)width_, (int)height_};
		set_plane(plane_, u.ui_fb, all, all);
		if (u.ui_fb)
			set(plane_, P, "IN_FENCE_FD", (uint64_t)(int64_t)u.ui_fence);
	}
	if (u.set_ui && (video_below_ || u.set_video)) {
		set(plane_, P, "zpos", video_below_);
		set(plane_, P, "pixel blend mode", 1 /* Coverage */);
	}
	if (u.set_video) {
		set_plane(video_plane_, u.video_fb, u.crop, u.dst);
		set(video_plane_, P, "zpos", !video_below_);
		if (u.video_fb)
			set(video_plane_, P, "COLOR_ENCODING", u.bt709 /* 0: BT.601 */);
	}
	if (out_fence)
		set(crtc_, C, "OUT_FENCE_PTR", (uintptr_t)&fence);
	if (!mode_set_) {
		set(crtc_, C, "MODE_ID", mode_blob_);
		set(crtc_, C, "ACTIVE", 1);
		set(connector_, DRM_MODE_OBJECT_CONNECTOR, "CRTC_ID", crtc_);
	}
	if (missing)
		return -ENOENT;

	drm_mode_atomic req = {};
	req.flags = test ? DRM_MODE_ATOMIC_TEST_ONLY : 0;
	if (!mode_set_)
		req.flags |= DRM_MODE_ATOMIC_ALLOW_MODESET;
	else if (out_fence)
		req.flags |= DRM_MODE_ATOMIC_NONBLOCK;
	req.count_objs = objects.size();
	req.objs_ptr = (uintptr_t)objects.data();
	req.count_props_ptr = (uintptr_t)counts.data();
	req.props_ptr = (uintptr_t)ids.data();
	req.prop_values_ptr = (uintptr_t)values.data();
	int ret = xioctl(fd_, DRM_IOCTL_MODE_ATOMIC, &req);
	if (!ret && !test)
		mode_set_ = true;
	if (out_fence)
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
