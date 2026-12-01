/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Copyright (c) 2026 Stanislav Sedov <stas@deglitch.com>
 */

#ifndef	_MACHINE_MD_VAR_H_
#define	_MACHINE_MD_VAR_H_

extern long Maxmem;
extern char sigcode[];
extern int szsigcode;
extern u_long elf_hwcap;
extern u_long elf_hwcap2;
extern u_long elf_hwcap3;
extern u_long elf_hwcap4;

struct dumperinfo;
struct minidumpstate;

int	cpu_minidumpsys(struct dumperinfo *, const struct minidumpstate *);

/* Boot: machine setup before mi_startup(). */
void	initwasm(void);
void	mi_startup(void);

struct thread;
/* trap.c: kwemu setup, and the user-mode loop of a thread. */
void	wasm_kwemu_init(void);
void	wasm_user_mode(struct thread *td) __dead2;

/* park.c: park-and-resume cycles. */
extern u_int wasm_park_users;
void	wasm_park_user(struct thread *td);

#endif /* !_MACHINE_MD_VAR_H_ */
