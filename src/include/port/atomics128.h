/*-------------------------------------------------------------------------
 *
 * atomics128.h
 *	  128-bit atomics, operating on a pair of 64-bit values.
 *
 *	  When the platform provides native 128-bit compare-exchange (see
 *	  PG_HAVE_ATOMIC_U128_SUPPORT in port/atomics.h), the pair is stored in
 *	  a 128-bit atomic and updated by a compare-exchange.  Otherwise the
 *	  pair is protected by a spinlock, the same simulation technique used
 *	  for pg_atomic_uint64 on platforms without native 64-bit atomics.
 *
 *	  The 128-bit atomic type is an implementation detail; the interface
 *	  works on pairs of 64-bit values.
 *
 *	  Besides the one-step pg_atomic_pair128_compare_exchange(), the pair can
 *	  be exchanged in three steps:
 *
 *		pg_atomic_pair128_prepare_compare_exchange(&ptr, &pos);
 *		for (;;)
 *		{
 *			... transform pos into newpos ...
 *
 *			if (pg_atomic_pair128_perform_compare_exchange(&ptr, &pos,
 *														   newpos))
 *				break;
 *		}
 *
 *	  A failed exchange sets pos to the current value, so the loop retries
 *	  without loading the pair again.  A caller that decides not to exchange
 *	  the value after all must call pg_atomic_pair128_cancel_compare_exchange()
 *	  instead.  The split saves a round trip when the pair is protected by a
 *	  spinlock, because the value is loaded and stored under a single
 *	  acquisition of the lock.
 *
 * Portions Copyright (c) 1996-2026, PostgreSQL Global Development Group
 *
 * src/include/port/atomics128.h
 *
 *-------------------------------------------------------------------------
 */
#ifndef ATOMICS128_H
#define ATOMICS128_H

#include "port/atomics.h"

/*
 * A pair of 64-bit values.  .first is the low word and .second the high
 * word, regardless of byte order.
 */
typedef struct pg_pair128
{
	uint64		first;
	uint64		second;
} pg_pair128;

/*
 * Define PG_FORCE_ATOMIC_PAIR128_SIMULATION to use the spinlock simulation
 * even when native 128-bit compare-exchange is available; this is useful
 * for testing the fallback path.
 */
#if defined(PG_HAVE_ATOMIC_U128_SUPPORT) && \
	!defined(PG_FORCE_ATOMIC_PAIR128_SIMULATION)

/*
 * Native 128-bit compare-exchange is available.  The pair is stored in a
 * pg_atomic_uint128, with .first in the low half and .second in the high
 * half.
 */
typedef struct pg_atomic_pair128
{
	pg_atomic_uint128 v;
} pg_atomic_pair128;

/*
 * pg_atomic_pair128_init - initialize atomic variable before concurrent use.
 *
 * No barrier semantics.
 */
static inline void
pg_atomic_pair128_init(pg_atomic_pair128 *ptr, pg_pair128 val)
{
	AssertPointerAlignment(ptr, 16);
	pg_atomic_init_pair128_impl(&ptr->v, val.first, val.second);
}

/*
 * pg_atomic_pair128_read_first - atomically read the first (low) word.
 *
 * No barrier semantics.
 */
static inline uint64
pg_atomic_pair128_read_first(pg_atomic_pair128 *ptr)
{
	AssertPointerAlignment(ptr, 16);
	return pg_atomic_read_u128_low64_impl(&ptr->v);
}

/*
 * pg_atomic_pair128_read_second - atomically read the second (high) word.
 *
 * No barrier semantics.
 */
static inline uint64
pg_atomic_pair128_read_second(pg_atomic_pair128 *ptr)
{
	AssertPointerAlignment(ptr, 16);
	return pg_atomic_read_u128_high64_impl(&ptr->v);
}

/*
 * pg_atomic_pair128_prepare_compare_exchange - load the pair to be compared
 * against, in preparation for pg_atomic_pair128_perform_compare_exchange().
 *
 * The two halves are read separately and need not form a consistent
 * snapshot; the compare-exchange validates the value it is given.
 */
static inline void
pg_atomic_pair128_prepare_compare_exchange(pg_atomic_pair128 *ptr,
										   pg_pair128 *pos)
{
	AssertPointerAlignment(ptr, 16);
	pos->first = pg_atomic_read_u128_low64_impl(&ptr->v);
	pos->second = pg_atomic_read_u128_high64_impl(&ptr->v);
}

/*
 * pg_atomic_pair128_perform_compare_exchange - exchange the pair, comparing
 * against *pos as loaded by pg_atomic_pair128_prepare_compare_exchange().
 *
 * Has the same semantics as pg_atomic_pair128_compare_exchange(): on failure,
 * *pos is set to the current value.
 */
static inline bool
pg_atomic_pair128_perform_compare_exchange(pg_atomic_pair128 *ptr,
										   pg_pair128 *pos, pg_pair128 newpos)
{
	AssertPointerAlignment(ptr, 16);
	return pg_atomic_compare_exchange_pair128_impl(&ptr->v, &pos->first,
												   &pos->second, newpos.first,
												   newpos.second);
}

