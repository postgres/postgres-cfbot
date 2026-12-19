/* ----------
 * wait_event.c
 *	  Wait event reporting infrastructure.
 *
 * Copyright (c) 2001-2026, PostgreSQL Global Development Group
 *
 *
 * IDENTIFICATION
 *	  src/backend/utils/activity/wait_event.c
 *
 * NOTES
 *
 * To make pgstat_report_wait_start() and pgstat_report_wait_end() as
 * lightweight as possible, they do not check if shared memory (MyProc
 * specifically, where the wait event is stored) is already available. Instead
 * we initially set my_wait_event_info to a process local variable, which then
 * is redirected to shared memory using pgstat_set_wait_event_storage(). For
 * the same reason pgstat_track_activities is not checked - the check adds
 * more work than it saves.
 *
 * ----------
 */
#include "postgres.h"

#include <errno.h>

#include "miscadmin.h"
#include "storage/ipc.h"
#include "storage/lmgr.h"
#include "storage/lwlock.h"
#include "storage/shmem.h"
#include "storage/subsystems.h"
#include "utils/memutils.h"
#include "utils/wait_event.h"
#include "utils/wait_event_timing.h"


static const char *pgstat_get_wait_activity(WaitEventActivity w);
static const char *pgstat_get_wait_buffer(WaitEventBuffer w);
static const char *pgstat_get_wait_client(WaitEventClient w);
static const char *pgstat_get_wait_ipc(WaitEventIPC w);
static const char *pgstat_get_wait_timeout(WaitEventTimeout w);
static const char *pgstat_get_wait_io(WaitEventIO w);


static uint32 local_my_wait_event_info;

/*
 * Every wait site loads .info and .buf and then stores to
 * MyProc->wait_event_info.  PGPROC is cache-line aligned, so that store sits
 * at the same offset within a cache line in every PGPROC.  Aligning this
 * object to a cache line puts its loads at the start of a line, away from
 * that offset, so that no PGPROC slot can make them look dependent on the
 * store (4K aliasing).
 */
alignas(PG_CACHE_LINE_SIZE)
WaitEventReportState wait_event_report_state = {&local_my_wait_event_info, NULL};

bool		WaitEventDrainPending = false;

/*
 * Backend-local wait event timing state: the registered consumers, and the
 * settings that decide whether, and how large, the local buffer is.  The
 * buffer (wait_event_report_state.buf) exists exactly while timing is enabled
 * and at least one consumer is registered; see wait_event_sync_buffer().
 */
typedef struct WaitEventConsumer
{
	wait_event_drain_callback callback;
	void	   *arg;
} WaitEventConsumer;

static WaitEventConsumer wait_event_consumers[WAIT_EVENT_MAX_CONSUMERS];
static int	wait_event_num_consumers = 0;
static bool wait_event_timing_enabled = false;
static int	wait_event_timing_capacity = WAIT_EVENT_BUF_DEFAULT_CAP;
static int64 wait_event_drain_interval_ns = WAIT_EVENT_DRAIN_INTERVAL_NS;
static bool wait_event_shutdown_registered = false;

static void wait_event_sync_buffer(void);
static void wait_event_timing_shutdown(int code, Datum arg);

#define WAIT_EVENT_CLASS_MASK	0xFF000000
#define WAIT_EVENT_ID_MASK		0x0000FFFF

/*
 * Hash tables for storing custom wait event ids and their names in
 * shared memory.
 *
 * WaitEventCustomHashByInfo is used to find the name from wait event
 * information.  Any backend can search it to find custom wait events.
 *
 * WaitEventCustomHashByName is used to find the wait event information from a
 * name.  It is used to ensure that no duplicated entries are registered.
 *
 * For simplicity, we use the same ID counter across types of custom events.
 * We could end that anytime the need arises.
 *
 * The size of the hash table is based on the assumption that usually only a
 * handful of entries are needed, but since it's small in absolute terms
 * anyway, we leave a generous amount of headroom.
 */
static HTAB *WaitEventCustomHashByInfo; /* find names from infos */
static HTAB *WaitEventCustomHashByName; /* find infos from names */

#define WAIT_EVENT_CUSTOM_HASH_SIZE	128

/* hash table entries */
typedef struct WaitEventCustomEntryByInfo
{
	uint32		wait_event_info;	/* hash key */
	char		wait_event_name[NAMEDATALEN];	/* custom wait event name */
} WaitEventCustomEntryByInfo;

typedef struct WaitEventCustomEntryByName
{
	char		wait_event_name[NAMEDATALEN];	/* hash key */
	uint32		wait_event_info;
} WaitEventCustomEntryByName;


/* dynamic allocation counter for custom wait events */
static int *WaitEventCustomCounter;

/* first event ID of custom wait events */
#define WAIT_EVENT_CUSTOM_INITIAL_ID	1

