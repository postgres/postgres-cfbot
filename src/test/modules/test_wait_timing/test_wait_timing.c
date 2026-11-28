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
 * pgstat_report_wait_end_abort().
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
 * - Functions that need an exact buffer state (wt_record_n, wt_drain_empty)
 *   discard the buffer contents first, inside the same call that then
 *   records, so no real wait can intervene.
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
#include "funcapi.h"
#include "miscadmin.h"
#include "utils/builtins.h"
#include "utils/tuplestore.h"
#include "utils/wait_event.h"
#include "utils/wait_event_timing.h"

PG_MODULE_MAGIC;

#define NUM_EVENTS		4
#define NUM_CONSUMERS	3
#define MAX_SEEN		256

typedef enum ConsumerMode
{
	MODE_NONE,
	MODE_UNREGISTER_SELF,		/* unregister this consumer from its callback */
	MODE_UNREGISTER_ALL,		/* unregister every test consumer */
	MODE_REGISTER_THIRD			/* register consumer 3 from the callback */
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
 * the in-flight state, and the wait must be recorded when it ends.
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
	pgstat_wait_timing_begin_slow(code);
	before = buf->current_event == code;

	pgstat_drain_wait_events();

	after = buf->current_event == code;
	start_kept = !INSTR_TIME_IS_ZERO(buf->wait_start);

	pg_usleep(PG_GETARG_INT32(2));
	pgstat_wait_timing_end_slow();

	values[0] = BoolGetDatum(before);
	values[1] = BoolGetDatum(after);
	values[2] = BoolGetDatum(start_kept);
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
