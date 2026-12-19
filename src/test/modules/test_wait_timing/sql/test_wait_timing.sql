-- Tests for the local wait event buffer and its drain.
--
-- Once timing is enabled the backend also records its own real waits (such
-- as waiting for the next client command), whenever they happen.  So this
-- test never injects raw wait event numbers and never counts raw records:
-- it injects waits under dedicated custom wait events (test_wait_timing_1 ..
-- _4, see wt_code()), which cannot collide with a core event, and the test
-- consumers and wt_buffer() ignore every other record.  The results below
-- therefore do not depend on timing or load.  Checks that need an exact
-- buffer state run inside one C call (see test_wait_timing.c).
--
-- To keep the scenarios load-independent, all but the dedicated overflow and
-- high-water tests use a large capacity, so incidental real waits cannot fill
-- the buffer and provoke an unexpected drain; a large time trigger (set just
-- below) keeps the elapsed wall time between statements from draining either.

-- With cache discarding, a statement can perform thousands of real waits for
-- reading the relation map.  They would fill the buffer and request drains
-- between the statements, so turn it off here.
SET debug_discard_caches = 0;

CREATE EXTENSION test_wait_timing;

CREATE FUNCTION dump_buffer() RETURNS text LANGUAGE sql AS
$$ SELECT format('allocated=%s buffered=%s draining=%s in_flight=%s',
                 allocated, buffered, draining, in_flight)
   FROM wt_buffer() $$;

-- what consumer c has been handed
CREATE FUNCTION dump_seen(c int DEFAULT 1) RETURNS text LANGUAGE sql AS
$$ SELECT format('c%s: callbacks=%s records=%s', c, callbacks, records)
   FROM wt_seen(c) $$;

CREATE FUNCTION dump_records(c int DEFAULT 1) RETURNS text LANGUAGE sql AS
$$ SELECT coalesce(string_agg(format('%s/%s/%s/%s', event, context,
                                     duration_ok, end_ns_ordered), ' '), '(none)')
   FROM wt_seen_records(c) $$;

CREATE FUNCTION dump_all_seen() RETURNS text LANGUAGE sql AS
$$ SELECT string_agg(dump_seen(c), '; ' ORDER BY c) FROM generate_series(1, 3) c $$;

-- The custom events exist, are distinct, and belong to the Extension class.
SELECT count(DISTINCT wt_code(n)) AS distinct_codes,
       bool_and((wt_code(n) >> 24) = 7) AS extension_class
  FROM generate_series(1, 4) n;

-- A huge time trigger keeps the drains below under the test's control.
SELECT wt_set_interval_ns(1000000000000000);

-- Disabled by default: no buffer, and timed waits leave no trace.
SELECT dump_buffer();
SELECT wt_record(wt_code(1), 0, 100);
SELECT dump_seen();

-- Enable, record completed waits, drain: exactly those records arrive, each
-- with the context in force when its wait started, in order.  A context
-- changed after the wait began must not affect its record.
SELECT wt_enable(2048);
SELECT dump_buffer();
SELECT wt_reset_seen();
SELECT wt_record(wt_code(1), 111, 1000);
SELECT wt_record(wt_code(2), 222, 1000);
SELECT wt_record(wt_code(3), 333, 1000);
SELECT wt_record_ctx_change(wt_code(4), 444, 555, 1000);
SELECT 'four buffered: ' || dump_buffer();
SELECT wt_drain();
SELECT dump_seen();
SELECT dump_records();
SELECT dump_buffer();

-- Draining an empty buffer calls no consumer.
SELECT wt_drain_empty() AS consumer_calls;
SELECT wt_reset_seen();
SELECT wt_drain();
SELECT dump_seen();

-- A wait in flight survives a drain: the drain leaves the reported event and
-- the in-flight state alone, and the wait is recorded when it ends, with its
-- full duration.
SELECT wt_reset_seen();
SELECT * FROM wt_inflight_drain(wt_code(1), 77, 1000);
SELECT wt_drain();
SELECT dump_seen();
SELECT dump_records();

-- An aborted wait leaves no record, and its in-flight state is forgotten;
-- an end with no matching start is ignored.
SELECT * FROM wt_abort_check(wt_code(2), 666);
SELECT wt_disable();

