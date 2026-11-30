/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Copyright (c) 2026 Stanislav Sedov <stas@deglitch.com>
 *
 * atomic(9) for WebAssembly, on the compiler's __atomic builtins. With
 * shared memory (SMP) these become wasm atomic instructions; without it
 * they are plain loads and stores, which is correct on one CPU.
 */

#ifndef _MACHINE_ATOMIC_H_
#define	_MACHINE_ATOMIC_H_

#include <sys/atomic_common.h>

#define	mb()	__atomic_thread_fence(__ATOMIC_SEQ_CST)
#define	rmb()	__atomic_thread_fence(__ATOMIC_ACQUIRE)
#define	wmb()	__atomic_thread_fence(__ATOMIC_RELEASE)

#define	__WA_RLX	__ATOMIC_RELAXED
#define	__WA_ACQ	__ATOMIC_ACQUIRE
#define	__WA_REL	__ATOMIC_RELEASE

/* Read-modify-write operations: add, subtract, set, clear. */
#define	__WA_OP(name, t, bi, arg, sfx, mo)				\
static __inline void							\
atomic_##name##sfx##_##t(volatile uint##t##_t *p, uint##t##_t v)	\
{									\
	(void)bi(p, arg, mo);						\
}

#define	__WA_OPS(t)							\
__WA_OP(add, t, __atomic_fetch_add, v, , __WA_RLX)			\
__WA_OP(add, t, __atomic_fetch_add, v, _acq, __WA_ACQ)			\
__WA_OP(add, t, __atomic_fetch_add, v, _rel, __WA_REL)			\
__WA_OP(subtract, t, __atomic_fetch_sub, v, , __WA_RLX)		\
__WA_OP(subtract, t, __atomic_fetch_sub, v, _acq, __WA_ACQ)		\
__WA_OP(subtract, t, __atomic_fetch_sub, v, _rel, __WA_REL)		\
__WA_OP(set, t, __atomic_fetch_or, v, , __WA_RLX)			\
__WA_OP(set, t, __atomic_fetch_or, v, _acq, __WA_ACQ)			\
__WA_OP(set, t, __atomic_fetch_or, v, _rel, __WA_REL)			\
__WA_OP(clear, t, __atomic_fetch_and, ~v, , __WA_RLX)			\
__WA_OP(clear, t, __atomic_fetch_and, ~v, _acq, __WA_ACQ)		\
__WA_OP(clear, t, __atomic_fetch_and, ~v, _rel, __WA_REL)		\
									\
