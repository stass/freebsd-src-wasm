/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * From unkernel (arch/wasm/kernel/wasi.c), adapted to FreeBSD.
 *
 * Host services through WASI preview 1: clocks, the console (fds 0-2), idle
 * and yield (poll_oneoff, sched_yield), exit (proc_exit), the command line
 * (the program arguments) and the initrd (a file in a preopened directory).
 *
 * The kernel runs nothing else while a host call is in progress (a
 * suspended call only lets the host event loop run), so the static
 * argument buffers below are never used by two calls at once. They are in
 * the kernel image, below 4 GiB, as the wasm32 ABI of preview 1 requires;
 * data that may be anywhere in memory goes through the bounce buffer.
 */

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/errno.h>

#include <machine/md_var.h>
#include <machine/wasi.h>
#include <machine/wasm.h>

#define	WASI_EXIT_PANIC		253

/* Subscription userdata, and the bits wasi_poll() returns. */
#define	WASI_POLL_CLOCK		0x1
#define	WASI_POLL_STDIN		0x2

static uint8_t wasi_bounce[512];
static struct wasi_iovec wasi_iov;
static uint32_t wasi_nbytes;
static uint64_t wasi_time;
static struct wasi_subscription wasi_subs[2];
static struct wasi_event wasi_events[2];
static uint32_t wasi_nevents;

/* stdin is closed, at end of file or not pollable: stop polling it. */
static bool wasi_stdin_gone;

/*
 * A poll reported stdin readable and nothing has read it since, so one
 * fd_read will not block. Some hosts (uvwasi in node:wasi) answer a
 * zero-timeout poll_oneoff with the clock event alone, without looking at
 * ready descriptors, so probing again before the read would never see the
 * input the idle poll just reported.
 */
static bool wasi_stdin_readable;

void
wasi_bad_ptr(const void *p)
{
	panic("wasi: argument at %p is above 4 GiB", p);
}

static bool
wasi_low(const void *p, size_t len)
{
	return ((uintptr_t)p + len <= (uintptr_t)UINT32_MAX + 1);
}

static uint64_t
wasi_clock(uint32_t id)
{
	if (wasi_clock_time_get(id, 1, wasi_ptr(&wasi_time)) != 0)
		return (0);
	return (wasi_time);
}

uint64_t
wasm_monotonic_ns(void)
{
	return (wasi_clock(WASI_CLOCK_MONOTONIC));
}

uint64_t
wasm_realtime_ns(void)
{
	return (wasi_clock(WASI_CLOCK_REALTIME));
}

int
wasm_random(void *buf, size_t len)
{
	if (len > UINT32_MAX || wasi_random_get(wasi_ptr(buf), len) != 0)
		return (EIO);
	return (0);
}

void
wasm_halt(int code)
{
	wasi_proc_exit(code);
}

ssize_t
wasm_write(int fd, const void *buf, size_t count)
{
	size_t done, n;
	const uint8_t *p;

	for (done = 0; done < count; done += wasi_nbytes) {
		p = (const uint8_t *)buf + done;
		n = count - done;
		if (!wasi_low(p, n)) {
			n = MIN(n, sizeof(wasi_bounce));
			memcpy(wasi_bounce, p, n);
			p = wasi_bounce;
		}
		wasi_iov.buf = wasi_ptr(p);
		wasi_iov.buf_len = n;
		if (wasi_fd_write(fd, wasi_ptr(&wasi_iov), 1,
		    wasi_ptr(&wasi_nbytes)) != 0)
			return (done != 0 ? (ssize_t)done : -1);
		if (wasi_nbytes == 0 || wasi_nbytes > n)
			break;
	}
	return (done);
}

void
wasm_panic(const char *msg)
{
	wasm_write(2, msg, strlen(msg));
	wasm_write(2, "\n", 1);
	wasi_proc_exit(WASI_EXIT_PANIC);
}

/*
 * poll_oneoff on the first n entries of wasi_subs (stdin and/or a clock,
 * tagged with WASI_POLL_* in userdata). Returns the WASI_POLL_* bits that
 * fired. A host may also return no event at all (a spurious wakeup).
 */
