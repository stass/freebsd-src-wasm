/*-
 * SPDX-License-Identifier: GPL-2.0-only
 *
 * From unkernel (arch/wasm/kernel/entry.S), adapted to FreeBSD.
 *
 * Every kernel thread runs on a WebAssembly stack of its own, which the
 * host keeps. Switching threads uses JSPI (JavaScript Promise Integration):
 * the suspending import wasm_switch_to parks the current wasm stack and
 * resumes the next thread's, or starts a new one at ret_from_fork.
 *
 * The C stack in linear memory (__stack_pointer) is a global of the
 * instance, not of the wasm stack, so it is saved and restored around the
 * switch here, and set from the thread's kernel stack when a thread starts.
 */

#include "assym.inc"

	.globaltype __stack_pointer, i64

	.functype wasm_switch_to(i64, i64, i32, i32) -> (i64)
	.import_module wasm_switch_to, unkernel
	.import_name wasm_switch_to, wasm_switch_to
	.functype wasm_thread_start(i64, i64) -> ()

	.section .text,"",@

/*
 * struct thread *wasm_arch_switch(prev, next, next_is_new, prev_dead)
 *
 * The host suspends this wasm stack and runs next: it resumes next's
 * suspended stack, or, when next_is_new, calls ret_from_fork(prev, next)
 * on a fresh one. When some thread later switches back to prev, the import
 * returns here with that thread; prev's __stack_pointer was kept in a
 * local of this suspended stack. A prev_dead thread never runs again, and
 * the host drops its stack.
 */
	.globl wasm_arch_switch
	.type wasm_arch_switch,@function
wasm_arch_switch:
	.functype wasm_arch_switch(i64, i64, i32, i32) -> (i64)
	.local i64
	global.get __stack_pointer
	local.set 4
	local.get 0
	local.get 1
	local.get 2
	local.get 3
	call wasm_switch_to
	local.get 4
	global.set __stack_pointer
	end_function

/*
 * ret_from_fork(prev, next): entry point of every new thread, called by
 * the host on a fresh wasm stack (a JSPI "promising" export). The C stack
 * starts just below the thread's trap frame, at the top of its kernel
 * stack. Never returns.
 */
	.globl ret_from_fork
	.type ret_from_fork,@function
ret_from_fork:
	.functype ret_from_fork(i64, i64) -> ()
	local.get 1
	i64.load TD_FRAME
	i64.const -16
	i64.and
	global.set __stack_pointer
	local.get 0
	local.get 1
	call wasm_thread_start
	unreachable
	end_function
