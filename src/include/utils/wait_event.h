/*-------------------------------------------------------------------------
 * wait_event.h
 *	  Definitions related to wait event reporting
 *
 * Copyright (c) 2001-2026, PostgreSQL Global Development Group
 *
 * src/include/utils/wait_event.h
 * ----------
 */
#ifndef WAIT_EVENT_H
#define WAIT_EVENT_H

/* enums for wait events */
#include "utils/wait_event_types.h"

extern const char *pgstat_get_wait_event(uint32 wait_event_info);
extern const char *pgstat_get_wait_event_type(uint32 wait_event_info);
static inline void pgstat_report_wait_start(uint32 wait_event_info);
static inline void pgstat_report_wait_end(void);
extern void pgstat_set_wait_event_storage(uint32 *wait_event_info);
extern void pgstat_reset_wait_event_storage(void);

/*
 * Local wait event timing buffer.
 *
 * A process that wants to know how long its waits took can enable a small,
 * backend-local buffer.  Once it is enabled, pgstat_report_wait_start() and
 * pgstat_report_wait_end() (below) append one fixed-size record per completed
 * wait to that buffer.  Only fixed core code runs inside a wait site: no hook,
 * no allocation, no lock, no error report.  The buffered records are handed to
 * registered consumer callbacks later, at safe points (see
 * pgstat_drain_wait_events()), where a consumer may do anything ordinary
 * backend code may do.
 *
 * The buffer carries one opaque 32-bit context tag, set by the consumer with
 * pgstat_set_wait_event_context() and copied into each record when its wait
 * starts.  Core attaches no meaning to it; it lets a consumer recover state
 * that has changed by the time a batch is drained (for example, whether the
 * wait started inside a transaction).
 */
typedef struct WaitEventRecord
{
	uint32		wait_event_info;	/* full 32-bit wait event code */
	uint32		context;		/* opaque consumer tag, copied at wait start */
	int64		end_ns;			/* monotonic nanoseconds at wait end */
	int64		duration_ns;	/* wait duration, clamped to >= 0 */
} WaitEventRecord;

StaticAssertDecl(sizeof(WaitEventRecord) == 24,
				 "WaitEventRecord must stay 24 bytes");

/*
 * Default buffer capacity, in records.  2048 records are 48 KiB per process
 * that enables timing.  The buffer must absorb every wait that completes
 * between two safe points, and some stretches (a long write loop that holds
 * off interrupts, say) complete well over a thousand waits; 1024 would make
 * overflow, which loses per-event detail, too easy to reach, while the extra
 * 24 KiB is negligible next to other per-backend memory.  Records are written
 * sequentially, so only the part currently in use occupies cache.
 */
#define WAIT_EVENT_BUF_DEFAULT_CAP	2048
#define WAIT_EVENT_BUF_MIN_CAP		16
#define WAIT_EVENT_BUF_MAX_CAP		16384

/* Request a drain once this many records are buffered */
#define WAIT_EVENT_BUF_HIGH_WATER(cap)	(((cap) * 3) / 4)

/*
 * Default time-based drain trigger: request a drain when a wait ends and this
 * long has passed since the last drain.  This bounds how stale the consumer's
 * view of a slow process can get without an extra clock read: the wait-end
 * timestamp is already in hand.  10 ms makes the drain cost (one batch call
 * per consumer) negligible even for a process that waits continuously.
 */
#define WAIT_EVENT_DRAIN_INTERVAL_NS	INT64CONST(10000000)

/*
 * The buffer itself is private to wait_event.c; see utils/wait_event_timing.h
 * for the few places (tests) that need to look inside it.  Everything else
 * only needs to know whether a buffer exists.
 */
typedef struct WaitEventLocalBuffer WaitEventLocalBuffer;

/*
 * The wait event reporting pointer and the buffer pointer live in one struct,
 * so that the compiler can address both of them from one base register.
 * info must stay the first member.
 */
typedef struct WaitEventReportState
{
	uint32	   *info;			/* where wait events are reported */
	WaitEventLocalBuffer *buf;	/* NULL unless timing is enabled here */
} WaitEventReportState;