static uint32 WaitEventCustomNew(uint32 classId, const char *wait_event_name);
static const char *GetWaitEventCustomIdentifier(uint32 wait_event_info);

static void WaitEventCustomShmemRequest(void *arg);
static void WaitEventCustomShmemInit(void *arg);

const ShmemCallbacks WaitEventCustomShmemCallbacks = {
	.request_fn = WaitEventCustomShmemRequest,
	.init_fn = WaitEventCustomShmemInit,
};

/*
 * Register shmem space for dynamic shared hash and dynamic allocation counter.
 */
static void
WaitEventCustomShmemRequest(void *arg)
{
	ShmemRequestStruct(.name = "WaitEventCustomCounter",
					   .size = sizeof(int),
					   .ptr = (void **) &WaitEventCustomCounter,
		);
	ShmemRequestHash(.name = "WaitEventCustom hash by wait event information",
					 .ptr = &WaitEventCustomHashByInfo,
					 .nelems = WAIT_EVENT_CUSTOM_HASH_SIZE,
					 .hash_info.keysize = sizeof(uint32),
					 .hash_info.entrysize = sizeof(WaitEventCustomEntryByInfo),
					 .hash_flags = HASH_ELEM | HASH_BLOBS,
		);
	ShmemRequestHash(.name = "WaitEventCustom hash by name",
					 .ptr = &WaitEventCustomHashByName,
					 .nelems = WAIT_EVENT_CUSTOM_HASH_SIZE,
	/* key is a NULL-terminated string */
					 .hash_info.keysize = sizeof(char[NAMEDATALEN]),
					 .hash_info.entrysize = sizeof(WaitEventCustomEntryByName),
					 .hash_flags = HASH_ELEM | HASH_STRINGS,
		);
}

static void
WaitEventCustomShmemInit(void *arg)
{
	/* initialize the allocation counter */
	*WaitEventCustomCounter = WAIT_EVENT_CUSTOM_INITIAL_ID;
}

/*
 * Allocate a new event ID and return the wait event info.
 *
 * If the wait event name is already defined, this does not allocate a new
 * entry; it returns the wait event information associated to the name.
 */
uint32
WaitEventExtensionNew(const char *wait_event_name)
{
	return WaitEventCustomNew(PG_WAIT_EXTENSION, wait_event_name);
}

uint32
WaitEventInjectionPointNew(const char *wait_event_name)
{
	return WaitEventCustomNew(PG_WAIT_INJECTIONPOINT, wait_event_name);
}

static uint32
WaitEventCustomNew(uint32 classId, const char *wait_event_name)
{
	uint16		eventId;
	bool		found;
	WaitEventCustomEntryByName *entry_by_name;
	WaitEventCustomEntryByInfo *entry_by_info;
	uint32		wait_event_info;

	/* Check the limit of the length of the event name */
	if (strlen(wait_event_name) >= NAMEDATALEN)
		elog(ERROR,
			 "cannot use custom wait event string longer than %u characters",
			 NAMEDATALEN - 1);

	/*
	 * Check if the wait event info associated to the name is already defined,
	 * and return it if so.
	 */
	LWLockAcquire(WaitEventCustomLock, LW_SHARED);
	entry_by_name = (WaitEventCustomEntryByName *)
		hash_search(WaitEventCustomHashByName, wait_event_name,
					HASH_FIND, &found);
	LWLockRelease(WaitEventCustomLock);
	if (found)
	{
		uint32		oldClassId;

		oldClassId = entry_by_name->wait_event_info & WAIT_EVENT_CLASS_MASK;
		if (oldClassId != classId)
			ereport(ERROR,
					(errcode(ERRCODE_DUPLICATE_OBJECT),
					 errmsg("wait event \"%s\" already exists in type \"%s\"",
							wait_event_name,
							pgstat_get_wait_event_type(entry_by_name->wait_event_info))));
		return entry_by_name->wait_event_info;
	}

	/*
	 * Allocate and register a new wait event.  Recheck if the event name
	 * exists, as it could be possible that a concurrent process has inserted
	 * one with the same name since the LWLock acquired again here was
	 * previously released.
	 */
	LWLockAcquire(WaitEventCustomLock, LW_EXCLUSIVE);
	entry_by_name = (WaitEventCustomEntryByName *)
		hash_search(WaitEventCustomHashByName, wait_event_name,
					HASH_FIND, &found);
	if (found)
	{
		uint32		oldClassId;

		LWLockRelease(WaitEventCustomLock);
		oldClassId = entry_by_name->wait_event_info & WAIT_EVENT_CLASS_MASK;
		if (oldClassId != classId)
			ereport(ERROR,
					(errcode(ERRCODE_DUPLICATE_OBJECT),
					 errmsg("wait event \"%s\" already exists in type \"%s\"",
							wait_event_name,
							pgstat_get_wait_event_type(entry_by_name->wait_event_info))));
		return entry_by_name->wait_event_info;
	}

	/* Allocate a new event Id */
	if (*WaitEventCustomCounter >= WAIT_EVENT_CUSTOM_HASH_SIZE)
		ereport(ERROR,
				errcode(ERRCODE_PROGRAM_LIMIT_EXCEEDED),
				errmsg("too many custom wait events"));

	eventId = (*WaitEventCustomCounter)++;

	/* Register the new wait event */
	wait_event_info = classId | eventId;
	entry_by_info = (WaitEventCustomEntryByInfo *)
		hash_search(WaitEventCustomHashByInfo, &wait_event_info,
					HASH_ENTER, &found);
	Assert(!found);
	strlcpy(entry_by_info->wait_event_name, wait_event_name,
			sizeof(entry_by_info->wait_event_name));

	entry_by_name = (WaitEventCustomEntryByName *)
		hash_search(WaitEventCustomHashByName, wait_event_name,
					HASH_ENTER, &found);
	Assert(!found);
	entry_by_name->wait_event_info = wait_event_info;

	LWLockRelease(WaitEventCustomLock);

	return wait_event_info;
}

