/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Copyright (c) 2026 Stanislav Sedov <stas@deglitch.com>
 *
 * The system console over the host's stdin and stdout (WASI fds 0 and 1),
 * as a console driver and the tty "kwcons". Input is polled by a callout,
 * as riscv's SBI console does; so is the host terminal's size, which the
 * tty reports (TIOCGWINSZ) and announces with SIGWINCH when it changes.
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

/* Ticks between input polls. */
#define	KWCONS_POLL_HZ	50

static tsw_outwakeup_t kwcons_outwakeup;

static struct ttydevsw kwcons_ttydevsw = {
	.tsw_flags	= TF_NOPREFIX,
	.tsw_outwakeup	= kwcons_outwakeup,
};

static struct tty *kwcons_tp;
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

static void
kwcons_cngrab(struct consdev *cp __unused)
{
}

static void
kwcons_cnungrab(struct consdev *cp __unused)
{
}

static int
kwcons_cngetc(struct consdev *cp __unused)
{
	int c;

	if (kwcons_in_pos == kwcons_in_len) {
		kwcons_in_pos = 0;
		kwcons_in_len = wasm_console_read(kwcons_in, sizeof(kwcons_in));
		if (kwcons_in_len == 0)
			return (-1);
	}
	c = kwcons_in[kwcons_in_pos++];
#if defined(KDB)
	kdb_alt_break(c, &kwcons_alt_break_state);
#endif
	return (c);
}

static void
kwcons_cnputc(struct consdev *cp __unused, int c)
{
	char ch = c;

	wasm_write(1, &ch, 1);
}

static void
kwcons_outwakeup(struct tty *tp)
{
	u_char buf[128];
	size_t len;

	while ((len = ttydisc_getc(tp, buf, sizeof(buf))) != 0)
		wasm_write(1, buf, len);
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
	while ((c = kwcons_cngetc(NULL)) != -1)
		ttydisc_rint(kwcons_tp, c, 0);
	ttydisc_rint_done(kwcons_tp);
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