-- The public reporting inlines feed the buffer too: a wait recorded through
-- pgstat_report_wait_start()/pgstat_report_wait_end() arrives like any other,
-- and pgstat_report_wait_end_abort() clears the reported event (checked inside
-- the C call) without appending a record.
SELECT wt_enable(2048);
SELECT wt_reset_seen();
SELECT wt_record_public(wt_code(1), 88, 1000) AS reported_cleared;
SELECT wt_drain();
SELECT dump_seen();
SELECT dump_records();
SELECT * FROM wt_abort_public_check(wt_code(2), 99);
SELECT wt_disable();

-- A wait in flight survives a buffer resize as well.  The resize delivers the
-- finished wait (context 7), whose callback sets another context tag, 99.  The
-- new buffer keeps that tag and the wait in flight, which is recorded with the
-- context of its start (42) and a duration that covers the time slept before
-- the resize.
SELECT wt_enable(2048);
SELECT wt_set_mode(1, 'set_context');
SELECT wt_reset_seen();
SELECT * FROM wt_resize_inflight(wt_code(1), 7, 42, 4096, 10000);
SELECT dump_seen();
SELECT dump_records();

-- The same, but the drain inside the resize makes the callback unregister the
-- last consumer: no buffer is left, and the wait in flight is not recorded.
-- Timing can then be enabled again, and works.
SELECT wt_set_mode(1, 'unregister_self');
SELECT wt_reset_seen();
SELECT * FROM wt_resize_inflight(wt_code(1), 8, 43, 2048, 100);
SELECT dump_records();
SELECT dump_buffer();
SELECT wt_set_mode(1, 'none');
SELECT wt_enable(2048);
SELECT wt_reset_seen();
SELECT wt_record_public(wt_code(1), 9, 100) AS reported_cleared;
SELECT wt_drain();
SELECT dump_records();

-- A consumer that waits itself, while the drain runs in the middle of another
-- wait: right after the drain the event of the outer wait is reported again.
-- Both waits around the drain are delivered; the callback's own wait (event 4)
-- is not recorded.  First with an explicit drain, then with one served by
-- CHECK_FOR_INTERRUPTS(), which a zero interval makes the finished wait
-- request.
SELECT wt_set_mode(1, 'wait');
SELECT wt_reset_seen();
SELECT * FROM wt_drain_callback_wait(wt_code(1), 71, 72);
SELECT wt_drain();
SELECT dump_records();
SELECT wt_reset_seen();
SELECT wt_set_interval_ns(0);
SELECT * FROM wt_drain_callback_wait(wt_code(1), 73, 74, via_interrupts => true);
SELECT wt_set_interval_ns(1000000000000000);
SELECT wt_drain();
SELECT dump_records();

-- The same with a callback whose own wait is cut short by an error that does
-- not leave the callback: pgstat_report_wait_end_abort(), called directly or by
-- the rollback of the callback's subtransaction, must not forget the outer
-- wait.
SELECT wt_set_mode(1, 'abort_wait');
SELECT wt_reset_seen();
SELECT * FROM wt_drain_callback_wait(wt_code(1), 75, 76);
SELECT wt_drain();
SELECT dump_records();
SELECT wt_set_mode(1, 'failed_subxact');
SELECT wt_reset_seen();
SELECT * FROM wt_drain_callback_wait(wt_code(1), 77, 78);
SELECT wt_drain();
SELECT dump_records();

-- A consumer error that leaves the callback in the middle of its own wait: the
-- reported event is again what it was before the drain, nothing without an
-- outer wait, else the outer event.  If the error is only caught, the outer
-- wait is still in flight, and is recorded when it ends (context 81).  If a
-- subtransaction around the outer wait is rolled back, that wait is over: no
-- event is reported, and it leaves no record.
SELECT wt_set_mode(1, 'begin_wait');
SELECT wt_set_throw(true);
SELECT wt_reset_seen();
SELECT * FROM wt_drain_callback_wait(wt_code(1), 79, 0, in_wait => false);
SELECT * FROM wt_drain_callback_wait(wt_code(1), 80, 81);
SELECT wt_set_throw(false);
SELECT wt_set_mode(1, 'none');
SELECT wt_drain();
SELECT dump_records();
SELECT wt_set_mode(1, 'begin_wait');
SELECT wt_set_throw(true);
SELECT wt_reset_seen();
SELECT * FROM wt_drain_callback_wait(wt_code(1), 82, 83, rollback => true);
SELECT wt_set_throw(false);
SELECT wt_set_mode(1, 'none');
SELECT wt_drain();
SELECT dump_records();
SELECT wt_disable();