/*
 * Return the name of a custom wait event information.
 */
static const char *
GetWaitEventCustomIdentifier(uint32 wait_event_info)
{
	bool		found;
	WaitEventCustomEntryByInfo *entry;

	/* Built-in event? */
	if (wait_event_info == PG_WAIT_EXTENSION)
		return "Extension";

	/* It is a user-defined wait event, so lookup hash table. */
	LWLockAcquire(WaitEventCustomLock, LW_SHARED);
	entry = (WaitEventCustomEntryByInfo *)
		hash_search(WaitEventCustomHashByInfo, &wait_event_info,
					HASH_FIND, &found);
	LWLockRelease(WaitEventCustomLock);

	if (!entry)
		elog(ERROR,
			 "could not find custom name for wait event information %u",
			 wait_event_info);

	return entry->wait_event_name;
}


/*
 * Returns a list of currently defined custom wait event names.  The result is
 * a palloc'd array, with the number of elements saved in *nwaitevents.
 */
char	  **
GetWaitEventCustomNames(uint32 classId, int *nwaitevents)
{
	char	  **waiteventnames;
	WaitEventCustomEntryByName *hentry;
	HASH_SEQ_STATUS hash_seq;
	int			index;
	int			els;

	LWLockAcquire(WaitEventCustomLock, LW_SHARED);

	/* Now we can safely count the number of entries */
	els = hash_get_num_entries(WaitEventCustomHashByName);

	/* Allocate enough space for all entries */
	waiteventnames = palloc_array(char *, els);

	/* Now scan the hash table to copy the data */
	hash_seq_init(&hash_seq, WaitEventCustomHashByName);

	index = 0;
	while ((hentry = (WaitEventCustomEntryByName *) hash_seq_search(&hash_seq)) != NULL)
	{
		if ((hentry->wait_event_info & WAIT_EVENT_CLASS_MASK) != classId)
			continue;
		waiteventnames[index] = pstrdup(hentry->wait_event_name);
		index++;
	}

	LWLockRelease(WaitEventCustomLock);

	*nwaitevents = index;
	return waiteventnames;
}

/*
 * Configure wait event reporting to report wait events to *wait_event_info.
 * *wait_event_info needs to be valid until pgstat_reset_wait_event_storage()
 * is called.
 *
 * Expected to be called during backend startup, to point my_wait_event_info
 * into shared memory.
 */
void
pgstat_set_wait_event_storage(uint32 *wait_event_info)
{
	my_wait_event_info = wait_event_info;
}

/*
 * Reset wait event storage location.
 *
 * Expected to be called during backend shutdown, before the location set up
 * pgstat_set_wait_event_storage() becomes invalid.
 */
void
pgstat_reset_wait_event_storage(void)
{
	my_wait_event_info = &local_my_wait_event_info;
}

/*
 * Read the clock for the timing slow paths below without changing errno.
 * Only the system-clock fallback needs errno saved and restored: the TSC read
 * cannot change errno, while clock_gettime() or another fallback may.
 *
 * The TSC is read with INSTR_TIME_SET_CURRENT_FAST (RDTSC), which unlike
 * INSTR_TIME_SET_CURRENT (RDTSCP) does not wait for earlier instructions to
 * complete; pgstat_wait_timing_end_slow() clamps a negative duration to zero.
 */
static pg_always_inline instr_time
wait_timing_now(void)
{
	instr_time	now;

#if PG_INSTR_TSC_CLOCK
	if (likely(pg_current_timing_clock_source() == TIMING_CLOCK_SOURCE_TSC))
	{
		INSTR_TIME_SET_CURRENT_FAST(now);
		return now;
	}
#endif
	{
		int			save_errno = errno;

		INSTR_TIME_SET_CURRENT(now);
		errno = save_errno;
	}
	return now;
}