static u_int
wasi_poll(u_int n)
{
	struct wasi_event *ev;
	u_int fired, i;

	if (wasi_poll_oneoff(wasi_ptr(wasi_subs), wasi_ptr(wasi_events), n,
	    wasi_ptr(&wasi_nevents)) != 0) {
		/* E.g. a host that cannot poll stdin: stop asking. */
		for (i = 0; i < n; i++)
			if (wasi_subs[i].userdata == WASI_POLL_STDIN)
				wasi_stdin_gone = true;
		return (0);
	}
	fired = 0;
	for (i = 0; i < MIN(wasi_nevents, nitems(wasi_events)); i++) {
		ev = &wasi_events[i];
		if (ev->userdata == WASI_POLL_STDIN && ev->error != 0) {
			wasi_stdin_gone = true;
			continue;
		}
		fired |= ev->userdata;
	}
	if ((fired & WASI_POLL_STDIN) != 0)
		wasi_stdin_readable = true;
	return (fired);
}

static void
wasi_sub_stdin(struct wasi_subscription *s)
{
	memset(s, 0, sizeof(*s));
	s->userdata = WASI_POLL_STDIN;
	s->tag = WASI_EVENTTYPE_FD_READ;
	s->u.fd_readwrite.fd = 0;
}

static void
wasi_sub_clock(struct wasi_subscription *s, uint64_t timeout_ns)
{
	memset(s, 0, sizeof(*s));
	s->userdata = WASI_POLL_CLOCK;
	s->tag = WASI_EVENTTYPE_CLOCK;
	s->u.clock.id = WASI_CLOCK_MONOTONIC;
	s->u.clock.timeout = timeout_ns;
	s->u.clock.precision = 1;
}

/* Is console input waiting? Never blocks. */
static bool
wasi_stdin_ready(void)
{
	if (wasi_stdin_gone)
		return (false);
	wasi_sub_stdin(&wasi_subs[0]);
	wasi_sub_clock(&wasi_subs[1], 0);
	return ((wasi_poll(2) & WASI_POLL_STDIN) != 0);
}

/*
 * Read console input. Returns the number of bytes read, 0 if none is
 * waiting; never blocks.
 */
size_t
wasm_console_read(void *buf, size_t count)
{
	int err;

	if (wasi_stdin_gone)
		return (0);
	if (!wasi_stdin_readable && !wasi_stdin_ready())
		return (0);
	wasi_stdin_readable = false;
	wasi_iov.buf = wasi_ptr(wasi_bounce);
	wasi_iov.buf_len = MIN(count, sizeof(wasi_bounce));
	err = wasi_fd_read(0, wasi_ptr(&wasi_iov), 1, wasi_ptr(&wasi_nbytes));
	if (err == WASI_EAGAIN)
		return (0);
	if (err != 0 || wasi_nbytes == 0 || wasi_nbytes > wasi_iov.buf_len) {
		/* End of file (or a bad count): stop reading stdin. */
		wasi_stdin_gone = true;
		return (0);
	}
	memcpy(buf, wasi_bounce, wasi_nbytes);
	return (wasi_nbytes);
}

/*
 * Wait for console input or timeout_ns nanoseconds (forever if negative).
 * The host event loop runs meanwhile. Sets WASM_IRQ_CONSOLE when input is
 * waiting.
 */
void
wasm_idle(int64_t timeout_ns)
{
	u_int n;

	n = 0;
	if (!wasi_stdin_gone)
		wasi_sub_stdin(&wasi_subs[n++]);
	if (timeout_ns >= 0)
		wasi_sub_clock(&wasi_subs[n++], timeout_ns);
	else if (n == 0)
		/* Nothing to wait for: poll_oneoff needs a subscription. */
		wasi_sub_clock(&wasi_subs[n++], 60 * (uint64_t)1000000000);

	if ((wasi_poll(n) & WASI_POLL_STDIN) != 0)
		wasm_raise_irq(WASM_IRQ_CONSOLE);
}

/* Let the host event loop run while the kernel is busy. */
void
wasm_yield(void)
{
	wasi_sched_yield();
	/* A host that cannot raise WASM_IRQ_CONSOLE by itself (plain WASI). */
	if (wasi_stdin_ready())
		wasm_raise_irq(WASM_IRQ_CONSOLE);
}

/*
 * The kernel environment (kenv) comes from the program arguments after
 * argv[0]: each is "name=value", or one argument holds several separated
 * by spaces (what the unkernel host passes as its command line).
 */
static char wasi_argv_buf[4096];
static uint32_t wasi_argv[64];
static uint32_t wasi_argc;
static uint32_t wasi_argv_size;