-- Overflow: records beyond capacity are counted, and their time is kept.
-- (Real waits may add to the dropped count, hence the comparison.)
SELECT wt_enable(16);
SELECT wt_reset_seen();
SELECT 'drain_requested=' || wt_record_n(wt_code(1), 7, 20, 100);
SELECT wt_drain();
SELECT dump_seen();
SELECT dropped_count >= 4 AS dropped_at_least_4, dropped_ns_positive FROM wt_seen();
SELECT wt_disable();

-- High-water mark: a drain is requested only above it.  CHECK_FOR_INTERRUPTS()
-- runs in the same C call as the records (wt_record_n_check), so whether the
-- pending drain is served is deterministic: below the mark nothing is drained
-- and the records stay; above it the interrupt empties the buffer.
-- The records left below the mark are delivered by an explicit drain before
-- the counters are reset.  Otherwise they would be delivered by whatever real
-- wait next crosses the mark, which may come before or after the reset
-- (the backend need not wait for its next command if it is already buffered).
SELECT wt_enable(16);
SELECT wt_reset_seen();
SELECT wt_record_n_check(wt_code(1), 8, 11, 100) AS below_high_water_buffered;
SELECT wt_drain();
SELECT wt_reset_seen();
SELECT wt_record_n_check(wt_code(1), 8, 13, 100) AS above_high_water_buffered;
SELECT dump_seen();
SELECT wt_disable();

-- Time trigger: with a zero interval a single wait requests a drain, served
-- here by the in-call CHECK_FOR_INTERRUPTS().
SELECT wt_enable(2048);
SELECT wt_reset_seen();
SELECT wt_set_interval_ns(0);
SELECT wt_record_n_check(wt_code(1), 9, 1, 100) AS buffered_after_check;
SELECT dump_seen();
SELECT wt_set_interval_ns(1000000000000000);
SELECT wt_disable();

-- A drain request stalled by an error.  ProcessInterrupts() serves a
-- requested drain on its last line, so a query cancel raised before that
-- line leaves the request set and InterruptPending clear, and nothing would
-- serve it until some unrelated interrupt.  wt_stall_recover() records 12
-- waits (the high-water mark for capacity 16), raises and catches such a
-- cancel, recovers, and runs CHECK_FOR_INTERRUPTS() again, all in one call.
-- The first call recovers by rolling back an internal subtransaction, whose
-- abort must raise InterruptPending again (both drain triggers are frozen, so
-- no wait end can do it instead).  The second only catches the error and
-- records one more wait, whose end must re-arm.  Either way the records are
-- then delivered: the 12, plus the extra wait in the second call.
SELECT wt_enable(16);
SELECT wt_reset_seen();
SELECT * FROM wt_stall_recover(wt_code(1), 13, 12, 100, true);
SELECT * FROM wt_stall_recover(wt_code(1), 14, 12, 100, false);
SELECT wt_disable();

-- A consumer that raises ERROR must not wedge the buffer: the batch is
-- discarded, the buffer is emptied and not draining, recording works again.
SELECT wt_enable(2048);
SELECT wt_reset_seen();
SELECT wt_set_throw(true);
SELECT 'drain_requested=' || wt_record_n(wt_code(1), 10, 3, 100);
SELECT * FROM wt_drain_catch();
SELECT 'consumer saw the batch: ' || dump_seen();
SELECT wt_set_throw(false);
SELECT 'drain_requested=' || wt_record_n(wt_code(2), 11, 2, 100);
SELECT 'recording works again: ' || dump_buffer();
SELECT wt_drain();
SELECT dump_seen();
SELECT wt_disable();

-- Disabling delivers what is left, then drops the buffer.
SELECT wt_enable(2048);
SELECT wt_reset_seen();
SELECT 'drain_requested=' || wt_record_n(wt_code(1), 12, 2, 100);
SELECT wt_disable();
SELECT dump_seen();
SELECT dump_buffer();

-- Several consumers: each sees every batch, in registration order.
SELECT wt_enable(2048);
SELECT wt_register(2);
SELECT wt_register(3);
SELECT wt_reset_seen();
SELECT wt_record_n(wt_code(1), 21, 3, 100) AS drain_requested;
SELECT wt_drain();
SELECT dump_all_seen();

