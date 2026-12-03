/*-
 * SPDX-License-Identifier: MIT
 *
 * Copyright 1999 Precision Insight, Inc., Cedar Park, Texas.
 * Copyright 2000 VA Linux Systems, Inc., Sunnyvale, California.
 * Copyright 2013 Red Hat
 * All Rights Reserved.
 *
 * Permission is hereby granted, free of charge, to any person obtaining a
 * copy of this software and associated documentation files (the "Software"),
 * to deal in the Software without restriction, including without limitation
 * the rights to use, copy, modify, merge, publish, distribute, sublicense,
 * and/or sell copies of the Software, and to permit persons to whom the
 * Software is furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice (including the next
 * paragraph) shall be included in all copies or substantial portions of the
 * Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.  IN NO EVENT SHALL
 * THE AUTHORS AND/OR ITS SUPPLIERS BE LIABLE FOR ANY CLAIM, DAMAGES OR
 * OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE,
 * ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR
 * OTHER DEALINGS IN THE SOFTWARE.
 *
 * The part of libdrm's drm.h and virtgpu_drm.h that kwgpu's render node
 * answers: the generic ioctls in group 'd' below DRM_COMMAND_BASE and
 * virtio-gpu's above it. Numbers are built with FreeBSD's _IOW/_IOWR, as
 * libdrm's drm.h builds them on FreeBSD, so they are what a Mesa built on
 * FreeBSD issues (an _IOWR number equals Linux's; an _IOW one does not).
 * Structures are unchanged; tests/kwgputest.c includes this file.
 */

#ifndef _WASM_DEV_KWGPU_VIRTGPU_DRM_H_
#define	_WASM_DEV_KWGPU_VIRTGPU_DRM_H_

#include <sys/types.h>
#include <sys/fcntl.h>
#include <sys/ioccom.h>

#define	DRM_IOCTL_BASE			'd'
#define	DRM_IOW(nr, type)		_IOW(DRM_IOCTL_BASE, nr, type)
#define	DRM_IOWR(nr, type)		_IOWR(DRM_IOCTL_BASE, nr, type)
#define	DRM_COMMAND_BASE		0x40

/* drm.h */
struct drm_version {
	int		 version_major;
	int		 version_minor;
	int		 version_patchlevel;
	size_t		 name_len;
	char		*name;
	size_t		 date_len;
	char		*date;
	size_t		 desc_len;
	char		*desc;
};

struct drm_gem_close {
	uint32_t	handle;
	uint32_t	pad;
};

struct drm_get_cap {
	uint64_t	capability;
	uint64_t	value;
};

struct drm_set_client_cap {
	uint64_t	capability;
	uint64_t	value;
};

struct drm_prime_handle {
	uint32_t	handle;
	uint32_t	flags;		/* DRM_CLOEXEC, DRM_RDWR */
	int32_t		fd;
};

#define	DRM_CLOEXEC			O_CLOEXEC
#define	DRM_RDWR			O_RDWR

#define	DRM_CAP_DUMB_BUFFER		0x1
#define	DRM_CAP_PRIME			0x5
#define	DRM_PRIME_CAP_IMPORT		0x1
#define	DRM_PRIME_CAP_EXPORT		0x2
#define	DRM_CAP_TIMESTAMP_MONOTONIC	0x6
#define	DRM_CAP_SYNCOBJ			0x13
#define	DRM_CAP_SYNCOBJ_TIMELINE	0x14

#define	DRM_IOCTL_VERSION		DRM_IOWR(0x00, struct drm_version)
#define	DRM_IOCTL_GEM_CLOSE		DRM_IOW(0x09, struct drm_gem_close)
#define	DRM_IOCTL_GET_CAP		DRM_IOWR(0x0c, struct drm_get_cap)
#define	DRM_IOCTL_SET_CLIENT_CAP	DRM_IOW(0x0d, struct drm_set_client_cap)
#define	DRM_IOCTL_PRIME_HANDLE_TO_FD	DRM_IOWR(0x2d, struct drm_prime_handle)
#define	DRM_IOCTL_PRIME_FD_TO_HANDLE	DRM_IOWR(0x2e, struct drm_prime_handle)

/* virtgpu_drm.h */
#define	DRM_VIRTGPU_MAP			0x01
#define	DRM_VIRTGPU_EXECBUFFER		0x02
#define	DRM_VIRTGPU_GETPARAM		0x03
#define	DRM_VIRTGPU_RESOURCE_CREATE	0x04
#define	DRM_VIRTGPU_RESOURCE_INFO	0x05
#define	DRM_VIRTGPU_TRANSFER_FROM_HOST	0x06
#define	DRM_VIRTGPU_TRANSFER_TO_HOST	0x07
#define	DRM_VIRTGPU_WAIT		0x08
#define	DRM_VIRTGPU_GET_CAPS		0x09
#define	DRM_VIRTGPU_RESOURCE_CREATE_BLOB 0x0a
#define	DRM_VIRTGPU_CONTEXT_INIT	0x0b

#define	VIRTGPU_EXECBUF_FENCE_FD_IN	0x01
#define	VIRTGPU_EXECBUF_FENCE_FD_OUT	0x02
#define	VIRTGPU_EXECBUF_RING_IDX	0x04

struct drm_virtgpu_map {
	uint64_t	offset;		/* for mmap(2) */
	uint32_t	handle;
	uint32_t	pad;
};

