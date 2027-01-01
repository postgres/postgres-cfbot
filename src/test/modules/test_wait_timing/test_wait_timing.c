/*-------------------------------------------------------------------------
 *
 * test_wait_timing.c
 *		Tests for the local wait event buffer and its safe-point drain.
 *
 * Fake consumers record what they are handed.  Most tests call the slow paths
 * (pgstat_wait_timing_begin_slow()/_end_slow()) directly, so that they do not
 * depend on any real wait site; a few go through the public
 * pgstat_report_wait_start()/pgstat_report_wait_end() inlines to exercise the
 * timing branch that is folded into them, and through
 * pgstat_report_wait_end_abort().  The tests of a drain or a buffer resize in
 * the middle of a wait use the public inlines too, because they also check the
 * reported wait event.  One test (wt_stall_recover) raises and catches a query
 * cancel inside ProcessInterrupts() before it serves a requested drain, and
 * checks that the request is re-armed both by a subtransaction abort and by
 * the next wait end.
 *
 * Determinism.  Once timing is enabled, the backend also records its own,
 * real waits (waiting for the next client command, LWLocks, ...).  Whether
 * and when those happen depends on system load, so the tests must not count
 * them.  The module therefore registers a few dedicated custom wait events
 * (class Extension, so they cannot collide with a core event or with each
 * other), injects its synthetic waits under those codes only, and makes
 * every observation filter on them: the consumers discard any other record,
 * and the buffer inspection functions count only test events.  A stray real
 * wait is thus invisible, and the expected output does not depend on load.
 * Two further rules keep the remaining checks exact:
 *
 * - A wait that is meant to be "in flight" is begun and ended within one C
 *   call (together with whatever the test does in between), because the
 *   buffer tracks a single in-flight wait and a real wait between two SQL
 *   statements would replace it.
 *
 * - Functions that need an exact buffer state (wt_record_n, wt_drain_empty,
 *   wt_resize_inflight, ...) discard the buffer contents first, inside the
 *   same call that then records, so no real wait can intervene.
 *
 * A consumer callback that waits does so under a test event as well.  The
 * consumers would discard any other event, and the check that such a wait is
 * not recorded would then prove nothing.  A test that lets an error escape the
 * drain and rolls back a subtransaction for it (wt_drain_callback_wait) does
 * all of that within its one C call, too.
 *
 * What is NOT covered here (see also the TAP test and the SQL test header):
 *
 * - Auxiliary processes (checkpointer, bgwriter, ...) have their own
 *   interrupt hubs, and some drain just before a long sleep; a test module
 *   cannot register a consumer in them, so that drain placement is only
 *   code-reviewed.  A requested drain does NOT arm MyLatch (that would
 *   disturb latch-paced loops), so there is no latch behavior to test here.
 *
 * - pgstat_wait_event_timing_child_init() matters on a fork() build, where a
 *   child inherits the postmaster's live memory and must not keep its buffer,
 *   pending-drain flag or consumer registry; on EXEC_BACKEND the child starts
 *   with zeroed globals, so there is nothing to inherit and the call is just
 *   belt and suspenders.  Either way a backend is already a postmaster child
 *   by the time it runs SQL, so this is only code-reviewed (see wait_event.c).
 *
 * Copyright (c) 2026, PostgreSQL Global Development Group
 *
 * IDENTIFICATION
 *		src/test/modules/test_wait_timing/test_wait_timing.c
 *
 *-------------------------------------------------------------------------
 */
#include "postgres.h"

#include "access/htup_details.h"
#include "access/xact.h"
#include "funcapi.h"
#include "miscadmin.h"
#include "storage/latch.h"
#include "utils/builtins.h"
#include "utils/resowner.h"
#include "utils/tuplestore.h"
#include "utils/wait_event.h"
#include "utils/wait_event_timing.h"

PG_MODULE_MAGIC;

#define NUM_EVENTS		4
#define NUM_CONSUMERS	3
#define MAX_SEEN		256

/* the test event under which a consumer callback waits itself */
#define CALLBACK_EVENT	(event_codes[NUM_EVENTS - 1])

/* what pg_stat_activity shows for this backend, as a wait event code */
#define REPORTED_EVENT	(*(volatile uint32 *) my_wait_event_info)

typedef enum ConsumerMode
{
	MODE_NONE,
	MODE_UNREGISTER_SELF,		/* unregister this consumer from its callback */
	MODE_UNREGISTER_ALL,		/* unregister every test consumer */
	MODE_REGISTER_THIRD,		/* register consumer 3 from the callback */
	MODE_SET_CONTEXT,			/* set context tag 99 */
	MODE_WAIT,					/* wait on the process latch for 1 ms */
	MODE_BEGIN_WAIT,			/* begin a wait, but do not end it */
	MODE_ABORT_WAIT,			/* begin a wait, then report its abort */
	MODE_FAILED_SUBXACT			/* begin a wait in a subtransaction that fails */
} ConsumerMode;

typedef struct ConsumerState
{
	int			index;			/* 1-based */
	bool		registered;
	ConsumerMode mode;
	bool		throws;
	bool		log;
	int			raw_callbacks;	/* all calls, whatever the batch held */
	int			callbacks;		/* calls whose batch held test records */
	int			nrecords;		/* test records seen (up to MAX_SEEN) */
	WaitEventRecord seen[MAX_SEEN];
	uint64		dropped_count;
	uint64		dropped_ns;
	int			waits;			/* waits begun by the callback itself */
	bool		buffer_alive;	/* buffer existed in every callback so far */
} ConsumerState;

static ConsumerState consumers[NUM_CONSUMERS];
static uint32 event_codes[NUM_EVENTS];
static bool events_registered = false;

static void
init_consumers(void)
{
	static bool done = false;

	if (done)
		return;
	for (int i = 0; i < NUM_CONSUMERS; i++)
	{
		consumers[i].index = i + 1;
		consumers[i].buffer_alive = true;
	}
	done = true;
}

/*
 * Register the dedicated wait events.  WaitEventExtensionNew() returns the
 * existing code if the name is already known, so every backend gets the same
 * codes.  It may take an LWLock, so call it from SQL-callable entry points
 * only, never while a wait is in flight.
 */