size_t
wasm_cmdline(char *buf, size_t size)
{
	uintptr_t lo, hi, arg;
	size_t len;
	uint32_t i;
	int n;

	lo = (uintptr_t)wasi_argv_buf;
	hi = lo + sizeof(wasi_argv_buf);
	len = 0;
	if (size == 0)
		return (0);
	buf[0] = '\0';
	if (wasi_args_sizes_get(wasi_ptr(&wasi_argc),
	    wasi_ptr(&wasi_argv_size)) != 0)
		return (0);
	if (wasi_argc > nitems(wasi_argv) ||
	    wasi_argv_size > sizeof(wasi_argv_buf)) {
		printf("wasi: command line too long (%u arguments, %u bytes), "
		    "ignored\n", wasi_argc, wasi_argv_size);
		return (0);
	}
	if (wasi_args_get(wasi_ptr(wasi_argv), wasi_ptr(wasi_argv_buf)) != 0)
		return (0);
	for (i = 1; i < wasi_argc && len < size; i++) {
		arg = wasi_argv[i];
		if (arg < lo || arg >= hi)
			continue;
		n = snprintf(buf + len, size - len, "%s%.*s",
		    len != 0 ? " " : "", (int)(hi - arg), (const char *)arg);
		if ((size_t)n >= size - len) {
			/* Never act on a truncated name=value. */
			printf("wasi: command line too long, ignored\n");
			buf[0] = '\0';
			return (0);
		}
		len += n;
	}
	return (len);
}

/*
 * The initrd is the file "initrd" in the first preopened directory (fd 3
 * and up) that has one. The unkernel host preopens "/" with the bundled
 * or given image as "initrd". wasm_initrd_size() opens it and returns its
 * size (0 if there is none); wasm_initrd_read() reads it into memory
 * below 4 GiB that the caller reserved.
 */
static const char wasi_initrd_name[] = "initrd";
static struct wasi_prestat wasi_prestat;
static struct wasi_filestat wasi_filestat;
static uint32_t wasi_initrd_fd;
static bool wasi_initrd_open;

uint64_t
wasm_initrd_size(void)
{
	uint32_t dir;
	int err;

	if (wasi_initrd_open) {
		wasi_fd_close(wasi_initrd_fd);
		wasi_initrd_open = false;
	}
	for (dir = 3; dir < 3 + 64; dir++) {
		err = wasi_fd_prestat_get(dir, wasi_ptr(&wasi_prestat));
		if (err == WASI_EBADF)
			break;
		if (err != 0 || wasi_prestat.tag != WASI_PREOPENTYPE_DIR)
			continue;
		err = wasi_path_open(dir, WASI_LOOKUP_SYMLINK_FOLLOW,
		    wasi_ptr(wasi_initrd_name), strlen(wasi_initrd_name), 0,
		    WASI_RIGHT_FD_READ | WASI_RIGHT_FD_FILESTAT_GET, 0, 0,
		    wasi_ptr(&wasi_initrd_fd));
		if (err == WASI_ENOENT)
			continue;
		if (err != 0)
			continue;
		if (wasi_fd_filestat_get(wasi_initrd_fd,
		    wasi_ptr(&wasi_filestat)) != 0 ||
		    wasi_filestat.filetype != WASI_FILETYPE_REGULAR_FILE) {
			wasi_fd_close(wasi_initrd_fd);
			return (0);
		}
		wasi_initrd_open = true;
		return (wasi_filestat.size);
	}
	return (0);
}

int
wasm_initrd_read(void *buf, uint64_t size)
{
	uint64_t done;

	if (!wasi_initrd_open)
		return (ENOENT);
	for (done = 0; done < size; done += wasi_nbytes) {
		wasi_iov.buf = wasi_ptr((uint8_t *)buf + done);
		wasi_iov.buf_len = MIN(size - done, (uint64_t)1 << 30);
		if (wasi_fd_read(wasi_initrd_fd, wasi_ptr(&wasi_iov), 1,
		    wasi_ptr(&wasi_nbytes)) != 0 || wasi_nbytes == 0 ||
		    wasi_nbytes > wasi_iov.buf_len)
			break;
	}
	wasi_fd_close(wasi_initrd_fd);
	wasi_initrd_open = false;
	return (done == size ? 0 : EIO);
}