static __inline int							\
atomic_fcmpset_##t(volatile uint##t##_t *p, uint##t##_t *cmpval,	\
    uint##t##_t newval)							\
{									\
	return (__atomic_compare_exchange_n(p, cmpval, newval, 0,	\
	    __ATOMIC_RELAXED, __ATOMIC_RELAXED));			\
}									\
static __inline int							\
atomic_fcmpset_acq_##t(volatile uint##t##_t *p, uint##t##_t *cmpval,	\
    uint##t##_t newval)							\
{									\
	return (__atomic_compare_exchange_n(p, cmpval, newval, 0,	\
	    __ATOMIC_ACQUIRE, __ATOMIC_ACQUIRE));			\
}									\
static __inline int							\
atomic_fcmpset_rel_##t(volatile uint##t##_t *p, uint##t##_t *cmpval,	\
    uint##t##_t newval)							\
{									\
	return (__atomic_compare_exchange_n(p, cmpval, newval, 0,	\
	    __ATOMIC_RELEASE, __ATOMIC_RELAXED));			\
}									\
static __inline int							\
atomic_cmpset_##t(volatile uint##t##_t *p, uint##t##_t cmpval,		\
    uint##t##_t newval)							\
{									\
	return (__atomic_compare_exchange_n(p, &cmpval, newval, 0,	\
	    __ATOMIC_RELAXED, __ATOMIC_RELAXED));			\
}									\
static __inline int							\
atomic_cmpset_acq_##t(volatile uint##t##_t *p, uint##t##_t cmpval,	\
    uint##t##_t newval)							\
{									\
	return (__atomic_compare_exchange_n(p, &cmpval, newval, 0,	\
	    __ATOMIC_ACQUIRE, __ATOMIC_ACQUIRE));			\
}									\
static __inline int							\
atomic_cmpset_rel_##t(volatile uint##t##_t *p, uint##t##_t cmpval,	\
    uint##t##_t newval)							\
{									\
	return (__atomic_compare_exchange_n(p, &cmpval, newval, 0,	\
	    __ATOMIC_RELEASE, __ATOMIC_RELAXED));			\
}									\
static __inline uint##t##_t						\
atomic_fetchadd_##t(volatile uint##t##_t *p, uint##t##_t v)		\
{									\
	return (__atomic_fetch_add(p, v, __ATOMIC_RELAXED));		\
}									\
static __inline uint##t##_t						\
atomic_swap_##t(volatile uint##t##_t *p, uint##t##_t v)			\
{									\
	return (__atomic_exchange_n(p, v, __ATOMIC_RELAXED));		\
}									\
static __inline uint##t##_t						\
atomic_readandclear_##t(volatile uint##t##_t *p)			\
{									\
	return (__atomic_exchange_n(p, 0, __ATOMIC_RELAXED));		\
}									\
static __inline uint##t##_t						\
atomic_load_acq_##t(const volatile uint##t##_t *p)			\
{									\
	return (__atomic_load_n(p, __ATOMIC_ACQUIRE));			\
}									\
static __inline void							\
atomic_store_rel_##t(volatile uint##t##_t *p, uint##t##_t v)		\
{									\
	__atomic_store_n(p, v, __ATOMIC_RELEASE);			\
}									\
static __inline int							\
atomic_testandset_##t(volatile uint##t##_t *p, u_int bit)		\
{									\
	uint##t##_t m = (uint##t##_t)1 << (bit & (t - 1));		\
	return ((__atomic_fetch_or(p, m, __ATOMIC_RELAXED) & m) != 0);	\
}									\
static __inline int							\
atomic_testandset_acq_##t(volatile uint##t##_t *p, u_int bit)		\
{									\
	uint##t##_t m = (uint##t##_t)1 << (bit & (t - 1));		\
	return ((__atomic_fetch_or(p, m, __ATOMIC_ACQUIRE) & m) != 0);	\
}									\
static __inline int							\
atomic_testandclear_##t(volatile uint##t##_t *p, u_int bit)		\
{									\
	uint##t##_t m = (uint##t##_t)1 << (bit & (t - 1));		\
	return ((__atomic_fetch_and(p, ~m, __ATOMIC_RELAXED) & m) != 0); \
}									\
static __inline int							\
atomic_testandclear_acq_##t(volatile uint##t##_t *p, u_int bit)		\
{									\
	uint##t##_t m = (uint##t##_t)1 << (bit & (t - 1));		\
	return ((__atomic_fetch_and(p, ~m, __ATOMIC_ACQUIRE) & m) != 0); \
}

__WA_OPS(8)
__WA_OPS(16)
__WA_OPS(32)
__WA_OPS(64)

#undef __WA_OP
#undef __WA_OPS

/* Type-name aliases. */
#define	atomic_add_char		atomic_add_8
#define	atomic_add_acq_char	atomic_add_acq_8
#define	atomic_add_rel_char	atomic_add_rel_8
#define	atomic_subtract_char	atomic_subtract_8
#define	atomic_subtract_acq_char atomic_subtract_acq_8
#define	atomic_subtract_rel_char atomic_subtract_rel_8
#define	atomic_set_char		atomic_set_8
#define	atomic_set_acq_char	atomic_set_acq_8
#define	atomic_set_rel_char	atomic_set_rel_8
#define	atomic_clear_char	atomic_clear_8
#define	atomic_clear_acq_char	atomic_clear_acq_8
#define	atomic_clear_rel_char	atomic_clear_rel_8
#define	atomic_cmpset_char	atomic_cmpset_8
#define	atomic_cmpset_acq_char	atomic_cmpset_acq_8
#define	atomic_cmpset_rel_char	atomic_cmpset_rel_8
#define	atomic_fcmpset_char	atomic_fcmpset_8
#define	atomic_fcmpset_acq_char	atomic_fcmpset_acq_8
#define	atomic_fcmpset_rel_char	atomic_fcmpset_rel_8
#define	atomic_fetchadd_char	atomic_fetchadd_8
#define	atomic_swap_char	atomic_swap_8
#define	atomic_readandclear_char atomic_readandclear_8
#define	atomic_load_acq_char	atomic_load_acq_8
#define	atomic_store_rel_char	atomic_store_rel_8
#define	atomic_testandset_char	atomic_testandset_8
#define	atomic_testandclear_char atomic_testandclear_8
#define	atomic_testandset_acq_char	atomic_testandset_acq_8
#define	atomic_testandclear_acq_char	atomic_testandclear_acq_8

