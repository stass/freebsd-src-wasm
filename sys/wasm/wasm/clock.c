/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Copyright (c) 2026 Stanislav Sedov <stas@deglitch.com>
 *
 * Time on wasm comes from the host's monotonic clock (WASI clock_time_get).
 * The timecounter reads it; the event timer is a one-shot deadline that
 * the kernel checks at its poll points (wasm_poll_irqs()), and that the
 * idle loop sleeps until (wasm_idle()).
 */

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/kernel.h>
#include <sys/timeet.h>
#include <sys/timetc.h>

#include <machine/cpu.h>
#include <machine/wasm.h>

/*
 * The timecounter counts microseconds in 32 bits, so it wraps after about
 * 71 minutes. tc_windup() must run more often than that; it runs at least
 * every WASM_ET_MAX_NS while the host lets the kernel run, and a host
 * that stops the kernel longer (a suspended browser tab, a sleeping
 * machine) loses whole wraps of time. Host clocks are microsecond-coarse,
 * so nothing finer is lost.
 */
#define	WASM_TC_FREQ	1000000ULL
#define	WASM_ET_MAX_NS	1000000000ULL

static u_int
wasm_tc_get_timecount(struct timecounter *tc __unused)
{
	return ((u_int)(wasm_monotonic_ns() / 1000));
}

static struct timecounter wasm_timecounter = {
	.tc_name		= "wasm",
	.tc_get_timecount	= wasm_tc_get_timecount,
	.tc_counter_mask	= ~0u,
	.tc_frequency		= WASM_TC_FREQ,
	.tc_quality		= 1000,
};

static struct eventtimer wasm_et;
/* Monotonic time (ns) at which the event timer fires; 0: stopped. */
static uint64_t wasm_et_deadline;

static int
wasm_et_start(struct eventtimer *et __unused, sbintime_t first,
    sbintime_t period __unused)
{
	if (first == 0)
		return (EINVAL);
	wasm_et_deadline = wasm_monotonic_ns() + sbttons(first);
	return (0);
}

static int
wasm_et_stop(struct eventtimer *et __unused)
{
	wasm_et_deadline = 0;
	return (0);
}

/* Called with interrupts disabled at the poll points. */
void
wasm_clock_poll(void)
{
	if (wasm_et_deadline == 0 || wasm_monotonic_ns() < wasm_et_deadline)
		return;
	wasm_et_deadline = 0;
	if (wasm_et.et_active)
		wasm_et.et_event_cb(&wasm_et, wasm_et.et_arg);
}

int64_t
wasm_clock_timeout(void)
{
	uint64_t now;

	if (wasm_et_deadline == 0)
		return (-1);
	now = wasm_monotonic_ns();
	return (now >= wasm_et_deadline ? 0 : (int64_t)(wasm_et_deadline - now));
}

static uint64_t
wasm_cputicker(void)
{
	return (wasm_monotonic_ns());
}

void
cpu_initclocks(void)
{
	tc_init(&wasm_timecounter);

	wasm_et.et_name = "wasm";
	wasm_et.et_flags = ET_FLAGS_ONESHOT;
	wasm_et.et_quality = 1000;
	wasm_et.et_frequency = 1000000000;
	wasm_et.et_min_period = nstosbt(1000);
	wasm_et.et_max_period = nstosbt(WASM_ET_MAX_NS);
	wasm_et.et_start = wasm_et_start;
	wasm_et.et_stop = wasm_et_stop;
	et_register(&wasm_et);

	set_cputicker(wasm_cputicker, 1000000000, false);

	cpu_initclocks_bsp();
}

void
DELAY(int usec)
{
	uint64_t end;

	if (usec <= 0)
		return;
	end = wasm_monotonic_ns() + (uint64_t)usec * 1000;
	while (wasm_monotonic_ns() < end)
		cpu_spinwait();
}
