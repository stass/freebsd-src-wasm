/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Copyright (c) 2026 Stanislav Sedov <stas@deglitch.com>
 *
 * The system console over the host's stdin and stdout (WASI fds 0 and 1),
 * as a console driver and the tty "kwcons". Input is polled by a callout,
 * as riscv's SBI console does; so is the host terminal's size, which the
 * tty reports (TIOCGWINSZ) and announces with SIGWINCH when it changes.
 *
 * Both the kernel's messages (cnputc) and the tty's output go to the host's
 * stdout. Each kernel line starts with Linux's "[seconds.micros] " stamp,
 * the time since the first one, which unkernel's host (ConsoleRouter) uses
 * to tell kernel messages from user output. A kernel line is written whole,
 * when it ends, so tty output never lands inside it, and on a line of its
 * own (the router sees a stamp only at a line start). While the kernel
 * holds the console (cngrab: mountroot, ddb, panic, reboot) its output is
 * not stamped: a prompt has no line end, and the host shows it all in the
 * terminal. The input callout leaves input to the prompt meanwhile.
 */

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/cons.h>
#include <sys/kdb.h>
#include <sys/kernel.h>
#include <sys/tty.h>
#include <sys/ttycom.h>

#include <machine/wasm.h>

/* The host terminal's size: rows << 16 | cols, 0 if unknown. */
uint32_t wasm_driver_console_size(void)
    __attribute__((import_module("unkernel"),
    import_name("wasm_driver_console_size")));

/* How long a read for a kernel prompt waits for input. */
#define	KWCONS_GRAB_WAIT_NS	(10 * 1000 * 1000)

/* Ticks between input polls. */
#define	KWCONS_POLL_HZ	50

static tsw_outwakeup_t kwcons_outwakeup;

static struct ttydevsw kwcons_ttydevsw = {
	.tsw_flags	= TF_NOPREFIX,
	.tsw_outwakeup	= kwcons_outwakeup,
};

static struct tty *kwcons_tp;
static uint64_t kwcons_t0;
static int kwcons_grabbed;
/* Whether the last byte written to the host ended a line. */
static bool kwcons_bol = true;
/* A long kernel line was broken: its own line end is not written again. */
static bool kwcons_broken;

/* The kernel line being written; a longer one is broken. */
static char kwcons_line[256];
static size_t kwcons_linelen;
static uint32_t kwcons_size;
static struct callout kwcons_callout;
static int kwcons_polltime;
#if defined(KDB)
static int kwcons_alt_break_state;
#endif

/* Input read from the host and not yet taken by cngetc. */
static u_char kwcons_in[64];
static u_int kwcons_in_pos, kwcons_in_len;

static cn_probe_t	kwcons_cnprobe;
static cn_init_t	kwcons_cninit;
static cn_term_t	kwcons_cnterm;
static cn_getc_t	kwcons_cngetc;
static cn_putc_t	kwcons_cnputc;
static cn_grab_t	kwcons_cngrab;
static cn_ungrab_t	kwcons_cnungrab;

CONSOLE_DRIVER(kwcons);

static void
kwcons_cnprobe(struct consdev *cp)
{
	cp->cn_pri = CN_NORMAL;
}

static void
kwcons_cninit(struct consdev *cp)
{
	strcpy(cp->cn_name, "kwcons");
}

static void
kwcons_cnterm(struct consdev *cp __unused)
{
}

/* Write out the kernel line so far, unstamped (the console is grabbed). */
static void
kwcons_put(const void *buf, size_t len)
{
	if (len == 0)
		return;
	wasm_write(1, buf, len);
	kwcons_bol = ((const char *)buf)[len - 1] == '\n';
}

static void
kwcons_flush(void)
{
	kwcons_put(kwcons_line, kwcons_linelen);
	kwcons_linelen = 0;
}

static void
kwcons_cngrab(struct consdev *cp __unused)
{
	if (kwcons_grabbed++ == 0)
		kwcons_flush();
}

static void
kwcons_cnungrab(struct consdev *cp __unused)
{
	if (kwcons_grabbed > 0)
		kwcons_grabbed--;
}