#define	atomic_add_short	atomic_add_16
#define	atomic_add_acq_short	atomic_add_acq_16
#define	atomic_add_rel_short	atomic_add_rel_16
#define	atomic_subtract_short	atomic_subtract_16
#define	atomic_subtract_acq_short atomic_subtract_acq_16
#define	atomic_subtract_rel_short atomic_subtract_rel_16
#define	atomic_set_short	atomic_set_16
#define	atomic_set_acq_short	atomic_set_acq_16
#define	atomic_set_rel_short	atomic_set_rel_16
#define	atomic_clear_short	atomic_clear_16
#define	atomic_clear_acq_short	atomic_clear_acq_16
#define	atomic_clear_rel_short	atomic_clear_rel_16
#define	atomic_cmpset_short	atomic_cmpset_16
#define	atomic_cmpset_acq_short	atomic_cmpset_acq_16
#define	atomic_cmpset_rel_short	atomic_cmpset_rel_16
#define	atomic_fcmpset_short	atomic_fcmpset_16
#define	atomic_fcmpset_acq_short atomic_fcmpset_acq_16
#define	atomic_fcmpset_rel_short atomic_fcmpset_rel_16
#define	atomic_fetchadd_short	atomic_fetchadd_16
#define	atomic_swap_short	atomic_swap_16
#define	atomic_readandclear_short atomic_readandclear_16
#define	atomic_load_acq_short	atomic_load_acq_16
#define	atomic_store_rel_short	atomic_store_rel_16
#define	atomic_testandset_short	atomic_testandset_16
#define	atomic_testandclear_short atomic_testandclear_16
#define	atomic_testandset_acq_short	atomic_testandset_acq_16
#define	atomic_testandclear_acq_short	atomic_testandclear_acq_16

#define	atomic_add_int		atomic_add_32
#define	atomic_add_acq_int	atomic_add_acq_32
#define	atomic_add_rel_int	atomic_add_rel_32
#define	atomic_subtract_int	atomic_subtract_32
#define	atomic_subtract_acq_int	atomic_subtract_acq_32
#define	atomic_subtract_rel_int	atomic_subtract_rel_32
#define	atomic_set_int		atomic_set_32
#define	atomic_set_acq_int	atomic_set_acq_32
#define	atomic_set_rel_int	atomic_set_rel_32
#define	atomic_clear_int	atomic_clear_32
#define	atomic_clear_acq_int	atomic_clear_acq_32
#define	atomic_clear_rel_int	atomic_clear_rel_32
#define	atomic_cmpset_int	atomic_cmpset_32
#define	atomic_cmpset_acq_int	atomic_cmpset_acq_32
#define	atomic_cmpset_rel_int	atomic_cmpset_rel_32
#define	atomic_fcmpset_int	atomic_fcmpset_32
#define	atomic_fcmpset_acq_int	atomic_fcmpset_acq_32
#define	atomic_fcmpset_rel_int	atomic_fcmpset_rel_32
#define	atomic_fetchadd_int	atomic_fetchadd_32
#define	atomic_swap_int		atomic_swap_32
#define	atomic_readandclear_int	atomic_readandclear_32
#define	atomic_load_acq_int	atomic_load_acq_32
#define	atomic_store_rel_int	atomic_store_rel_32
#define	atomic_testandset_int	atomic_testandset_32
#define	atomic_testandset_acq_int atomic_testandset_acq_32
#define	atomic_testandclear_int	atomic_testandclear_32
#define	atomic_testandclear_acq_int	atomic_testandclear_acq_32

