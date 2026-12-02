/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Copyright (c) 2026 Stanislav Sedov <stas@deglitch.com>
 *
 * kwvirtio's interface to its virtio drivers, beside virtio_bus_if.
 */

#ifndef _WASM_DEV_KWVIRTIO_KWVIRTIO_H_
#define	_WASM_DEV_KWVIRTIO_KWVIRTIO_H_

/*
 * Whether the device of child (a driver on kwvirtio) is gone: a restored
 * snapshot found the host without it, or without a negotiated feature.
 * It stays gone until the reboot. kwvirtio's wasm_restore handler runs
 * before the drivers' (EVENTHANDLER_PRI_FIRST: a driver registers its own
 * at a later priority), so theirs see it. The transport only stops
 * notifying the host and leaves the device out of the busy rule; since
 * virtqueue_enqueue() does not pass through it, a driver must test this
 * before it posts a buffer and fail the request (ENXIO).
 */
bool	kwvirtio_gone(device_t child);

#endif /* !_WASM_DEV_KWVIRTIO_KWVIRTIO_H_ */
