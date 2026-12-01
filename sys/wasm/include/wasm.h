/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Copyright (c) 2026 Stanislav Sedov <stas@deglitch.com>
 *
 * The host interface of the wasm kernel: host services (wasi.c) and the
 * word of pending host interrupts.
 *
 * Host interrupts are bits in wasm_host_irqs, an exported variable the host
 * sets (unkernel's js/core/kernel.ts). The kernel polls it: in the idle
 * loop, between slices of user code, at spin waits and at the
 * CPU_POLL_HINT points (machine/cpufunc.h). The bit numbers are
 * unkernel's.
 */

#ifndef _MACHINE_WASM_H_
#define	_MACHINE_WASM_H_

#define	WASM_IRQ_CONSOLE	1
#define	WASM_IRQ_NET		2
#define	WASM_IRQ_BLOCK		3
#define	WASM_IRQ_SYNC		4
#define	WASM_IRQ_INPUT		5
#define	WASM_IRQ_VSOCK		6
#define	WASM_IRQ_SHM		7
#define	WASM_IRQ_SNAPSHOT	8
#define	WASM_IRQ_PROFILE	9
#define	WASM_IRQ_VIRTIO		10
#define	WASM_IRQ_DROP_CACHES	11
#define	WASM_IRQ_SERIAL		12
#define	WASM_IRQ_USB		13
#define	WASM_IRQ_BT		14
#define	WASM_NIRQ		32

#ifdef _KERNEL

extern volatile uint32_t wasm_host_irqs;

static __inline void
wasm_raise_irq(int irq)
{
	__atomic_fetch_or(&wasm_host_irqs, 1u << irq, __ATOMIC_RELAXED);
}

/* wasi.c: host services. */
uint64_t wasm_monotonic_ns(void);
uint64_t wasm_realtime_ns(void);
ssize_t	wasm_write(int fd, const void *buf, size_t count);
size_t	wasm_console_read(void *buf, size_t count);
void	wasm_idle(int64_t timeout_ns);
void	wasm_yield(void);
size_t	wasm_cmdline(char *buf, size_t size);
uint64_t wasm_initrd_size(void);
int	wasm_initrd_read(void *buf, uint64_t size);
void	wasm_halt(int code) __dead2;
void	wasm_panic(const char *msg) __dead2;

/*
 * machdep.c: host interrupt handlers. wasm_poll_irqs(), which takes the
 * pending host interrupts, is declared in machine/cpufunc.h.
 */
int	wasm_intr_establish(int irq, void (*fn)(void *), void *arg);
/* clock.c: run the event timer if its deadline has passed. */
void	wasm_clock_poll(void);
/* clock.c: nanoseconds until the event timer's deadline, -1 if none. */
int64_t	wasm_clock_timeout(void);

#endif /* _KERNEL */

#endif /* !_MACHINE_WASM_H_ */