struct drm_virtgpu_execbuffer {
	uint32_t	flags;
	uint32_t	size;
	uint64_t	command;	/* void * */
	uint64_t	bo_handles;	/* uint32_t * */
	uint32_t	num_bo_handles;
	int32_t		fence_fd;
	uint32_t	ring_idx;
	uint32_t	syncobj_stride;
	uint32_t	num_in_syncobjs;
	uint32_t	num_out_syncobjs;
	uint64_t	in_syncobjs;
	uint64_t	out_syncobjs;
};

#define	VIRTGPU_PARAM_3D_FEATURES	1
#define	VIRTGPU_PARAM_CAPSET_QUERY_FIX	2
#define	VIRTGPU_PARAM_RESOURCE_BLOB	3
#define	VIRTGPU_PARAM_HOST_VISIBLE	4
#define	VIRTGPU_PARAM_CROSS_DEVICE	5
#define	VIRTGPU_PARAM_CONTEXT_INIT	6
#define	VIRTGPU_PARAM_SUPPORTED_CAPSET_IDs 7
#define	VIRTGPU_PARAM_EXPLICIT_DEBUG_NAME 8

struct drm_virtgpu_getparam {
	uint64_t	param;
	uint64_t	value;		/* int *: the answer is stored there */
};

struct drm_virtgpu_resource_create {
	uint32_t	target;
	uint32_t	format;
	uint32_t	bind;
	uint32_t	width;
	uint32_t	height;
	uint32_t	depth;
	uint32_t	array_size;
	uint32_t	last_level;
	uint32_t	nr_samples;
	uint32_t	flags;
	uint32_t	bo_handle;	/* out */
	uint32_t	res_handle;	/* out */
	uint32_t	size;
	uint32_t	stride;
};

struct drm_virtgpu_resource_info {
	uint32_t	bo_handle;
	uint32_t	res_handle;	/* out */
	uint32_t	size;		/* out */
	uint32_t	blob_mem;	/* out */
};

struct drm_virtgpu_3d_box {
	uint32_t	x;
	uint32_t	y;
	uint32_t	z;
	uint32_t	w;
	uint32_t	h;
	uint32_t	d;
};

struct drm_virtgpu_3d_transfer_to_host {
	uint32_t	bo_handle;
	struct drm_virtgpu_3d_box box;
	uint32_t	level;
	uint32_t	offset;
	uint32_t	stride;
	uint32_t	layer_stride;
};

struct drm_virtgpu_3d_transfer_from_host {
	uint32_t	bo_handle;
	struct drm_virtgpu_3d_box box;
	uint32_t	level;
	uint32_t	offset;
	uint32_t	stride;
	uint32_t	layer_stride;
};

#define	VIRTGPU_WAIT_NOWAIT		1

struct drm_virtgpu_3d_wait {
	uint32_t	handle;
	uint32_t	flags;
};

struct drm_virtgpu_get_caps {
	uint32_t	cap_set_id;
	uint32_t	cap_set_ver;
	uint64_t	addr;		/* void *: size bytes are stored there */
	uint32_t	size;
	uint32_t	pad;
};

#define	DRM_IOCTL_VIRTGPU_MAP						\
	DRM_IOWR(DRM_COMMAND_BASE + DRM_VIRTGPU_MAP, struct drm_virtgpu_map)
#define	DRM_IOCTL_VIRTGPU_EXECBUFFER					\
	DRM_IOWR(DRM_COMMAND_BASE + DRM_VIRTGPU_EXECBUFFER,		\
	    struct drm_virtgpu_execbuffer)
#define	DRM_IOCTL_VIRTGPU_GETPARAM					\
	DRM_IOWR(DRM_COMMAND_BASE + DRM_VIRTGPU_GETPARAM,		\
	    struct drm_virtgpu_getparam)
#define	DRM_IOCTL_VIRTGPU_RESOURCE_CREATE				\
	DRM_IOWR(DRM_COMMAND_BASE + DRM_VIRTGPU_RESOURCE_CREATE,	\
	    struct drm_virtgpu_resource_create)
#define	DRM_IOCTL_VIRTGPU_RESOURCE_INFO					\
	DRM_IOWR(DRM_COMMAND_BASE + DRM_VIRTGPU_RESOURCE_INFO,		\
	    struct drm_virtgpu_resource_info)
#define	DRM_IOCTL_VIRTGPU_TRANSFER_FROM_HOST				\
	DRM_IOWR(DRM_COMMAND_BASE + DRM_VIRTGPU_TRANSFER_FROM_HOST,	\
	    struct drm_virtgpu_3d_transfer_from_host)
#define	DRM_IOCTL_VIRTGPU_TRANSFER_TO_HOST				\
	DRM_IOWR(DRM_COMMAND_BASE + DRM_VIRTGPU_TRANSFER_TO_HOST,	\
	    struct drm_virtgpu_3d_transfer_to_host)
#define	DRM_IOCTL_VIRTGPU_WAIT						\
	DRM_IOWR(DRM_COMMAND_BASE + DRM_VIRTGPU_WAIT,			\
	    struct drm_virtgpu_3d_wait)
#define	DRM_IOCTL_VIRTGPU_GET_CAPS					\
	DRM_IOWR(DRM_COMMAND_BASE + DRM_VIRTGPU_GET_CAPS,		\
	    struct drm_virtgpu_get_caps)

#endif /* !_WASM_DEV_KWGPU_VIRTGPU_DRM_H_ */
