/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Copyright (c) 2026 Stanislav Sedov <stas@deglitch.com>
 *
 * WebAssembly has no ifuncs. Code that would use one checks __NO_IFUNC and
 * dispatches through a function pointer instead.
 */

#ifndef	_MACHINE_IFUNC_H_
#define	_MACHINE_IFUNC_H_

#define	__NO_IFUNC	1

#endif /* !_MACHINE_IFUNC_H_ */
