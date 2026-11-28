/*-------------------------------------------------------------------------
 * wait_event_timing.h
 *	  Internals of the backend-local wait event timing buffer
 *
 * Only wait_event.c and tests need this; consumers use the API in
 * utils/wait_event.h.
 *
 * Copyright (c) 2026, PostgreSQL Global Development Group
 *
 * src/include/utils/wait_event_timing.h
 * ----------
 */
#ifndef WAIT_EVENT_TIMING_H
#define WAIT_EVENT_TIMING_H

#include "portability/instr_time.h"
#include "utils/wait_event.h"

struct WaitEventLocalBuffer
{
	instr_time	wait_start;			/* zero when no wait is in flight */
	uint32		current_event;		/* wait_event_info of the in-flight wait */
	uint32		current_context;	/* context captured at wait start */
	uint32		context;			/* consumer-set tag for upcoming waits */

	int64		last_drain_ns;		/* time of the last drain */
	int64		drain_interval_ns;	/* time-based drain trigger */

	int			capacity;			/* allocated slots in records[] */
	int			high_water;			/* count at which a drain is requested */
	int			count;				/* completed records currently buffered */
	uint64		dropped_count;		/* records dropped while full */
	uint64		dropped_ns;			/* total duration of the dropped waits */
	bool		draining;			/* a consumer callback is running */

	WaitEventRecord records[FLEXIBLE_ARRAY_MEMBER];
};

/*
 * Set when buffered records should be drained at the next safe point.  Nothing
 * in core outside wait_event.c needs this: the interrupt-processing hubs reach
 * the drain through pgstat_drain_wait_events_if_pending().  It lives here, with
 * the buffer internals, rather than in the public wait_event.h.
 */
extern PGDLLIMPORT bool WaitEventDrainPending;

#endif							/* WAIT_EVENT_TIMING_H */