static void
ensure_events(void)
{
	if (events_registered)
		return;
	for (int i = 0; i < NUM_EVENTS; i++)
	{
		char		name[NAMEDATALEN];

		snprintf(name, sizeof(name), "test_wait_timing_%d", i + 1);
		event_codes[i] = WaitEventExtensionNew(name);
	}
	events_registered = true;
}

/* 1-based index of a test event, or 0 for any other event */
static int
test_event_index(uint32 info)
{
	if (!events_registered)
		return 0;
	for (int i = 0; i < NUM_EVENTS; i++)
	{
		if (event_codes[i] == info)
			return i + 1;
	}
	return 0;
}

static int
count_test_records(const WaitEventLocalBuffer *buf)
{
	int			n = 0;

	if (buf == NULL)
		return 0;
	for (int i = 0; i < buf->count; i++)
	{
		if (test_event_index(buf->records[i].wait_event_info))
			n++;
	}
	return n;
}

static void test_consumer(const WaitEventRecord *records, int nrecords,
						  uint64 dropped_count, uint64 dropped_ns, void *arg);

static ConsumerState *
get_consumer(int c)
{
	init_consumers();
	if (c < 1 || c > NUM_CONSUMERS)
		elog(ERROR, "consumer number %d out of range", c);
	return &consumers[c - 1];
}

static void
register_consumer(ConsumerState *cs)
{
	ensure_events();
	pgstat_register_wait_event_consumer(test_consumer, cs);
	cs->registered = true;
}

static void
unregister_consumer(ConsumerState *cs)
{
	pgstat_unregister_wait_event_consumer(test_consumer, cs);
	cs->registered = false;
}

/*
 * An error in the middle of a wait, inside an internal subtransaction that is
 * then rolled back, as in a PL/pgSQL exception block.  The rollback calls
 * pgstat_report_wait_end_abort().
 */
static void
wait_in_failed_subxact(void)
{
	MemoryContext oldcontext = CurrentMemoryContext;
	ResourceOwner oldowner = CurrentResourceOwner;

	BeginInternalSubTransaction(NULL);
	MemoryContextSwitchTo(oldcontext);
	PG_TRY();
	{
		pgstat_report_wait_start(CALLBACK_EVENT);
		elog(ERROR, "test subtransaction error");
	}
	PG_CATCH();
	{
		MemoryContextSwitchTo(oldcontext);
		FlushErrorState();
		RollbackAndReleaseCurrentSubTransaction();
		MemoryContextSwitchTo(oldcontext);
		CurrentResourceOwner = oldowner;
	}
	PG_END_TRY();
}

static void
test_consumer(const WaitEventRecord *records, int nrecords,
			  uint64 dropped_count, uint64 dropped_ns, void *arg)
{
	ConsumerState *cs = (ConsumerState *) arg;
	int			nkept = 0;

	cs->raw_callbacks++;
	if (wait_event_report_state.buf == NULL)
		cs->buffer_alive = false;

	for (int i = 0; i < nrecords; i++)
	{
		if (!test_event_index(records[i].wait_event_info))
			continue;
		nkept++;
		if (cs->nrecords < MAX_SEEN)
			cs->seen[cs->nrecords++] = records[i];
	}

	/* a batch without test records is somebody else's business */
	if (nkept == 0)
		return;

	cs->callbacks++;
	cs->dropped_count += dropped_count;
	cs->dropped_ns += dropped_ns;

	if (cs->log)
		ereport(LOG,
				(errmsg("test_wait_timing: consumer %d delivered %d records",
						cs->index, nkept)));

	switch (cs->mode)
	{
		case MODE_NONE:
			break;
		case MODE_UNREGISTER_SELF:
			unregister_consumer(cs);
			break;
		case MODE_UNREGISTER_ALL:
			for (int i = 0; i < NUM_CONSUMERS; i++)
				unregister_consumer(&consumers[i]);
			break;
		case MODE_REGISTER_THIRD:
			register_consumer(&consumers[2]);
			break;
		case MODE_SET_CONTEXT:
			pgstat_set_wait_event_context(99);
			break;
		case MODE_WAIT:
			if (WaitLatch(MyLatch, WL_TIMEOUT | WL_EXIT_ON_PM_DEATH, 1,
						  CALLBACK_EVENT) == WL_TIMEOUT)
				cs->waits++;
			break;
		case MODE_BEGIN_WAIT:
			pgstat_report_wait_start(CALLBACK_EVENT);
			cs->waits++;
			break;
		case MODE_ABORT_WAIT:
			pgstat_report_wait_start(CALLBACK_EVENT);
			pgstat_report_wait_end_abort();
			cs->waits++;
			break;
		case MODE_FAILED_SUBXACT:
			wait_in_failed_subxact();
			cs->waits++;
			break;
	}

	if (cs->throws)
		elog(ERROR, "test consumer error");
}

/* ---- setup ---- */

PG_FUNCTION_INFO_V1(wt_code);
Datum
wt_code(PG_FUNCTION_ARGS)
{
	int			n = PG_GETARG_INT32(0);

	ensure_events();
	if (n < 1 || n > NUM_EVENTS)
		elog(ERROR, "test event number %d out of range", n);
	PG_RETURN_INT64((int64) event_codes[n - 1]);
}

/* Register consumer 1 and enable timing with the given capacity. */
PG_FUNCTION_INFO_V1(wt_enable);
Datum
wt_enable(PG_FUNCTION_ARGS)
{
	register_consumer(get_consumer(1));
	pgstat_set_wait_event_timing_enabled(true, PG_GETARG_INT32(0));
	PG_RETURN_VOID();
}

/* Disable timing, then unregister every test consumer still registered. */
PG_FUNCTION_INFO_V1(wt_disable);
Datum
wt_disable(PG_FUNCTION_ARGS)
{
	init_consumers();
	pgstat_set_wait_event_timing_enabled(false, 0);
	for (int i = 0; i < NUM_CONSUMERS; i++)
	{
		if (consumers[i].registered)
			unregister_consumer(&consumers[i]);
	}
	PG_RETURN_VOID();
}

