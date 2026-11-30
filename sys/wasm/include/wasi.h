/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * From unkernel (arch/wasm/include/asm/wasi.h), adapted to FreeBSD.
 *
 * WASI preview 1 (module "wasi_snapshot_preview1") imports used by the kernel.
 *
 * The preview 1 ABI is the wasm32 one: every pointer and size argument is a
 * uint32_t offset into linear memory and structs use the wasm32 layout, also in
 * the wasm64 build. Pass pointers through wasi_ptr(), which stops the kernel
 * if an address does not fit (only possible with a memory64 kernel and more
 * than 4 GiB of RAM). Buffers that may live anywhere in RAM go through the
 * bounce buffer in arch/wasm/kernel/wasi.c instead; fixed-size arguments use
 * static storage in the kernel image, which is always below 4 GiB.
 */

#ifndef _MACHINE_WASI_H_
#define _MACHINE_WASI_H_

#include <sys/types.h>

#define __wasi_import(name) \
	__attribute__((import_module("wasi_snapshot_preview1"), import_name(#name)))

/* errno */
#define WASI_ESUCCESS		0
#define WASI_EAGAIN		6
#define WASI_EBADF		8
#define WASI_EINVAL		28
#define WASI_ENOENT		44

/* clockid */
#define WASI_CLOCK_REALTIME	0
#define WASI_CLOCK_MONOTONIC	1

/* eventtype (subscription tag / event type) */
#define WASI_EVENTTYPE_CLOCK	0
#define WASI_EVENTTYPE_FD_READ	1
#define WASI_EVENTTYPE_FD_WRITE	2

/* eventrwflags */
#define WASI_EVENT_FD_READWRITE_HANGUP	1

/* preopentype */
#define WASI_PREOPENTYPE_DIR	0

/* filetype */
#define WASI_FILETYPE_REGULAR_FILE	4

/* lookupflags */
#define WASI_LOOKUP_SYMLINK_FOLLOW	1

/* rights */
#define WASI_RIGHT_FD_READ		(1ULL << 1)
#define WASI_RIGHT_FD_FILESTAT_GET	(1ULL << 21)

struct wasi_iovec {
	uint32_t buf;
	uint32_t buf_len;
};

struct wasi_subscription {
	uint64_t userdata;
	uint8_t tag;				/* WASI_EVENTTYPE_* */
	union {
		struct {
			uint32_t id;		/* clockid */
			uint64_t timeout;	/* ns */
			uint64_t precision;	/* ns */
			uint16_t flags;	/* bit 0: timeout is absolute */
		} clock;
		struct {
			uint32_t fd;
		} fd_readwrite;
	} u;
};

struct wasi_event {
	uint64_t userdata;
	uint16_t error;
	uint8_t type;
	struct {
		uint64_t nbytes;
		uint16_t flags;		/* WASI_EVENT_FD_READWRITE_* */
	} fd_readwrite;
};

struct wasi_prestat {
	uint8_t tag;				/* WASI_PREOPENTYPE_* */
	uint32_t dir_name_len;
};

struct wasi_filestat {
	uint64_t dev;
	uint64_t ino;
	uint8_t filetype;
	uint64_t nlink;
	uint64_t size;
	uint64_t atim;
	uint64_t mtim;
	uint64_t ctim;
};

_Static_assert(sizeof(struct wasi_iovec) == 8, "wasm32 layout");
_Static_assert(sizeof(struct wasi_subscription) == 48, "wasm32 layout");
_Static_assert(__offsetof(struct wasi_subscription, u.clock.timeout) == 24, "wasm32 layout");
_Static_assert(__offsetof(struct wasi_subscription, u.clock.flags) == 40, "wasm32 layout");
_Static_assert(sizeof(struct wasi_event) == 32, "wasm32 layout");
_Static_assert(__offsetof(struct wasi_event, fd_readwrite.flags) == 24, "wasm32 layout");
_Static_assert(sizeof(struct wasi_prestat) == 8, "wasm32 layout");
_Static_assert(sizeof(struct wasi_filestat) == 64, "wasm32 layout");
_Static_assert(__offsetof(struct wasi_filestat, size) == 32, "wasm32 layout");

int wasi_args_sizes_get(uint32_t argc, uint32_t argv_buf_size) __wasi_import(args_sizes_get);
int wasi_args_get(uint32_t argv, uint32_t argv_buf) __wasi_import(args_get);
int wasi_clock_time_get(uint32_t id, uint64_t precision, uint32_t time) __wasi_import(clock_time_get);
int wasi_random_get(uint32_t buf, uint32_t buf_len) __wasi_import(random_get);
int wasi_fd_write(uint32_t fd, uint32_t iovs, uint32_t iovs_len, uint32_t nwritten) __wasi_import(fd_write);
int wasi_fd_read(uint32_t fd, uint32_t iovs, uint32_t iovs_len, uint32_t nread) __wasi_import(fd_read);
int wasi_fd_close(uint32_t fd) __wasi_import(fd_close);
int wasi_fd_filestat_get(uint32_t fd, uint32_t buf) __wasi_import(fd_filestat_get);
int wasi_fd_prestat_get(uint32_t fd, uint32_t buf) __wasi_import(fd_prestat_get);
int wasi_fd_prestat_dir_name(uint32_t fd, uint32_t path, uint32_t path_len) __wasi_import(fd_prestat_dir_name);
int wasi_path_open(uint32_t fd, uint32_t dirflags, uint32_t path, uint32_t path_len, uint32_t oflags,
		   uint64_t fs_rights_base, uint64_t fs_rights_inheriting, uint32_t fdflags,
		   uint32_t opened_fd) __wasi_import(path_open);
int wasi_poll_oneoff(uint32_t in, uint32_t out, uint32_t nsubscriptions, uint32_t nevents) __wasi_import(poll_oneoff);
int wasi_sched_yield(void) __wasi_import(sched_yield);
void __dead2 wasi_proc_exit(uint32_t rval) __wasi_import(proc_exit);

void __dead2 wasi_bad_ptr(const void *p);

static __always_inline uint32_t
wasi_ptr(const void *p)
{
	unsigned long addr = (unsigned long)p;

	if (__predict_false(addr > UINT32_MAX))
		wasi_bad_ptr(p);
	return addr;
}

#endif /* _MACHINE_WASI_H_ */