extern PGDLLIMPORT WaitEventReportState wait_event_report_state;

/* old name kept so existing code and extensions compile unchanged */
#define my_wait_event_info (wait_event_report_state.info)

/*
 * Out-of-line, cold slow paths for the timing-enabled branch of
 * pgstat_report_wait_start() and pgstat_report_wait_end() below.
 *
 * Every backend reaches those two inlines at every wait, but only a process
 * that has enabled local wait event timing ever takes the timing branch.  That
 * branch is hinted unlikely() so the disabled case is laid out as the
 * fall-through; without the hint GCC puts the enabled path there instead, as
 * it treats a pointer compared with NULL as probably non-NULL.  The work
 * lives here, out of line and marked cold, rather than inlined at every wait
 * site, and is reached by a direct call: with timing disabled the inline
 * costs one compare of the buffer pointer against NULL and one conditional
 * branch; with it enabled, that branch, the call and the jump back.  The
 * buffer pointer sits in wait_event_report_state next to the reported-event
 * pointer, so both live in one cache line and, in position-independent code,
 * are addressed from one base register.
 */
extern pg_noinline pg_attribute_cold void pgstat_wait_timing_begin_slow(uint32 wait_event_info);
extern pg_noinline pg_attribute_cold void pgstat_wait_timing_end_slow(void);

/*
 * Drain callback.  Called at a safe point with the records buffered since the
 * previous drain, plus the number and total duration of waits that did not
 * fit in the buffer.  The callback may allocate, take locks, wait and report
 * errors.  The records array is valid only for the duration of the call.
 *
 * Waits of the callback itself are not recorded.  While it waits,
 * pg_stat_activity shows the callback's wait event.  The drain may run in the
 * middle of another wait (when the code that waits calls
 * CHECK_FOR_INTERRUPTS()); when the drain is over, the event of that outer
 * wait is shown again.  The measured duration of the outer wait includes the
 * drain.  All this also holds when the callback starts a subtransaction and
 * rolls it back.
 */
typedef void (*wait_event_drain_callback) (const WaitEventRecord *records,
										   int nrecords,
										   uint64 dropped_count,
										   uint64 dropped_ns,
										   void *arg);

/*
 * Consumer contract:
 *
 * - Drain callbacks are meant for a single consumer per process.  If a
 *   callback throws an error, the batch is NOT delivered to consumers later in
 *   the registry, and it is discarded: core empties the buffer exactly once
 *   per drain and then re-throws the error.  The exception is an error that
 *   does not unwind: a callback that raises FATAL itself, and any error in a
 *   drain that runs during proc_exit() (the final drain, or one started by a
 *   consumer's own exit callback), which errstart() turns into a FATAL.  Then
 *   the buffer is left as it was, still marked as draining, and nothing more
 *   is recorded or delivered in that process.  A consumer's own exit callback
 *   must therefore not assume that the buffer is empty; an attempt to change
 *   the timing setting in that state raises an error.
 *   Several consumers may be registered, but they share each batch's fate.
 *
 * - In a regular backend, an error that escapes a callback ends the session
 *   with FATAL ("protocol synchronization was lost") when the drain was
 *   served while the backend was reading its next command; otherwise it
 *   fails the running statement.  In other processes the process's own error
 *   handling applies: an auxiliary process with an error-recovery loop goes
 *   on, while the startup process and background workers exit, and an exit
 *   of the startup process stops the server.  A consumer should not let
 *   errors escape.
 *
 * - A callback can be called with query-cancel interrupts held off (from
 *   ProcessClientReadInterrupt() while a backend reads its next command)
 *   and, during process exit, with interrupts held off.  A callback that
 *   catches an error and carries on must restore InterruptHoldoffCount,
 *   QueryCancelHoldoffCount and CritSectionCount, which ereport(ERROR)
 *   resets, and must release any LWLock it acquired inside its PG_TRY before
 *   doing so; a callback that does not catch errors needs nothing.
 *
 * - Changing the capacity while timing is enabled delivers the buffered
 *   records and replaces the buffer.  The context tag and any wait in flight
 *   are kept.
 *
 * - Core registers a before_shmem_exit callback, the first time timing is
 *   enabled, that makes a final drain.  Callbacks run in LIFO order, so a
 *   consumer's own before_shmem_exit cleanup registered after that point runs
 *   BEFORE the final drain, which would then deliver into freed consumer
 *   state.  A consumer must therefore either unregister itself in its cleanup
 *   (pgstat_unregister_wait_event_consumer drains first), or register that
 *   cleanup before enabling timing.
 */