PG_FUNCTION_INFO_V1(wt_register);
Datum
wt_register(PG_FUNCTION_ARGS)
{
	register_consumer(get_consumer(PG_GETARG_INT32(0)));
	PG_RETURN_VOID();
}

PG_FUNCTION_INFO_V1(wt_unregister);
Datum
wt_unregister(PG_FUNCTION_ARGS)
{
	unregister_consumer(get_consumer(PG_GETARG_INT32(0)));
	PG_RETURN_VOID();
}

PG_FUNCTION_INFO_V1(wt_set_mode);
Datum
wt_set_mode(PG_FUNCTION_ARGS)
{
	ConsumerState *cs = get_consumer(PG_GETARG_INT32(0));
	char	   *mode = text_to_cstring(PG_GETARG_TEXT_PP(1));

	if (strcmp(mode, "none") == 0)
		cs->mode = MODE_NONE;
	else if (strcmp(mode, "unregister_self") == 0)
		cs->mode = MODE_UNREGISTER_SELF;
	else if (strcmp(mode, "unregister_all") == 0)
		cs->mode = MODE_UNREGISTER_ALL;
	else if (strcmp(mode, "register_third") == 0)
		cs->mode = MODE_REGISTER_THIRD;
	else if (strcmp(mode, "set_context") == 0)
		cs->mode = MODE_SET_CONTEXT;
	else if (strcmp(mode, "wait") == 0)
		cs->mode = MODE_WAIT;
	else if (strcmp(mode, "begin_wait") == 0)
		cs->mode = MODE_BEGIN_WAIT;
	else if (strcmp(mode, "abort_wait") == 0)
		cs->mode = MODE_ABORT_WAIT;
	else if (strcmp(mode, "failed_subxact") == 0)
		cs->mode = MODE_FAILED_SUBXACT;
	else
		elog(ERROR, "unknown mode \"%s\"", mode);
	PG_RETURN_VOID();
}

PG_FUNCTION_INFO_V1(wt_set_throw);
Datum
wt_set_throw(PG_FUNCTION_ARGS)
{
	get_consumer(PG_GETARG_INT32(1))->throws = PG_GETARG_BOOL(0);
	PG_RETURN_VOID();
}

PG_FUNCTION_INFO_V1(wt_set_log);
Datum
wt_set_log(PG_FUNCTION_ARGS)
{
	get_consumer(PG_GETARG_INT32(1))->log = PG_GETARG_BOOL(0);
	PG_RETURN_VOID();
}

PG_FUNCTION_INFO_V1(wt_set_context);
Datum
wt_set_context(PG_FUNCTION_ARGS)
{
	pgstat_set_wait_event_context((uint32) PG_GETARG_INT64(0));
	PG_RETURN_VOID();
}

PG_FUNCTION_INFO_V1(wt_set_interval_ns);
Datum
wt_set_interval_ns(PG_FUNCTION_ARGS)
{
	pgstat_set_wait_event_drain_interval(PG_GETARG_INT64(0));
	PG_RETURN_VOID();
}

/* ---- recording ---- */

/* One complete wait of the given event, context and duration. */
PG_FUNCTION_INFO_V1(wt_record);
Datum
wt_record(PG_FUNCTION_ARGS)
{
	pgstat_set_wait_event_context((uint32) PG_GETARG_INT64(1));

	/* call the slow paths directly, as the inline wrappers would */
	pgstat_wait_timing_begin_slow((uint32) PG_GETARG_INT64(0));
	pg_usleep(PG_GETARG_INT32(2));
	pgstat_wait_timing_end_slow();
	PG_RETURN_VOID();
}

/*
 * Discard the buffered records and any drain request, then record n
 * identical waits and report whether a drain has been requested.  All in
 * one call, so that no real wait can change the answer.
 */
PG_FUNCTION_INFO_V1(wt_record_n);
Datum
wt_record_n(PG_FUNCTION_ARGS)
{
	int			n = PG_GETARG_INT32(2);
	WaitEventLocalBuffer *buf = wait_event_report_state.buf;

	if (buf != NULL)
	{
		buf->count = 0;
		buf->dropped_count = 0;
		buf->dropped_ns = 0;
	}
	WaitEventDrainPending = false;

	pgstat_set_wait_event_context((uint32) PG_GETARG_INT64(1));
	for (int i = 0; i < n; i++)
	{
		pgstat_wait_timing_begin_slow((uint32) PG_GETARG_INT64(0));
		pg_usleep(PG_GETARG_INT32(3));
		pgstat_wait_timing_end_slow();
	}
	PG_RETURN_BOOL(WaitEventDrainPending);
}

/*
 * Like wt_record_n(), but run CHECK_FOR_INTERRUPTS() in the SAME C call, right
 * after recording.  If the records requested a drain, the interrupt serves it
 * here, deterministically: a CHECK_FOR_INTERRUPTS() that fell between two SQL
 * statements could otherwise have drained already, or not yet, depending on
 * load.  Returns the number of test records still buffered afterwards (zero if
 * the interrupt drained them).
 */
PG_FUNCTION_INFO_V1(wt_record_n_check);
Datum
wt_record_n_check(PG_FUNCTION_ARGS)
{
	int			n = PG_GETARG_INT32(2);
	WaitEventLocalBuffer *buf = wait_event_report_state.buf;

	if (buf != NULL)
	{
		buf->count = 0;
		buf->dropped_count = 0;
		buf->dropped_ns = 0;
	}
	WaitEventDrainPending = false;

	pgstat_set_wait_event_context((uint32) PG_GETARG_INT64(1));
	for (int i = 0; i < n; i++)
	{
		pgstat_wait_timing_begin_slow((uint32) PG_GETARG_INT64(0));
		pg_usleep(PG_GETARG_INT32(3));
		pgstat_wait_timing_end_slow();
	}

	CHECK_FOR_INTERRUPTS();

	PG_RETURN_INT32(buf != NULL ? count_test_records(buf) : -1);
}

/* A wait whose context is changed after it began; the record keeps the old. */
PG_FUNCTION_INFO_V1(wt_record_ctx_change);
Datum
wt_record_ctx_change(PG_FUNCTION_ARGS)
{
	pgstat_set_wait_event_context((uint32) PG_GETARG_INT64(1));
	pgstat_wait_timing_begin_slow((uint32) PG_GETARG_INT64(0));
	pgstat_set_wait_event_context((uint32) PG_GETARG_INT64(2));
	pg_usleep(PG_GETARG_INT32(3));
	pgstat_wait_timing_end_slow();
	PG_RETURN_VOID();
}