/*
 * Slow paths for pgstat_report_wait_start() and
 * pgstat_report_wait_end() in wait_event.h, reached only once timing has
 * been enabled in this process.  Keeping them out of line and marked cold
 * lets the inline callers stay down to a single hinted pointer test when
 * timing is disabled.
 *
 * Each function re-reads the buffer pointer rather than being handed the value
 * the inline caller already loaded.  It cannot change in between, but
 * re-reading it keeps that assumption local to this file.
 *
 * These functions run inside arbitrary wait sites, possibly in critical
 * sections or with spinlocks or LWLocks held, so they must not allocate,
 * lock, wait or report errors.  They only read the clock and write to the
 * preallocated buffer.  They read the clock through wait_timing_now(),
 * which leaves errno unchanged: callers look at errno after
 * pgstat_report_wait_end() (for example to retry on EINTR).
 *
 * While a consumer callback is running, recording is suppressed so that the
 * drain cannot disturb the records it is reading or distort what it measures.
 * A wait that starts during a drain and ends after it is not recorded, since
 * current_event was never set.
 */
pg_noinline pg_attribute_cold void
pgstat_wait_timing_begin_slow(uint32 wait_event_info)
{
	WaitEventLocalBuffer *buf = wait_event_report_state.buf;

	if (buf == NULL || buf->draining)
		return;

	buf->wait_start = wait_timing_now();

	/* A wait that never ended (error unwind) is simply overwritten here. */
	buf->current_event = wait_event_info;
	buf->current_context = buf->context;
}

pg_noinline pg_attribute_cold void
pgstat_wait_timing_end_slow(void)
{
	WaitEventLocalBuffer *buf = wait_event_report_state.buf;
	instr_time	now;
	int64		end_ns;
	int64		dur_ns;

	if (buf == NULL || buf->draining)
		return;

	/* No matching start (timing was enabled mid-wait, or wait was aborted) */
	if (buf->current_event == 0 || INSTR_TIME_IS_ZERO(buf->wait_start))
		return;

	now = wait_timing_now();

	end_ns = INSTR_TIME_GET_NANOSEC(now);
	dur_ns = end_ns - INSTR_TIME_GET_NANOSEC(buf->wait_start);
	if (dur_ns < 0)
		dur_ns = 0;

	if (buf->count < buf->capacity)
	{
		WaitEventRecord *rec = &buf->records[buf->count++];

		rec->wait_event_info = buf->current_event;
		rec->context = buf->current_context;
		rec->end_ns = end_ns;
		rec->duration_ns = dur_ns;
	}
	else
	{
		/* Full: keep the total time even though the detail is lost. */
		buf->dropped_count++;
		buf->dropped_ns += (uint64) dur_ns;
	}

	INSTR_TIME_SET_ZERO(buf->wait_start);
	buf->current_event = 0;

	/*
	 * Ask for a drain at the next safe point if the buffer is getting full or
	 * it has been a while.  Reuses the timestamp taken above, so the time
	 * trigger costs no extra clock read.
	 *
	 * Only InterruptPending is raised here; MyLatch is deliberately left
	 * alone.  A wait-event reporting function runs inside arbitrary wait
	 * sites, and must not arm the latch: doing so would make the very next
	 * WaitLatch() return at once and would distort latch-paced loops (the
	 * bgwriter control loop and its hibernation, walwriter pacing, the IO
	 * workers' wakeup accounting, ...).  The request is instead served at the
	 * next interrupt hub (every per-iteration Process*Interrupts() calls
	 * pgstat_drain_wait_events_if_pending()); a process that is about to
	 * enter a long or unbounded sleep drains explicitly just before it,
	 * through the same helper.
	 *
	 * Do nothing if a drain is already pending and InterruptPending is still
	 * set: re-arming on every wait-end would add nothing.  But an error
	 * raised inside ProcessInterrupts() before its last line, which serves
	 * the drain, leaves the request set and InterruptPending clear; re-arm in
	 * that case, or the request would stall until some unrelated interrupt.
	 * This costs a load and a branch only while a drain is pending.
	 *
	 * Error recovery that aborts a transaction or subtransaction re-arms
	 * earlier, in pgstat_report_wait_end_abort(); a request left behind by an
	 * error whose recovery aborts nothing (a PG_CATCH that does not roll
	 * back, or an error in an already failed transaction block or outside any
	 * transaction) waits for the next recorded wait end, which in an idle
	 * session is the arrival of the next command.
	 */
	if ((!WaitEventDrainPending || !InterruptPending) &&
		(buf->count >= buf->high_water ||
		 (end_ns - buf->last_drain_ns) >= buf->drain_interval_ns))
	{
		WaitEventDrainPending = true;
		InterruptPending = true;
	}
}

/*
 * Bring the existence of the local buffer in line with the settings: it
 * exists if and only if timing is enabled and at least one consumer is
 * registered.  Allocates in TopMemoryContext, so this must be called from a
 * safe point, never from a wait site.  A buffer whose consumer callbacks are
 * running is left alone; pgstat_drain_wait_events() calls this again when
 * they finish.
 */