static int
kwcons_cngetc(struct consdev *cp __unused)
{
	int c;

	if (kwcons_in_pos == kwcons_in_len) {
		kwcons_in_pos = 0;
		kwcons_in_len = wasm_console_read(kwcons_in, sizeof(kwcons_in));
		if (kwcons_in_len == 0) {
			/*
			 * A kernel prompt (mountroot, ddb) spins in cngetc:
			 * wait for input a moment, so the host gets to run
			 * and deliver it.
			 */
			if (kwcons_grabbed > 0)
				wasm_idle(KWCONS_GRAB_WAIT_NS);
			return (-1);
		}
	}
	c = kwcons_in[kwcons_in_pos++];
#if defined(KDB)
	kdb_alt_break(c, &kwcons_alt_break_state);
#endif
	return (c);
}

/* Write the kernel line, stamped, with its line end. */
static void
kwcons_endline(void)
{
	char buf[32];
	uint64_t ns;
	int len;

	ns = wasm_monotonic_ns();
	if (kwcons_t0 == 0)
		kwcons_t0 = ns;
	ns = ns > kwcons_t0 ? ns - kwcons_t0 : 0;
	len = snprintf(buf, sizeof(buf), "[%5ju.%06ju] ",
	    (uintmax_t)(ns / 1000000000), (uintmax_t)(ns % 1000000000 / 1000));
	if (!kwcons_bol)
		kwcons_put("\r\n", 2);
	kwcons_put(buf, len);
	kwcons_put(kwcons_line, kwcons_linelen);
	kwcons_put("\r\n", 2);
	kwcons_linelen = 0;
}

static void
kwcons_cnputc(struct consdev *cp __unused, int c)
{
	char ch = c;

	if (kwcons_grabbed > 0) {
		kwcons_put(&ch, 1);
		return;
	}
	switch (c) {
	case '\r':
		/* cnputc sends "\r\n"; the line end is written with the line. */
		if (kwcons_linelen == 0 && !kwcons_broken)
			kwcons_put(&ch, 1);
		break;
	case '\n':
		if (kwcons_linelen != 0)
			kwcons_endline();
		else if (!kwcons_broken)
			kwcons_put(&ch, 1);
		kwcons_broken = false;
		break;
	default:
		kwcons_broken = false;
		kwcons_line[kwcons_linelen++] = ch;
		if (kwcons_linelen == sizeof(kwcons_line)) {
			kwcons_endline();
			kwcons_broken = true;
		}
		break;
	}
}

static void
kwcons_outwakeup(struct tty *tp)
{
	u_char buf[128];
	size_t len;

	while ((len = ttydisc_getc(tp, buf, sizeof(buf))) != 0)
		kwcons_put(buf, len);
}

/* Take a new host terminal size; called with the tty locked. */
static void
kwcons_winsize(void)
{
	struct winsize ws;
	uint32_t size;

	size = wasm_driver_console_size();
	if (size == kwcons_size || (size & 0xffff) == 0 || (size >> 16) == 0)
		return;
	kwcons_size = size;
	memset(&ws, 0, sizeof(ws));
	ws.ws_row = size >> 16;
	ws.ws_col = size & 0xffff;
	tty_set_winsize(kwcons_tp, &ws);
}

static void
kwcons_timeout(void *arg __unused)
{
	int c;

	tty_lock(kwcons_tp);
	kwcons_winsize();
	/* A grabbed console's input is the kernel prompt's (cngetc). */
	if (kwcons_grabbed == 0) {
		while ((c = kwcons_cngetc(NULL)) != -1)
			ttydisc_rint(kwcons_tp, c, 0);
		ttydisc_rint_done(kwcons_tp);
	}
	tty_unlock(kwcons_tp);
	callout_reset(&kwcons_callout, kwcons_polltime, kwcons_timeout, NULL);
}

static void
kwcons_drvinit(void *arg __unused)
{
	if (kwcons_consdev.cn_pri == CN_DEAD ||
	    kwcons_consdev.cn_name[0] == '\0')
		return;
	kwcons_tp = tty_alloc(&kwcons_ttydevsw, NULL);
	tty_init_console(kwcons_tp, 0);
	tty_makedev(kwcons_tp, NULL, "%s", "kwcons");
	kwcons_polltime = MAX(hz / KWCONS_POLL_HZ, 1);
	callout_init(&kwcons_callout, 1);
	callout_reset(&kwcons_callout, kwcons_polltime, kwcons_timeout, NULL);
}
SYSINIT(kwcons, SI_SUB_CONFIGURE, SI_ORDER_MIDDLE, kwcons_drvinit, NULL);