/*
 * A wait that is in flight while a drain runs.  The drain must not touch
 * the reported event or the in-flight state, and the wait must be recorded
 * when it ends.
 */
PG_FUNCTION_INFO_V1(wt_inflight_drain);
Datum
wt_inflight_drain(PG_FUNCTION_ARGS)
{
	WaitEventLocalBuffer *buf = wait_event_report_state.buf;
	uint32		code = (uint32) PG_GETARG_INT64(0);
	TupleDesc	tupdesc;
	Datum		values[3];
	bool		nulls[3] = {false, false, false};
	bool		before;
	bool		after;
	bool		start_kept;

	if (get_call_result_type(fcinfo, NULL, &tupdesc) != TYPEFUNC_COMPOSITE)
		elog(ERROR, "return type must be a row type");
	if (buf == NULL)
		elog(ERROR, "timing is not enabled");

	pgstat_set_wait_event_context((uint32) PG_GETARG_INT64(1));
	pgstat_report_wait_start(code);
	before = REPORTED_EVENT == code && buf->current_event == code;

	pgstat_drain_wait_events();

	after = REPORTED_EVENT == code && buf->current_event == code;
	start_kept = !INSTR_TIME_IS_ZERO(buf->wait_start);

	pg_usleep(PG_GETARG_INT32(2));
	pgstat_report_wait_end();

	values[0] = BoolGetDatum(before);
	values[1] = BoolGetDatum(after);
	values[2] = BoolGetDatum(start_kept);
	PG_RETURN_DATUM(HeapTupleGetDatum(heap_form_tuple(tupdesc, values, nulls)));
}

/*
 * Discard the buffered records and any drain request, then record one finished
 * wait through the public inlines, so that the next drain has a batch to hand
 * to the consumers.
 */
static void
record_finished_wait(uint32 code, uint32 ctx)
{
	WaitEventLocalBuffer *buf = wait_event_report_state.buf;

	buf->count = 0;
	buf->dropped_count = 0;
	buf->dropped_ns = 0;
	WaitEventDrainPending = false;

	pgstat_set_wait_event_context(ctx);
	pgstat_report_wait_start(code);
	pg_usleep(100);
	pgstat_report_wait_end();
}

/*
 * Sleep for at least the given time, and return the time slept in
 * nanoseconds.  A signal can cut pg_usleep() short, so look at the clock.
 */
static int64
sleep_at_least(int duration_us)
{
	instr_time	start;
	instr_time	slept;

	INSTR_TIME_SET_CURRENT(start);
	do
	{
		pg_usleep(duration_us);
		INSTR_TIME_SET_CURRENT(slept);
		INSTR_TIME_SUBTRACT(slept, start);
	} while (INSTR_TIME_GET_MICROSEC(slept) < duration_us);

	return INSTR_TIME_GET_NANOSEC(slept);
}

/*
 * A wait that is in flight while the buffer is resized.  A finished wait with
 * context finished_ctx is delivered by the drain inside the resize; a second
 * one with context ctx is in flight meanwhile.  The resize must leave the
 * reported event alone and carry the in-flight state over to the new buffer.
 * Then the second wait is ended and delivered; its duration must cover the
 * time slept before the resize.  If a consumer callback unregisters the last
 * consumer, no buffer is left, and only the reported event can be checked.
 */
PG_FUNCTION_INFO_V1(wt_resize_inflight);
Datum
wt_resize_inflight(PG_FUNCTION_ARGS)
{
	uint32		code = (uint32) PG_GETARG_INT64(0);
	WaitEventLocalBuffer *buf = wait_event_report_state.buf;
	ConsumerState *cs = get_consumer(1);
	int			seen_before = cs->nrecords;
	int64		wait_start_ns;
	int64		slept_ns;
	TupleDesc	tupdesc;
	Datum		values[5];
	bool		nulls[5] = {false, false, false, false, false};

	if (get_call_result_type(fcinfo, NULL, &tupdesc) != TYPEFUNC_COMPOSITE)
		elog(ERROR, "return type must be a row type");
	if (buf == NULL)
		elog(ERROR, "timing is not enabled");

	record_finished_wait(code, (uint32) PG_GETARG_INT64(1));

	pgstat_set_wait_event_context((uint32) PG_GETARG_INT64(2));
	pgstat_report_wait_start(code);
	wait_start_ns = INSTR_TIME_GET_NANOSEC(buf->wait_start);
	slept_ns = sleep_at_least(PG_GETARG_INT32(4));

	pgstat_set_wait_event_timing_enabled(true, PG_GETARG_INT32(3));

	values[0] = BoolGetDatum(REPORTED_EVENT == code);
	buf = wait_event_report_state.buf;
	if (buf != NULL)
	{
		values[1] = Int32GetDatum(buf->capacity);
		values[2] = Int64GetDatum((int64) buf->context);
		values[3] = BoolGetDatum(buf->current_event == code &&
								 INSTR_TIME_GET_NANOSEC(buf->wait_start) == wait_start_ns);
	}
	else
		nulls[1] = nulls[2] = nulls[3] = nulls[4] = true;

	pgstat_report_wait_end();
	pgstat_drain_wait_events();

	values[4] = BoolGetDatum(cs->nrecords == seen_before + 2 &&
							 cs->seen[seen_before + 1].duration_ns >= slept_ns);
	PG_RETURN_DATUM(HeapTupleGetDatum(heap_form_tuple(tupdesc, values, nulls)));
}

/*
 * A drain whose consumer callback waits itself (see MODE_WAIT and the modes
 * after it), run while a wait with context ctx is in flight (in_wait) or
 * without one.  The drain has a finished wait with context finished_ctx to
 * deliver.  It is an explicit one, or, with via_interrupts, one served by
 * CHECK_FOR_INTERRUPTS(); the latter needs a drain interval of zero.  An error
 * that escapes the callback is caught, and, with rollback, recovered from by
 * rolling back a subtransaction begun before the waits; otherwise the wait
 * goes on.
 *
 * Returns how often consumer 1 was called by the drain and how many waits it
 * began, the error, and then, as seen before the end of the wait, the reported
 * event (a test event number, 0 for none, -1 for any other) and whether the
 * wait is still in flight with its start and context.  The last column tells
 * whether the end of the wait left a record whose duration covers the time
 * slept before the drain; null means that it left no record.
 */