/*
 * pg_atomic_pair128_cancel_compare_exchange - give up on a pair loaded by
 * pg_atomic_pair128_prepare_compare_exchange().
 *
 * There is nothing to undo when the exchange is native.
 */
static inline void
pg_atomic_pair128_cancel_compare_exchange(pg_atomic_pair128 *ptr)
{
}

/*
 * pg_atomic_pair128_compare_exchange - compare and exchange the pair.
 *
 * Has the same semantics as pg_atomic_compare_exchange_u64().  On failure,
 * *expected is set to the current value.  This is the one-step form of the
 * sequence above, which with native compare-exchange is the same operation.
 */
static inline bool
pg_atomic_pair128_compare_exchange(pg_atomic_pair128 *ptr,
								   pg_pair128 *expected, pg_pair128 newval)
{
	return pg_atomic_pair128_perform_compare_exchange(ptr, expected, newval);
}

#else							/* !native 128-bit compare-exchange */

/*
 * No native 128-bit compare-exchange; simulate it with a spinlock, the same
 * way fallback.h simulates missing 64-bit atomics.  The non-inline parts
 * live in backend/port/atomics.c.
 */
#define PG_HAVE_ATOMIC_PAIR128_SIMULATION

typedef struct pg_atomic_pair128
{
	int			sema;
	volatile uint64 first;
	volatile uint64 second;
} pg_atomic_pair128;

extern void pg_atomic_pair128_init_impl(pg_atomic_pair128 *ptr, pg_pair128 val);

extern void pg_atomic_pair128_prepare_compare_exchange_impl(pg_atomic_pair128 *ptr,
															pg_pair128 *pos);

extern bool pg_atomic_pair128_perform_compare_exchange_impl(pg_atomic_pair128 *ptr,
															pg_pair128 newpos);

extern void pg_atomic_pair128_cancel_compare_exchange_impl(pg_atomic_pair128 *ptr);

extern pg_pair128 pg_atomic_pair128_read_impl(pg_atomic_pair128 *ptr);

static inline void
pg_atomic_pair128_init(pg_atomic_pair128 *ptr, pg_pair128 val)
{
	pg_atomic_pair128_init_impl(ptr, val);
}

static inline uint64
pg_atomic_pair128_read_first(pg_atomic_pair128 *ptr)
{
	return pg_atomic_pair128_read_impl(ptr).first;
}

static inline uint64
pg_atomic_pair128_read_second(pg_atomic_pair128 *ptr)
{
	return pg_atomic_pair128_read_impl(ptr).second;
}

/*
 * pg_atomic_pair128_prepare_compare_exchange - load the pair to be compared
 * against, and take the spinlock protecting it.
 *
 * The lock is held until pg_atomic_pair128_perform_compare_exchange() or
 * pg_atomic_pair128_cancel_compare_exchange() is called, so the caller must
 * not block or call anything else on the pair in between.
 */
static inline void
pg_atomic_pair128_prepare_compare_exchange(pg_atomic_pair128 *ptr,
										   pg_pair128 *pos)
{
	pg_atomic_pair128_prepare_compare_exchange_impl(ptr, pos);
}

/*
 * pg_atomic_pair128_perform_compare_exchange - store the pair and release the
 * spinlock taken by pg_atomic_pair128_prepare_compare_exchange().
 *
 * The pair cannot have changed meanwhile, so the exchange always succeeds.
 */
static inline bool
pg_atomic_pair128_perform_compare_exchange(pg_atomic_pair128 *ptr,
										   pg_pair128 *pos, pg_pair128 newpos)
{
	return pg_atomic_pair128_perform_compare_exchange_impl(ptr, newpos);
}

/*
 * pg_atomic_pair128_cancel_compare_exchange - release the spinlock taken by
 * pg_atomic_pair128_prepare_compare_exchange() without exchanging anything.
 */
static inline void
pg_atomic_pair128_cancel_compare_exchange(pg_atomic_pair128 *ptr)
{
	pg_atomic_pair128_cancel_compare_exchange_impl(ptr);
}

/*
 * pg_atomic_pair128_compare_exchange - compare and exchange the pair.
 *
 * Has the same semantics as pg_atomic_compare_exchange_u64().  On failure,
 * *expected is set to the current value.  This is the one-step form of the
 * sequence above.
 */
static inline bool
pg_atomic_pair128_compare_exchange(pg_atomic_pair128 *ptr,
								   pg_pair128 *expected, pg_pair128 newval)
{
	pg_pair128	current;
	bool		ret;

	pg_atomic_pair128_prepare_compare_exchange(ptr, &current);

	ret = current.first == expected->first &&
		current.second == expected->second;
	if (ret)
		ret = pg_atomic_pair128_perform_compare_exchange(ptr, &current,
														 newval);
	else
		pg_atomic_pair128_cancel_compare_exchange(ptr);

	*expected = current;
	return ret;
}

#endif							/* native 128-bit compare-exchange */

#endif							/* ATOMICS128_H */
