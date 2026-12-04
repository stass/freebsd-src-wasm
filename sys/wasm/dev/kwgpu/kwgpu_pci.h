/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Copyright (c) 2026 Stanislav Sedov <stas@deglitch.com>
 */

#ifndef _WASM_DEV_KWGPU_KWGPU_PCI_H_
#define	_WASM_DEV_KWGPU_KWGPU_PCI_H_

/*
 * The render node's minor: its devfs name is drm/128, as drm-kmod names
 * the first render node, and its drm-kmod sysctls are hw.dri.0.
 */
#define	KWGPU_RENDER_MINOR	128
#define	KWGPU_RENDER_BASE	128	/* drm-kmod's first render minor */

/* The PCI identity libdrm asks for (kwgpu_pci.c). */
void	kwgpu_pci_attach(device_t dev);

#endif /* !_WASM_DEV_KWGPU_KWGPU_PCI_H_ */