PG_FUNCTION_INFO_V1(wt_drain_callback_wait);
Datum
wt_drain_callback_wait(PG_FUNCTION_ARGS)
{
	uint32		code = (uint32) PG_GETARG_INT64(0);
	uint32		ctx = (uint32) PG_GETARG_INT64(2);
	bool		in_wait = PG_GETARG_BOOL(3);
	bool		via_interrupts = PG_GETARG_BOOL(4);
	bool		rollback = PG_GETARG_BOOL(5);
	WaitEventLocalBuffer *buf = wait_event_report_state.buf;
	ConsumerState *cs = get_consumer(1);
	int			callbacks_before = cs->callbacks;
	int			waits_before = cs->waits;
	int64		wait_start_ns = 0;
	int64		slept_ns = 0;
	uint32		reported;
	MemoryContext oldcontext = CurrentMemoryContext;
	ResourceOwner oldowner = CurrentResourceOwner;
	ErrorData  *edata = NULL;
	TupleDesc	tupdesc;
	Datum		values[6];
	bool		nulls[6] = {false, false, false, false, false, true};

	if (get_call_result_type(fcinfo, NULL, &tupdesc) != TYPEFUNC_COMPOSITE)
		elog(ERROR, "return type must be a row type");
	if (buf == NULL)
		elog(ERROR, "timing is not enabled");

	if (rollback)
	{
		BeginInternalSubTransaction(NULL);
		MemoryContextSwitchTo(oldcontext);
	}

	record_finished_wait(code, (uint32) PG_GETARG_INT64(1));

	pgstat_set_wait_event_context(ctx);
	if (in_wait)
	{
		pgstat_report_wait_start(code);
		wait_start_ns = INSTR_TIME_GET_NANOSEC(buf->wait_start);
		slept_ns = sleep_at_least(1000);
	}

	PG_TRY();
	{
		if (via_interrupts)
			CHECK_FOR_INTERRUPTS();
		else
			pgstat_drain_wait_events();

		if (rollback)
			elog(ERROR, "no error escaped the drain");
	}
	PG_CATCH();
	{
		MemoryContextSwitchTo(oldcontext);
		edata = CopyErrorData();
		FlushErrorState();
		if (rollback)
		{
			RollbackAndReleaseCurrentSubTransaction();
			MemoryContextSwitchTo(oldcontext);
			CurrentResourceOwner = oldowner;
		}
	}
	PG_END_TRY();

	reported = REPORTED_EVENT;
	values[0] = Int32GetDatum(cs->callbacks - callbacks_before);
	values[1] = Int32GetDatum(cs->waits - waits_before);
	if (reported == 0)
		values[3] = Int32GetDatum(0);
	else if (test_event_index(reported) != 0)
		values[3] = Int32GetDatum(test_event_index(reported));
	else
		values[3] = Int32GetDatum(-1);
	values[4] = BoolGetDatum(in_wait && buf->current_event == code &&
							 buf->current_context == ctx &&
							 INSTR_TIME_GET_NANOSEC(buf->wait_start) == wait_start_ns);

	if (in_wait)
		pgstat_report_wait_end();

	/* the drain emptied the buffer, so any test record is from that end */
	for (int i = 0; i < buf->count; i++)
	{
		if (test_event_index(buf->records[i].wait_event_info))
		{
			values[5] = BoolGetDatum(buf->records[i].duration_ns >= slept_ns);
			nulls[5] = false;
		}
	}

	if (edata)
		values[2] = CStringGetTextDatum(edata->message);
	else
		nulls[2] = true;
	PG_RETURN_DATUM(HeapTupleGetDatum(heap_form_tuple(tupdesc, values, nulls)));
}

/*
 * An aborted wait leaves no record and clears the in-flight state; an end
 * with no matching start is ignored.
 */
PG_FUNCTION_INFO_V1(wt_abort_check);
Datum
wt_abort_check(PG_FUNCTION_ARGS)
{
	WaitEventLocalBuffer *buf = wait_event_report_state.buf;
	uint32		code = (uint32) PG_GETARG_INT64(0);
	TupleDesc	tupdesc;
	Datum		values[4];
	bool		nulls[4] = {false, false, false, false};
	int			n0;

	if (get_call_result_type(fcinfo, NULL, &tupdesc) != TYPEFUNC_COMPOSITE)
		elog(ERROR, "return type must be a row type");
	if (buf == NULL)
		elog(ERROR, "timing is not enabled");

	n0 = count_test_records(buf);
	pgstat_set_wait_event_context((uint32) PG_GETARG_INT64(1));
	pgstat_wait_timing_begin_slow(code);
	values[0] = BoolGetDatum(buf->current_event == code);
	pgstat_report_wait_end_abort();
	values[1] = BoolGetDatum(buf->current_event == 0 &&
							 INSTR_TIME_IS_ZERO(buf->wait_start));
	pgstat_wait_timing_end_slow();	/* no matching start */
	values[2] = Int32GetDatum(count_test_records(buf) - n0);
	values[3] = BoolGetDatum(buf->current_event == 0);
	PG_RETURN_DATUM(HeapTupleGetDatum(heap_form_tuple(tupdesc, values, nulls)));
}

/*
 * Record one wait through the PUBLIC inline wrappers pgstat_report_wait_start()
 * and pgstat_report_wait_end(), not the slow paths directly.  This exercises
 * the timing branch folded into the ordinary reporting functions.  Discards
 * the buffer first so the count is exact.  Returns whether the reported wait
 * event was cleared by the end (it always must be).
 */