static void
wait_event_sync_buffer(void)
{
	WaitEventLocalBuffer *buf = wait_event_report_state.buf;
	bool		want = wait_event_timing_enabled && wait_event_num_consumers > 0;

	if (want && buf == NULL)
	{
		instr_time	now;
		int			cap = wait_event_timing_capacity;

		buf = (WaitEventLocalBuffer *)
			MemoryContextAllocZero(TopMemoryContext,
								   offsetof(WaitEventLocalBuffer, records) +
								   cap * sizeof(WaitEventRecord));
		buf->capacity = cap;
		buf->high_water = WAIT_EVENT_BUF_HIGH_WATER(cap);
		buf->drain_interval_ns = wait_event_drain_interval_ns;
		INSTR_TIME_SET_CURRENT(now);
		buf->last_drain_ns = INSTR_TIME_GET_NANOSEC(now);

		/* Make sure remaining records are delivered at process exit. */
		if (!wait_event_shutdown_registered)
		{
			before_shmem_exit(wait_event_timing_shutdown, 0);
			wait_event_shutdown_registered = true;
		}

		wait_event_report_state.buf = buf;
	}
	else if (!want && buf != NULL && !buf->draining)
	{
		wait_event_report_state.buf = NULL;
		WaitEventDrainPending = false;
		pfree(buf);
	}
}

/*
 * Register a callback to receive drained wait records in this process.  Up to
 * WAIT_EVENT_MAX_CONSUMERS callbacks may be registered; registering the same
 * (callback, arg) pair twice has no further effect.  Must be called from a
 * safe point.  The buffer is created once timing is also enabled.
 */
void
pgstat_register_wait_event_consumer(wait_event_drain_callback cb, void *arg)
{
	Assert(cb != NULL);

	for (int i = 0; i < wait_event_num_consumers; i++)
	{
		if (wait_event_consumers[i].callback == cb &&
			wait_event_consumers[i].arg == arg)
			return;
	}

	if (wait_event_num_consumers >= WAIT_EVENT_MAX_CONSUMERS)
		ereport(ERROR,
				(errcode(ERRCODE_PROGRAM_LIMIT_EXCEEDED),
				 errmsg("too many wait event consumers"),
				 errdetail("At most %d consumers can be registered in one process.",
						   WAIT_EVENT_MAX_CONSUMERS)));

	wait_event_consumers[wait_event_num_consumers].callback = cb;
	wait_event_consumers[wait_event_num_consumers].arg = arg;
	wait_event_num_consumers++;

	wait_event_sync_buffer();
}

/*
 * Unregister a consumer.  Records still buffered are delivered first, so the
 * departing consumer sees everything up to this point.  Consumers may be
 * unregistered in any order, including from their own callback.  When the last
 * consumer goes, the buffer is released.  After a consumer error at process
 * exit has left the buffer marked as draining, nothing is delivered and the
 * buffer is kept (see the consumer contract in wait_event.h).
 */
void
pgstat_unregister_wait_event_consumer(wait_event_drain_callback cb, void *arg)
{
	int			i;

	for (i = 0; i < wait_event_num_consumers; i++)
	{
		if (wait_event_consumers[i].callback == cb &&
			wait_event_consumers[i].arg == arg)
			break;
	}
	if (i == wait_event_num_consumers)
		return;

	pgstat_drain_wait_events();

	/* the drain may have changed the registry; look again */
	for (i = 0; i < wait_event_num_consumers; i++)
	{
		if (wait_event_consumers[i].callback == cb &&
			wait_event_consumers[i].arg == arg)
		{
			memmove(&wait_event_consumers[i], &wait_event_consumers[i + 1],
					(wait_event_num_consumers - i - 1) *
					sizeof(WaitEventConsumer));
			wait_event_num_consumers--;
			break;
		}
	}

	wait_event_sync_buffer();
}

/*
 * Enable or disable local wait event timing in this process.  Enabling with
 * no consumer registered only records the setting; the buffer appears when a
 * consumer registers.  capacity is in records; zero selects the default, and
 * other values are clamped to the supported range.  Disabling delivers any
 * buffered records first.  So does a change of capacity, which replaces the
 * buffer but keeps the context tag and any wait in flight.  Must be called
 * from a safe point, and not from a consumer callback.
 */