#define	atomic_add_long		atomic_add_64
#define	atomic_add_acq_long	atomic_add_acq_64
#define	atomic_add_rel_long	atomic_add_rel_64
#define	atomic_subtract_long	atomic_subtract_64
#define	atomic_subtract_acq_long atomic_subtract_acq_64
#define	atomic_subtract_rel_long atomic_subtract_rel_64
#define	atomic_set_long		atomic_set_64
#define	atomic_set_acq_long	atomic_set_acq_64
#define	atomic_set_rel_long	atomic_set_rel_64
#define	atomic_clear_long	atomic_clear_64
#define	atomic_clear_acq_long	atomic_clear_acq_64
#define	atomic_clear_rel_long	atomic_clear_rel_64
#define	atomic_cmpset_long	atomic_cmpset_64
#define	atomic_cmpset_acq_long	atomic_cmpset_acq_64
#define	atomic_cmpset_rel_long	atomic_cmpset_rel_64
#define	atomic_fcmpset_long	atomic_fcmpset_64
#define	atomic_fcmpset_acq_long	atomic_fcmpset_acq_64
#define	atomic_fcmpset_rel_long	atomic_fcmpset_rel_64
#define	atomic_fetchadd_long	atomic_fetchadd_64
#define	atomic_swap_long	atomic_swap_64
#define	atomic_readandclear_long atomic_readandclear_64
#define	atomic_load_acq_long	atomic_load_acq_64
#define	atomic_store_rel_long	atomic_store_rel_64
#define	atomic_testandset_long	atomic_testandset_64
#define	atomic_testandset_acq_long atomic_testandset_acq_64
#define	atomic_testandclear_long atomic_testandclear_64
#define	atomic_testandclear_acq_long	atomic_testandclear_acq_64

/* Pointers are 64 bits (wasm64, LP64). */
#define	atomic_add_ptr		atomic_add_64
#define	atomic_add_acq_ptr	atomic_add_acq_64
#define	atomic_add_rel_ptr	atomic_add_rel_64
#define	atomic_subtract_ptr	atomic_subtract_64
#define	atomic_subtract_acq_ptr	atomic_subtract_acq_64
#define	atomic_subtract_rel_ptr	atomic_subtract_rel_64
#define	atomic_set_ptr		atomic_set_64
#define	atomic_set_acq_ptr	atomic_set_acq_64
#define	atomic_set_rel_ptr	atomic_set_rel_64
#define	atomic_clear_ptr	atomic_clear_64
#define	atomic_clear_acq_ptr	atomic_clear_acq_64
#define	atomic_clear_rel_ptr	atomic_clear_rel_64
#define	atomic_cmpset_ptr	atomic_cmpset_64
#define	atomic_cmpset_acq_ptr	atomic_cmpset_acq_64
#define	atomic_cmpset_rel_ptr	atomic_cmpset_rel_64
#define	atomic_fcmpset_ptr	atomic_fcmpset_64
#define	atomic_fcmpset_acq_ptr	atomic_fcmpset_acq_64
#define	atomic_fcmpset_rel_ptr	atomic_fcmpset_rel_64
#define	atomic_fetchadd_ptr	atomic_fetchadd_64
#define	atomic_swap_ptr		atomic_swap_64
#define	atomic_readandclear_ptr	atomic_readandclear_64
#define	atomic_load_acq_ptr	atomic_load_acq_64
#define	atomic_store_rel_ptr	atomic_store_rel_64
#define	atomic_testandset_ptr	atomic_testandset_64
#define	atomic_testandclear_ptr	atomic_testandclear_64
#define	atomic_testandset_acq_ptr	atomic_testandset_acq_64
#define	atomic_testandclear_acq_ptr	atomic_testandclear_acq_64

static __inline void
atomic_thread_fence_acq(void)
{
	__atomic_thread_fence(__ATOMIC_ACQUIRE);
}

static __inline void
atomic_thread_fence_rel(void)
{
	__atomic_thread_fence(__ATOMIC_RELEASE);
}

static __inline void
atomic_thread_fence_acq_rel(void)
{
	__atomic_thread_fence(__ATOMIC_ACQ_REL);
}

static __inline void
atomic_thread_fence_seq_cst(void)
{
	__atomic_thread_fence(__ATOMIC_SEQ_CST);
}

#endif /* _MACHINE_ATOMIC_H_ */