PG_FUNCTION_INFO_V1(wt_record_public);
Datum
wt_record_public(PG_FUNCTION_ARGS)
{
	WaitEventLocalBuffer *buf = wait_event_report_state.buf;
	uint32		code = (uint32) PG_GETARG_INT64(0);

	if (buf != NULL)
	{
		buf->count = 0;
		buf->dropped_count = 0;
		buf->dropped_ns = 0;
	}
	WaitEventDrainPending = false;

	pgstat_set_wait_event_context((uint32) PG_GETARG_INT64(1));
	pgstat_report_wait_start(code);
	pg_usleep(PG_GETARG_INT32(2));
	pgstat_report_wait_end();

	PG_RETURN_BOOL(*(volatile uint32 *) my_wait_event_info == 0);
}

/*
 * Drive pgstat_report_wait_start() and then pgstat_report_wait_end_abort().
 * The start both reports the event and begins timing; the abort must clear the
 * reported event and forget the in-flight timing without appending a record.
 * All in one C call, so no real wait can intervene.
 */
PG_FUNCTION_INFO_V1(wt_abort_public_check);
Datum
wt_abort_public_check(PG_FUNCTION_ARGS)
{
	WaitEventLocalBuffer *buf = wait_event_report_state.buf;
	uint32		code = (uint32) PG_GETARG_INT64(0);
	TupleDesc	tupdesc;
	Datum		values[3];
	bool		nulls[3] = {false, false, false};
	int			n0;

	if (get_call_result_type(fcinfo, NULL, &tupdesc) != TYPEFUNC_COMPOSITE)
		elog(ERROR, "return type must be a row type");
	if (buf == NULL)
		elog(ERROR, "timing is not enabled");

	n0 = count_test_records(buf);
	pgstat_set_wait_event_context((uint32) PG_GETARG_INT64(1));
	pgstat_report_wait_start(code);
	values[0] = BoolGetDatum(*(volatile uint32 *) my_wait_event_info == code &&
							 buf->current_event == code);
	pgstat_report_wait_end_abort();
	values[1] = BoolGetDatum(*(volatile uint32 *) my_wait_event_info == 0 &&
							 buf->current_event == 0 &&
							 INSTR_TIME_IS_ZERO(buf->wait_start));
	values[2] = Int32GetDatum(count_test_records(buf) - n0);
	PG_RETURN_DATUM(HeapTupleGetDatum(heap_form_tuple(tupdesc, values, nulls)));
}

/*
 * errno across the public reporting inlines.  Callers look at errno after
 * pgstat_report_wait_end() (for example to retry on EINTR), so the timed slow
 * paths must leave it unchanged, whatever the clock source.  Sets errno
 * before pgstat_report_wait_start() and again before pgstat_report_wait_end()
 * (the wait in between, pg_usleep(), may change it), and reports whether
 * each call left it as it was, and whether the TSC is the clock in use, so
 * that the expected output shows which clock path ran.  All in one C call.
 */
PG_FUNCTION_INFO_V1(wt_errno_check);
Datum
wt_errno_check(PG_FUNCTION_ARGS)
{
	uint32		code = (uint32) PG_GETARG_INT64(0);
	TupleDesc	tupdesc;
	Datum		values[3];
	bool		nulls[3] = {false, false, false};
	bool		kept_by_start;
	bool		kept_by_end;

	if (get_call_result_type(fcinfo, NULL, &tupdesc) != TYPEFUNC_COMPOSITE)
		elog(ERROR, "return type must be a row type");
	if (wait_event_report_state.buf == NULL)
		elog(ERROR, "timing is not enabled");

	errno = EINTR;
	pgstat_report_wait_start(code);
	kept_by_start = (errno == EINTR);
	pg_usleep(PG_GETARG_INT32(1));
	errno = EINTR;
	pgstat_report_wait_end();
	kept_by_end = (errno == EINTR);

	values[0] = BoolGetDatum(timing_tsc_enabled);
	values[1] = BoolGetDatum(kept_by_start);
	values[2] = BoolGetDatum(kept_by_end);
	PG_RETURN_DATUM(HeapTupleGetDatum(heap_form_tuple(tupdesc, values, nulls)));
}

/* ---- draining ---- */

PG_FUNCTION_INFO_V1(wt_drain);
Datum
wt_drain(PG_FUNCTION_ARGS)
{
	pgstat_drain_wait_events();
	PG_RETURN_VOID();
}

PG_FUNCTION_INFO_V1(wt_check_interrupts);
Datum
wt_check_interrupts(PG_FUNCTION_ARGS)
{
	CHECK_FOR_INTERRUPTS();
	PG_RETURN_VOID();
}

/*
 * Discard the buffer contents, drain, and return how many consumer
 * callbacks that provoked (none are expected: an empty buffer is not
 * delivered).
 */
PG_FUNCTION_INFO_V1(wt_drain_empty);
Datum
wt_drain_empty(PG_FUNCTION_ARGS)
{
	WaitEventLocalBuffer *buf = wait_event_report_state.buf;
	int			before = 0;
	int			after = 0;

	init_consumers();
	if (buf != NULL)
	{
		buf->count = 0;
		buf->dropped_count = 0;
		buf->dropped_ns = 0;
	}
	for (int i = 0; i < NUM_CONSUMERS; i++)
		before += consumers[i].raw_callbacks;
	pgstat_drain_wait_events();
	for (int i = 0; i < NUM_CONSUMERS; i++)
		after += consumers[i].raw_callbacks;
	PG_RETURN_INT32(after - before);
}

/*
 * Drain, catching any error a consumer raises, and report the buffer state
 * right afterwards (the raw record count, not only test records).
 */
PG_FUNCTION_INFO_V1(wt_drain_catch);
Datum
wt_drain_catch(PG_FUNCTION_ARGS)
{
	MemoryContext oldcxt = CurrentMemoryContext;
	char	   *msg = NULL;
	WaitEventLocalBuffer *buf;
	TupleDesc	tupdesc;
	Datum		values[3];
	bool		nulls[3] = {false, false, false};

	if (get_call_result_type(fcinfo, NULL, &tupdesc) != TYPEFUNC_COMPOSITE)
		elog(ERROR, "return type must be a row type");

	PG_TRY();
	{
		pgstat_drain_wait_events();
	}
	PG_CATCH();
	{
		ErrorData  *edata;

		MemoryContextSwitchTo(oldcxt);
		edata = CopyErrorData();
		FlushErrorState();
		msg = edata->message;
	}
	PG_END_TRY();

	buf = wait_event_report_state.buf;
	if (msg)
		values[0] = CStringGetTextDatum(msg);
	else
		nulls[0] = true;
	values[1] = Int32GetDatum(buf ? buf->count : -1);
	values[2] = BoolGetDatum(buf ? buf->draining : false);
	PG_RETURN_DATUM(HeapTupleGetDatum(heap_form_tuple(tupdesc, values, nulls)));
}