void
pgstat_set_wait_event_timing_enabled(bool enabled, int capacity)
{
	WaitEventLocalBuffer *buf = wait_event_report_state.buf;
	bool		restore = false;
	uint32		saved_context = 0;
	instr_time	saved_wait_start;
	uint32		saved_current_event = 0;
	uint32		saved_current_context = 0;

	INSTR_TIME_SET_ZERO(saved_wait_start);

	if (buf != NULL && buf->draining)
		ereport(ERROR,
				(errcode(ERRCODE_OBJECT_NOT_IN_PREREQUISITE_STATE),
				 errmsg("cannot change wait event timing from a drain callback")));

	if (enabled)
	{
		if (capacity <= 0)
			capacity = WAIT_EVENT_BUF_DEFAULT_CAP;
		capacity = Max(capacity, WAIT_EVENT_BUF_MIN_CAP);
		capacity = Min(capacity, WAIT_EVENT_BUF_MAX_CAP);

		/* resizing: flush what we have, then start over with a new buffer */
		if (buf != NULL && buf->capacity != capacity)
		{
			pgstat_drain_wait_events();

			/*
			 * The reallocation drops and re-creates the buffer, which would
			 * reset the consumer's context tag and forget a wait in flight.
			 * Carry both across, so that a resize is transparent to the
			 * consumer.  Read them only now: a callback may have set another
			 * context tag, or unregistered the last consumer, in which case
			 * the buffer is already gone.
			 */
			buf = wait_event_report_state.buf;
			if (buf != NULL)
			{
				saved_context = buf->context;
				saved_wait_start = buf->wait_start;
				saved_current_event = buf->current_event;
				saved_current_context = buf->current_context;
				restore = true;
			}

			wait_event_timing_enabled = false;
			wait_event_sync_buffer();
		}

		wait_event_timing_enabled = true;
		wait_event_timing_capacity = capacity;
	}
	else
	{
		pgstat_drain_wait_events();
		wait_event_timing_enabled = false;
	}

	wait_event_sync_buffer();

	/* a resize made a fresh buffer above; put the saved state back into it */
	buf = wait_event_report_state.buf;
	if (restore && buf != NULL)
	{
		buf->context = saved_context;
		buf->wait_start = saved_wait_start;
		buf->current_event = saved_current_event;
		buf->current_context = saved_current_context;
	}
}

/*
 * Set the time-based drain trigger, in nanoseconds: a drain is requested when
 * a wait ends and at least this long has passed since the last drain.  Applies
 * to the current buffer, if any, and to buffers created later.
 */
void
pgstat_set_wait_event_drain_interval(int64 interval_ns)
{
	wait_event_drain_interval_ns = Max(interval_ns, 0);

	if (wait_event_report_state.buf != NULL)
		wait_event_report_state.buf->drain_interval_ns = wait_event_drain_interval_ns;
}

/*
 * Deliver the buffered wait records to the registered consumers, then empty
 * the buffer.
 *
 * Must be called at a safe point: outside critical sections, spinlocks and
 * LWLock acquisition, and with ordinary error handling available.  The
 * interrupt-processing hubs call it when WaitEventDrainPending is set; a
 * consumer may also call it directly to get exact ordering.
 *
 * Recording is suppressed while consumers run.  If a consumer raises an
 * error, the PG_FINALLY block empties the buffer and resumes recording before
 * the error propagates, so a failing consumer cannot leave the buffer stuck;
 * consumers after it do not see this batch, and the batch is discarded.  An
 * error that does not unwind is different: a FATAL raised by a consumer, or
 * any error during proc_exit(), which errstart() turns into a FATAL.  Then
 * PG_FINALLY is not reached, and the buffer stays as it was, still marked as
 * draining (see the consumer contract in wait_event.h).
 *
 * The drain may run in the middle of a wait, when the code that waits calls
 * CHECK_FOR_INTERRUPTS().  A consumer that waits itself replaces the reported
 * wait event with its own, and clears it when its wait ends.  PG_FINALLY
 * therefore puts back the event that was reported when the drain began, so
 * that pg_stat_activity shows the outer wait again until that wait ends.  This
 * also puts the reported event right when a consumer raises an error in the
 * middle of its own wait, or aborts a subtransaction of its own, which clears
 * it (see pgstat_report_wait_end_abort()).  The timing of the outer wait goes
 * on across the drain, so its duration includes the time spent here.
 */
