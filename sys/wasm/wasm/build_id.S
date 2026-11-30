/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Copyright (c) 2026 Stanislav Sedov <stas@deglitch.com>
 *
 * kern.build_id reads the ELF build-id note between __build_id_start and
 * __build_id_end. A wasm module has no such note (wasm-ld writes a
 * build_id custom section that the kernel cannot read), so both labels
 * mark one empty location and the sysctl reports ENOENT.
 */

	.section .rodata.build_id,"",@
	.globl __build_id_start
	.globl __build_id_end
	.type __build_id_start,@object
	.type __build_id_end,@object
__build_id_start:
__build_id_end:
	.size __build_id_start, 0
	.size __build_id_end, 0