/*
 * Undo what wt_stall_recover() changed, on every way out of it: put the drain
 * triggers back, and drop whatever is still buffered together with the
 * request, so that a build that leaves the request stalled does not hand it
 * on to later tests.  Then raise InterruptPending: wt_stall_recover() clears
 * it after the caught error, and a signal that arrived just before that has
 * its own pending flag still set; the next CHECK_FOR_INTERRUPTS() serves it.
 * With nothing pending that costs one empty pass.
 */
static void
stall_cleanup(int high_water, int64 drain_interval_ns)
{
	WaitEventLocalBuffer *buf = wait_event_report_state.buf;

	if (buf != NULL)
	{
		buf->high_water = high_water;
		buf->drain_interval_ns = drain_interval_ns;
		buf->count = 0;
		buf->dropped_count = 0;
		buf->dropped_ns = 0;
	}
	WaitEventDrainPending = false;
	InterruptPending = true;
}

/*
 * A drain request stalled by an error, and its recovery.
 *
 * ProcessInterrupts() clears InterruptPending at its top and serves a
 * requested drain on its last line.  A query cancel raised in between leaves
 * the request set and InterruptPending clear.  This function records n waits,
 * enough to request a drain, raises a query cancel inside
 * CHECK_FOR_INTERRUPTS() and catches it, so producing that state, and then
 * recovers in one of two ways:
 *
 * - via_subxact: the cancel is raised inside an internal subtransaction, which
 *   is rolled back, as in a PL/pgSQL exception block.  The abort must raise
 *   InterruptPending again.  Both drain triggers are frozen before the
 *   cancel, so that no wait end (nor a real wait during the abort) can re-arm
 *   the request instead.
 *
 * - otherwise: the error is caught without any abort, and one more test wait
 *   is recorded.  The buffer is above the high-water mark, so the end of that
 *   wait must re-arm the request.
 *
 * Then CHECK_FOR_INTERRUPTS() runs once more.  Returns whether the request
 * was still pending after the error, whether the recovery re-armed it (or it
 * was served already), and how many test records consumer 1 was handed in
 * this call.  It all happens in one call, so no statement boundary can serve
 * the drain in between.  Whatever happened, no request and no test record is
 * left behind (see stall_cleanup()).
 */
PG_FUNCTION_INFO_V1(wt_stall_recover);
Datum
wt_stall_recover(PG_FUNCTION_ARGS)
{
	uint32		code = (uint32) PG_GETARG_INT64(0);
	uint32		ctx = (uint32) PG_GETARG_INT64(1);
	int			n = PG_GETARG_INT32(2);
	int			duration_us = PG_GETARG_INT32(3);
	bool		via_subxact = PG_GETARG_BOOL(4);
	WaitEventLocalBuffer *buf = wait_event_report_state.buf;
	ConsumerState *cs = get_consumer(1);
	MemoryContext oldcontext = CurrentMemoryContext;
	ResourceOwner oldowner = CurrentResourceOwner;
	ErrorData  *edata = NULL;
	bool		pending_after_error = false;
	bool		rearmed;
	int			saved_high_water;
	int64		saved_interval;
	int			seen_before;
	TupleDesc	tupdesc;
	Datum		values[3];
	bool		nulls[3] = {false, false, false};

	if (get_call_result_type(fcinfo, NULL, &tupdesc) != TYPEFUNC_COMPOSITE)
		elog(ERROR, "return type must be a row type");
	if (buf == NULL)
		elog(ERROR, "timing is not enabled");
	if (!cs->registered)
		elog(ERROR, "consumer 1 is not registered");

	saved_high_water = buf->high_water;
	saved_interval = buf->drain_interval_ns;

	/*
	 * The canonical sequence, as in PL/pgSQL's exec_stmt_block() and
	 * PL/Python's PLy_spi_subtransaction_begin()/_abort().  The
	 * subtransaction starts before the waits are recorded, so that nothing it
	 * runs can serve their drain request early.
	 */
	if (via_subxact)
	{
		BeginInternalSubTransaction(NULL);
		/* run inside the function's memory context */
		MemoryContextSwitchTo(oldcontext);
	}

	/*
	 * Nothing from here on delivers records before the final
	 * CHECK_FOR_INTERRUPTS() (there is no other one, and no explicit drain),
	 * so the growth of the consumer's count is what that one delivered.  The
	 * count saturates at MAX_SEEN; callers reset it first.
	 */
	seen_before = cs->nrecords;

	PG_TRY();
	{
		/* request a drain, from an empty buffer, as wt_record_n() does */
		buf->count = 0;
		buf->dropped_count = 0;
		buf->dropped_ns = 0;
		WaitEventDrainPending = false;

		pgstat_set_wait_event_context(ctx);
		for (int i = 0; i < n; i++)
		{
			pgstat_wait_timing_begin_slow(code);
			pg_usleep(duration_us);
			pgstat_wait_timing_end_slow();
		}
		if (!WaitEventDrainPending)
			elog(ERROR, "%d waits did not request a drain", n);

		if (via_subxact)
		{
			buf->high_water = PG_INT32_MAX;
			buf->drain_interval_ns = PG_INT64_MAX;
		}

		/* what a cancel signal does, see StatementCancelHandler() */
		QueryCancelPending = true;
		InterruptPending = true;
		CHECK_FOR_INTERRUPTS();

		/* not reached, unless the cancel was held off */
		if (via_subxact)
		{
			ReleaseCurrentSubTransaction();
			MemoryContextSwitchTo(oldcontext);
			CurrentResourceOwner = oldowner;
		}
	}
	PG_CATCH();
	{
		/*
		 * Without a subtransaction the error is only caught.  That is
		 * acceptable here, because the cancel leaves nothing to clean up at
		 * this point: nothing since PG_TRY() acquired a lock, an LWLock or a
		 * buffer pin, or changed the memory context or resource owner;
		 * ProcessInterrupts() acquires nothing before it raises the error
		 * (LockErrorCleanup() has nothing to undo, as no lock wait is in
		 * progress); the error data lives in ErrorContext, which
		 * FlushErrorState() resets; and errfinish() reset the interrupt
		 * hold-off counts to the zero they had at this call.
		 */
		MemoryContextSwitchTo(oldcontext);
		edata = CopyErrorData();
		FlushErrorState();

		pending_after_error = WaitEventDrainPending;

		/*
		 * ProcessInterrupts() cleared InterruptPending before it raised the
		 * error, so it is clear now unless a signal arrived since.  Clear it
		 * in any case, so that the recovery starts from the stalled state;
		 * stall_cleanup() raises it again for such a signal.
		 */
		InterruptPending = false;

		if (via_subxact)
		{
			/* AbortSubTransaction() calls pgstat_report_wait_end_abort() */
			RollbackAndReleaseCurrentSubTransaction();
			MemoryContextSwitchTo(oldcontext);
			CurrentResourceOwner = oldowner;
		}
	}
	PG_END_TRY();

	/* only the query cancel provoked above is expected */
	if (edata == NULL)
	{
		stall_cleanup(saved_high_water, saved_interval);
		elog(ERROR, "query cancel was not raised");
	}
	if (edata->sqlerrcode != ERRCODE_QUERY_CANCELED)
	{
		stall_cleanup(saved_high_water, saved_interval);
		ReThrowError(edata);
	}
	FreeErrorData(edata);

	if (!via_subxact)
	{
		pgstat_wait_timing_begin_slow(code);
		pg_usleep(duration_us);
		pgstat_wait_timing_end_slow();
	}

	/*
	 * Re-armed, or already served: nothing in between is known to run
	 * CHECK_FOR_INTERRUPTS(), but a drain served there would count as well.
	 */
	rearmed = InterruptPending || !WaitEventDrainPending;

	CHECK_FOR_INTERRUPTS();

	values[0] = BoolGetDatum(pending_after_error);
	values[1] = BoolGetDatum(rearmed);
	values[2] = Int32GetDatum(cs->nrecords - seen_before);

	stall_cleanup(saved_high_water, saved_interval);

	PG_RETURN_DATUM(HeapTupleGetDatum(heap_form_tuple(tupdesc, values, nulls)));
}