void
pgstat_drain_wait_events(void)
{
	WaitEventLocalBuffer *buf = wait_event_report_state.buf;
	WaitEventConsumer consumers[WAIT_EVENT_MAX_CONSUMERS];
	int			nconsumers;
	uint32		saved_wait_event;
	instr_time	now;

	if (buf == NULL || buf->draining)
		return;

	Assert(CritSectionCount == 0);
	/* Interrupts are held off during proc_exit(), where the final drain runs */
	Assert(InterruptHoldoffCount == 0 || proc_exit_inprogress);

	WaitEventDrainPending = false;

	if (buf->count == 0 && buf->dropped_count == 0)
	{
		INSTR_TIME_SET_CURRENT(now);
		buf->last_drain_ns = INSTR_TIME_GET_NANOSEC(now);
		return;
	}

	/*
	 * Work from a copy of the registry, so that a callback may register or
	 * unregister consumers without disturbing this loop.
	 */
	nconsumers = wait_event_num_consumers;

	/*
	 * (buf stays valid below: wait_event_sync_buffer never frees while
	 * draining)
	 */
	memcpy(consumers, wait_event_consumers,
		   nconsumers * sizeof(WaitEventConsumer));

	buf->draining = true;

	/* zero unless this drain runs in the middle of a wait */
	saved_wait_event = *(volatile uint32 *) my_wait_event_info;

	PG_TRY();
	{
		for (int i = 0; i < nconsumers; i++)
			consumers[i].callback(buf->records, buf->count,
								  buf->dropped_count, buf->dropped_ns,
								  consumers[i].arg);
	}
	PG_FINALLY();
	{
		buf->count = 0;
		buf->dropped_count = 0;
		buf->dropped_ns = 0;
		buf->draining = false;
		INSTR_TIME_SET_CURRENT(now);
		buf->last_drain_ns = INSTR_TIME_GET_NANOSEC(now);

		/* a callback that waited or aborted has changed the reported event */
		if (*(volatile uint32 *) my_wait_event_info != saved_wait_event)
			*(volatile uint32 *) my_wait_event_info = saved_wait_event;

		/* a callback may have unregistered the last consumer */
		wait_event_sync_buffer();
	}
	PG_END_TRY();
}

/*
 * Drain the buffered wait records if a drain was requested and we are at a
 * safe point to do so.
 *
 * This is the body shared by every per-iteration interrupt handler that can
 * reach a safe point: the backend's ProcessInterrupts(), the auxiliary-process
 * handlers, and the background-process main-loop handler.  Keeping it out of
 * line lets those handlers invoke the drain without wait_event.h having to
 * expose InterruptHoldoffCount and CritSectionCount (that is, without pulling
 * miscadmin.h into every wait site that includes wait_event.h).
 *
 * The guard matches pgstat_drain_wait_events()'s own safe-point assertions: a
 * drain runs consumer callbacks, which may allocate and raise errors, so it
 * must not happen inside a critical section or while interrupts are held off.
 */
void
pgstat_drain_wait_events_if_pending(void)
{
	if (WaitEventDrainPending && InterruptHoldoffCount == 0 &&
		CritSectionCount == 0)
	{
		WaitEventDrainPending = false;
		pgstat_drain_wait_events();
	}
}

/*
 * before_shmem_exit callback: deliver what is left and detach the buffer
 * before shared memory goes away.  During proc_exit() a consumer error is not
 * caught here: errstart() turns an ERROR into a FATAL once exit is in
 * progress, so neither the catch below nor the cleanup after it is reached,
 * and the buffer stays as it was, still marked as draining, while the nested
 * proc_exit() runs the remaining exit callbacks.  The catch serves the one
 * caller outside proc_exit(): the postmaster's shmem_exit() when it
 * reinitializes after a crash, if timing was enabled in the postmaster.
 * There an ERROR from a consumer is reported and the reset goes on.
 */
static void
wait_event_timing_shutdown(int code, Datum arg)
{
	if (wait_event_report_state.buf != NULL &&
		!wait_event_report_state.buf->draining)
	{
		MemoryContext oldcxt = CurrentMemoryContext;

		PG_TRY();
		{
			pgstat_drain_wait_events();
		}
		PG_CATCH();
		{
			/*
			 * Switch to ErrorContext before reporting: the consumer may have
			 * failed because of OOM, or inside a context that is about to go
			 * away, and EmitErrorReport() allocates.
			 */
			MemoryContextSwitchTo(ErrorContext);
			EmitErrorReport();
			FlushErrorState();
			MemoryContextSwitchTo(oldcxt);
		}
		PG_END_TRY();
	}

	/* From here on nothing may be recorded or delivered. */
	wait_event_report_state.buf = NULL;
	WaitEventDrainPending = false;
	wait_event_timing_enabled = false;
	wait_event_num_consumers = 0;
}

/*
 * Set the opaque tag copied into the records of waits that start from now on.
 * Does nothing unless timing is enabled in this process.
 */
void
pgstat_set_wait_event_context(uint32 ctx)
{
	WaitEventLocalBuffer *buf = wait_event_report_state.buf;

	if (buf != NULL)
		buf->context = ctx;
}

/*
 * Report the end of a timed wait that was cut short by an error.  This is for
 * error-recovery cleanup, where the wait's start may be a long time past and
 * a record of the elapsed time would be misleading.  Clears the reported wait
 * event and forgets any in-flight timing, without appending a record.
 *
 * While a drain runs, the in-flight timing is left alone.  It then belongs to
 * a wait around the drain, which goes on when a consumer callback aborts a
 * subtransaction of its own; the drain puts the reported event of that wait
 * back when it is over.  An error that escapes the drain is handled as well:
 * the drain has ended by the time the error propagates, so the abort that
 * follows it forgets the wait.
 */