#define WAIT_EVENT_MAX_CONSUMERS	8

extern void pgstat_register_wait_event_consumer(wait_event_drain_callback cb, void *arg);
extern void pgstat_unregister_wait_event_consumer(wait_event_drain_callback cb, void *arg);
extern void pgstat_set_wait_event_timing_enabled(bool enabled, int capacity);
extern void pgstat_set_wait_event_drain_interval(int64 interval_ns);
extern void pgstat_drain_wait_events(void);
extern void pgstat_drain_wait_events_if_pending(void);
extern void pgstat_set_wait_event_context(uint32 ctx);
extern void pgstat_report_wait_end_abort(void);
extern void pgstat_wait_event_timing_child_init(void);


/*
 * Wait Events - Extension, InjectionPoint
 *
 * Use InjectionPoint when the server process is waiting in an injection
 * point.  Use Extension for other cases of the server process waiting for
 * some condition defined by an extension module.
 *
 * Extensions can define their own wait events in these categories.  They
 * should call one of these functions with a wait event string.  If the wait
 * event associated to a string is already allocated, it returns the wait
 * event information to use.  If not, it gets one wait event ID allocated from
 * a shared counter, associates the string to the ID in the shared dynamic
 * hash and returns the wait event information.
 *
 * The ID retrieved can be used with pgstat_report_wait_start() or equivalent.
 */
extern uint32 WaitEventExtensionNew(const char *wait_event_name);
extern uint32 WaitEventInjectionPointNew(const char *wait_event_name);

extern char **GetWaitEventCustomNames(uint32 classId, int *nwaitevents);

/* ----------
 * pgstat_report_wait_start() -
 *
 *	Called from places where server process needs to wait.  This is called
 *	to report wait event information.  The wait information is stored
 *	as 4-bytes where first byte represents the wait event class (type of
 *	wait, for different types of wait, refer WaitClass) and the next
 *	3-bytes represent the actual wait event.  Currently 2-bytes are used
 *	for wait event which is sufficient for current usage, 1-byte is
 *	reserved for future usage.
 *
 *	Historically we used to make this reporting conditional on
 *	pgstat_track_activities, but the check for that seems to add more cost
 *	than it saves.
 *
 *	my_wait_event_info initially points to local memory, making it safe to
 *	call this before MyProc has been initialized.
 * ----------
 */
static inline void
pgstat_report_wait_start(uint32 wait_event_info)
{
	/*
	 * Since this is a four-byte field which is always read and written as
	 * four-bytes, updates are atomic.
	 */
	*(volatile uint32 *) my_wait_event_info = wait_event_info;

	/* if timing is enabled here, record the start; see the slow fns above */
	if (unlikely(wait_event_report_state.buf != NULL))
		pgstat_wait_timing_begin_slow(wait_event_info);
}

/* ----------
 * pgstat_report_wait_end() -
 *
 *	Called to report end of a wait.
 * ----------
 */
static inline void
pgstat_report_wait_end(void)
{
	/* see pgstat_report_wait_start() */
	*(volatile uint32 *) my_wait_event_info = 0;

	/*
	 * Clear the reported event first (above), then record the finished wait.
	 * Storing first keeps *my_wait_event_info zero while the cold function
	 * runs and avoids keeping the event pointer live across the call.
	 */
	if (unlikely(wait_event_report_state.buf != NULL))
		pgstat_wait_timing_end_slow();
}


#endif							/* WAIT_EVENT_H */