/* ---- observation ---- */

PG_FUNCTION_INFO_V1(wt_reset_seen);
Datum
wt_reset_seen(PG_FUNCTION_ARGS)
{
	init_consumers();
	for (int i = 0; i < NUM_CONSUMERS; i++)
	{
		ConsumerState *cs = &consumers[i];

		cs->raw_callbacks = 0;
		cs->callbacks = 0;
		cs->nrecords = 0;
		cs->dropped_count = 0;
		cs->dropped_ns = 0;
		cs->buffer_alive = true;
	}
	PG_RETURN_VOID();
}

PG_FUNCTION_INFO_V1(wt_seen);
Datum
wt_seen(PG_FUNCTION_ARGS)
{
	ConsumerState *cs = get_consumer(PG_GETARG_INT32(0));
	TupleDesc	tupdesc;
	Datum		values[5];
	bool		nulls[5] = {false, false, false, false, false};

	if (get_call_result_type(fcinfo, NULL, &tupdesc) != TYPEFUNC_COMPOSITE)
		elog(ERROR, "return type must be a row type");

	values[0] = Int32GetDatum(cs->callbacks);
	values[1] = Int32GetDatum(cs->nrecords);
	values[2] = Int64GetDatum((int64) cs->dropped_count);
	values[3] = BoolGetDatum(cs->dropped_ns > 0);
	values[4] = BoolGetDatum(cs->buffer_alive);

	PG_RETURN_DATUM(HeapTupleGetDatum(heap_form_tuple(tupdesc, values, nulls)));
}

PG_FUNCTION_INFO_V1(wt_seen_records);
Datum
wt_seen_records(PG_FUNCTION_ARGS)
{
	ConsumerState *cs = get_consumer(PG_GETARG_INT32(0));
	ReturnSetInfo *rsinfo = (ReturnSetInfo *) fcinfo->resultinfo;

	InitMaterializedSRF(fcinfo, 0);

	for (int i = 0; i < cs->nrecords; i++)
	{
		Datum		values[4];
		bool		nulls[4] = {false, false, false, false};

		values[0] = Int32GetDatum(test_event_index(cs->seen[i].wait_event_info));
		values[1] = Int64GetDatum((int64) cs->seen[i].context);
		values[2] = BoolGetDatum(cs->seen[i].duration_ns > 0);
		values[3] = BoolGetDatum(i == 0 ||
								 cs->seen[i].end_ns >= cs->seen[i - 1].end_ns);
		tuplestore_putvalues(rsinfo->setResult, rsinfo->setDesc, values, nulls);
	}

	return (Datum) 0;
}

/*
 * State of the core buffer.  Only test events are counted, so that real
 * waits recorded meanwhile do not show.
 */
PG_FUNCTION_INFO_V1(wt_buffer);
Datum
wt_buffer(PG_FUNCTION_ARGS)
{
	WaitEventLocalBuffer *buf = wait_event_report_state.buf;
	TupleDesc	tupdesc;
	Datum		values[5];
	bool		nulls[5] = {false, false, false, false, false};

	if (get_call_result_type(fcinfo, NULL, &tupdesc) != TYPEFUNC_COMPOSITE)
		elog(ERROR, "return type must be a row type");

	values[0] = BoolGetDatum(buf != NULL);
	values[1] = Int32GetDatum(count_test_records(buf));
	values[2] = BoolGetDatum(buf ? buf->draining : false);
	values[3] = BoolGetDatum(WaitEventDrainPending);
	values[4] = BoolGetDatum(buf ? test_event_index(buf->current_event) != 0 : false);

	PG_RETURN_DATUM(HeapTupleGetDatum(heap_form_tuple(tupdesc, values, nulls)));
}
