/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Copyright (c) 2026 Stanislav Sedov <stas@deglitch.com>
 *
 * Structure offsets for wasm assembly (.S) files.
 */

#include <sys/param.h>
#include <sys/assym.h>
#include <sys/proc.h>

ASSYM(TD_PCB, offsetof(struct thread, td_pcb));
ASSYM(TD_PROC, offsetof(struct thread, td_proc));
ASSYM(TD_KSTACK, offsetof(struct thread, td_kstack));
ASSYM(TD_FRAME, offsetof(struct thread, td_frame));
