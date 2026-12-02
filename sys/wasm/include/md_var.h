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

struct ksiginfo;
struct thread;
struct trapframe;
/* trap.c: kwemu setup, and the user-mode loop of a thread. */
void	wasm_kwemu_init(void);
void	wasm_user_mode(struct thread *td) __dead2;

/* park.c: park-and-resume cycles. */
extern u_int wasm_park_users;
extern u_int wasm_park_point;
/* How often the idle thread looks at the point again while it waits. */
#define	WASM_PARK_POINT_POLL_NS	(10 * 1000 * 1000)
bool	wasm_park_idle(void);
void	wasm_park_point_leave(bool restored);
void	wasm_park_request(bool snapshot, bool sync);
void	wasm_park_user(struct thread *td);
void	wasm_park_syscall(struct thread *td, struct trapframe *tf);
void	wasm_park_erestart(struct thread *td, struct trapframe *tf);
void	wasm_park_sendsig(struct thread *td, struct trapframe *tf,
	    struct ksiginfo *ksi);

#endif /* !_MACHINE_MD_VAR_H_ */