void
pgstat_report_wait_end_abort(void)
{
	WaitEventLocalBuffer *buf = wait_event_report_state.buf;

	*(volatile uint32 *) my_wait_event_info = 0;

	if (buf != NULL)
	{
		if (!buf->draining)
		{
			buf->current_event = 0;
			INSTR_TIME_SET_ZERO(buf->wait_start);
		}

		/*
		 * An error raised inside ProcessInterrupts() before its last line,
		 * which serves the drain, leaves a drain request set and
		 * InterruptPending clear.  Raise it again, so that the next
		 * CHECK_FOR_INTERRUPTS() after error recovery serves the drain.  (A
		 * request implies a buffer, so this is skipped with timing off.)
		 */
		if (WaitEventDrainPending)
			InterruptPending = true;
	}
}

/*
 * Called early in every postmaster child.  A child must not inherit the
 * postmaster's buffer, pending-drain flag or consumer registry; it enables
 * timing for itself if it wants it.  (The memory inherited via fork() is
 * simply abandoned; with EXEC_BACKEND there is nothing to inherit.)
 */
void
pgstat_wait_event_timing_child_init(void)
{
	wait_event_report_state.buf = NULL;
	WaitEventDrainPending = false;
	wait_event_num_consumers = 0;
	wait_event_timing_enabled = false;
	wait_event_shutdown_registered = false;
}

/* ----------
 * pgstat_get_wait_event_type() -
 *
 *	Return a string representing the current wait event type, backend is
 *	waiting on.
 */
const char *
pgstat_get_wait_event_type(uint32 wait_event_info)
{
	uint32		classId;
	const char *event_type;

	/* report process as not waiting. */
	if (wait_event_info == 0)
		return NULL;

	classId = wait_event_info & WAIT_EVENT_CLASS_MASK;

	switch (classId)
	{
		case PG_WAIT_LWLOCK:
			event_type = "LWLock";
			break;
		case PG_WAIT_LOCK:
			event_type = "Lock";
			break;
		case PG_WAIT_BUFFER:
			event_type = "Buffer";
			break;
		case PG_WAIT_ACTIVITY:
			event_type = "Activity";
			break;
		case PG_WAIT_CLIENT:
			event_type = "Client";
			break;
		case PG_WAIT_EXTENSION:
			event_type = "Extension";
			break;
		case PG_WAIT_IPC:
			event_type = "IPC";
			break;
		case PG_WAIT_TIMEOUT:
			event_type = "Timeout";
			break;
		case PG_WAIT_IO:
			event_type = "IO";
			break;
		case PG_WAIT_INJECTIONPOINT:
			event_type = "InjectionPoint";
			break;
		default:
			event_type = "???";
			break;
	}

	return event_type;
}

/* ----------
 * pgstat_get_wait_event() -
 *
 *	Return a string representing the current wait event, backend is
 *	waiting on.
 */
const char *
pgstat_get_wait_event(uint32 wait_event_info)
{
	uint32		classId;
	uint16		eventId;
	const char *event_name;

	/* report process as not waiting. */
	if (wait_event_info == 0)
		return NULL;

	classId = wait_event_info & WAIT_EVENT_CLASS_MASK;
	eventId = wait_event_info & WAIT_EVENT_ID_MASK;

	switch (classId)
	{
		case PG_WAIT_LWLOCK:
			event_name = GetLWLockIdentifier(classId, eventId);
			break;
		case PG_WAIT_LOCK:
			event_name = GetLockNameFromTagType(eventId);
			break;
		case PG_WAIT_EXTENSION:
		case PG_WAIT_INJECTIONPOINT:
			event_name = GetWaitEventCustomIdentifier(wait_event_info);
			break;
		case PG_WAIT_BUFFER:
			{
				WaitEventBuffer w = (WaitEventBuffer) wait_event_info;

				event_name = pgstat_get_wait_buffer(w);
				break;
			}
		case PG_WAIT_ACTIVITY:
			{
				WaitEventActivity w = (WaitEventActivity) wait_event_info;

				event_name = pgstat_get_wait_activity(w);
				break;
			}
		case PG_WAIT_CLIENT:
			{
				WaitEventClient w = (WaitEventClient) wait_event_info;

				event_name = pgstat_get_wait_client(w);
				break;
			}
		case PG_WAIT_IPC:
			{
				WaitEventIPC w = (WaitEventIPC) wait_event_info;

				event_name = pgstat_get_wait_ipc(w);
				break;
			}
		case PG_WAIT_TIMEOUT:
			{
				WaitEventTimeout w = (WaitEventTimeout) wait_event_info;

				event_name = pgstat_get_wait_timeout(w);
				break;
			}
		case PG_WAIT_IO:
			{
				WaitEventIO w = (WaitEventIO) wait_event_info;

				event_name = pgstat_get_wait_io(w);
				break;
			}
		default:
			event_name = "unknown wait event";
			break;
	}

	return event_name;
}

#include "utils/pgstat_wait_event.c"