-- If a consumer raises an error, those after it do not see the batch, and
-- the batch is discarded: the buffer is emptied and not draining.  Later
-- drains reach every consumer again.
SELECT wt_reset_seen();
SELECT wt_record_n(wt_code(2), 22, 2, 100) AS drain_requested;
SELECT wt_set_throw(true, 2);
SELECT * FROM wt_drain_catch();
SELECT dump_all_seen();
SELECT wt_set_throw(false, 2);
SELECT wt_reset_seen();
SELECT wt_record_n(wt_code(3), 23, 1, 100) AS drain_requested;
SELECT wt_drain();
SELECT dump_all_seen();
SELECT wt_disable();

-- A consumer unregisters itself from its callback: it still gets the batch
-- in progress (the loop works from a copy of the registry), the buffer
-- stays alive during the loop, and later batches skip it.
SELECT wt_enable(2048);
SELECT wt_register(2);
SELECT wt_register(3);
SELECT wt_set_mode(2, 'unregister_self');
SELECT wt_reset_seen();
SELECT wt_record_n(wt_code(1), 31, 2, 100) AS drain_requested;
SELECT wt_drain();
SELECT dump_all_seen();
SELECT bool_and(buffer_alive) AS buffer_alive_in_callbacks
  FROM generate_series(1, 3) c, LATERAL wt_seen(c);
SELECT dump_buffer();
SELECT wt_reset_seen();
SELECT wt_record_n(wt_code(1), 32, 1, 100) AS drain_requested;
SELECT wt_drain();
SELECT dump_all_seen();
SELECT wt_set_mode(2, 'none');
SELECT wt_disable();

-- The only consumer unregisters itself from its callback: the buffer is
-- still there while the callback runs, and is released once the drain is
-- over.  Timing can then be enabled again, and works.
SELECT wt_enable(2048);
SELECT wt_set_mode(1, 'unregister_self');
SELECT wt_reset_seen();
SELECT wt_record_n(wt_code(1), 41, 2, 100) AS drain_requested;
SELECT wt_drain();
SELECT dump_seen();
SELECT buffer_alive AS buffer_alive_in_callback FROM wt_seen();
SELECT dump_buffer();
SELECT wt_set_mode(1, 'none');
SELECT wt_enable(2048);
SELECT wt_reset_seen();
SELECT wt_record_n(wt_code(2), 42, 1, 100) AS drain_requested;
SELECT wt_drain();
SELECT dump_seen();
SELECT wt_disable();

-- A callback unregisters every consumer, the last one included: all of them
-- still get the batch, and the buffer is released after the loop.
SELECT wt_enable(2048);
SELECT wt_register(2);
SELECT wt_register(3);
SELECT wt_set_mode(1, 'unregister_all');
SELECT wt_reset_seen();
SELECT wt_record_n(wt_code(1), 51, 2, 100) AS drain_requested;
SELECT wt_drain();
SELECT dump_all_seen();
SELECT bool_and(buffer_alive) AS buffer_alive_in_callbacks
  FROM generate_series(1, 3) c, LATERAL wt_seen(c);
SELECT dump_buffer();
SELECT wt_set_mode(1, 'none');
SELECT wt_enable(2048);
SELECT wt_reset_seen();
SELECT wt_record_n(wt_code(2), 52, 1, 100) AS drain_requested;
SELECT wt_drain();
SELECT dump_all_seen();
SELECT wt_disable();

-- A callback registers another consumer: it takes part from the next batch.
SELECT wt_enable(2048);
SELECT wt_register(2);
SELECT wt_set_mode(1, 'register_third');
SELECT wt_reset_seen();
SELECT wt_record_n(wt_code(1), 61, 2, 100) AS drain_requested;
SELECT wt_drain();
SELECT dump_all_seen();
SELECT wt_set_mode(1, 'none');
SELECT wt_reset_seen();
SELECT wt_record_n(wt_code(1), 62, 1, 100) AS drain_requested;
SELECT wt_drain();
SELECT dump_all_seen();
SELECT wt_disable();

DROP FUNCTION dump_buffer(), dump_seen(int), dump_records(int), dump_all_seen();
DROP EXTENSION test_wait_timing;
