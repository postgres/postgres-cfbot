/* src/test/modules/test_wait_timing/test_wait_timing--1.0.sql */

-- complain if script is sourced in psql, rather than via CREATE EXTENSION
\echo Use "CREATE EXTENSION test_wait_timing" to load this file. \quit

-- The wait event code of test event n (1..4), a custom Extension event named
-- test_wait_timing_<n>.  Only records carrying these codes are observed.
CREATE FUNCTION wt_code(n int) RETURNS int8
  AS 'MODULE_PATHNAME' LANGUAGE C STRICT;

-- Register consumer 1 and enable timing with the given capacity.
CREATE FUNCTION wt_enable(capacity int) RETURNS void
  AS 'MODULE_PATHNAME' LANGUAGE C STRICT;

-- Disable timing and unregister every test consumer.
CREATE FUNCTION wt_disable() RETURNS void
  AS 'MODULE_PATHNAME' LANGUAGE C STRICT;

-- Register / unregister test consumer c (1..3).
CREATE FUNCTION wt_register(c int) RETURNS void
  AS 'MODULE_PATHNAME' LANGUAGE C STRICT;
CREATE FUNCTION wt_unregister(c int) RETURNS void
  AS 'MODULE_PATHNAME' LANGUAGE C STRICT;

-- What consumer c does while it is called: 'none', 'unregister_self',
-- 'unregister_all', 'register_third', 'set_context' (to 99), 'wait' (for 1 ms,
-- under test event 4), 'begin_wait' (the same event, without an end),
-- 'abort_wait' (ended by pgstat_report_wait_end_abort()) or 'failed_subxact'
-- (ended by an error in a subtransaction, which is rolled back).
CREATE FUNCTION wt_set_mode(c int, mode text) RETURNS void
  AS 'MODULE_PATHNAME' LANGUAGE C STRICT;
CREATE FUNCTION wt_set_throw(throw bool, c int DEFAULT 1) RETURNS void
  AS 'MODULE_PATHNAME' LANGUAGE C STRICT;
-- Make consumer c write each delivery to the server log.
CREATE FUNCTION wt_set_log(logit bool, c int DEFAULT 1) RETURNS void
  AS 'MODULE_PATHNAME' LANGUAGE C STRICT;

CREATE FUNCTION wt_set_context(ctx int8) RETURNS void
  AS 'MODULE_PATHNAME' LANGUAGE C STRICT;
CREATE FUNCTION wt_set_interval_ns(ns int8) RETURNS void
  AS 'MODULE_PATHNAME' LANGUAGE C STRICT;

-- Run the slow paths for one wait of the given event, context and duration.
CREATE FUNCTION wt_record(event_info int8, ctx int8, duration_us int) RETURNS void
  AS 'MODULE_PATHNAME' LANGUAGE C STRICT;

-- Discard the buffered records, then record n such waits; returns whether a
-- drain was requested as a result.
CREATE FUNCTION wt_record_n(event_info int8, ctx int8, n int, duration_us int)
  RETURNS bool AS 'MODULE_PATHNAME' LANGUAGE C STRICT;

-- Like wt_record_n(), but also run CHECK_FOR_INTERRUPTS() in the same call;
-- returns the number of test records still buffered afterwards.
CREATE FUNCTION wt_record_n_check(event_info int8, ctx int8, n int, duration_us int)
  RETURNS int AS 'MODULE_PATHNAME' LANGUAGE C STRICT;

-- Record one wait through the public pgstat_report_wait_start()/_end() inlines;
-- returns whether the reported wait event was cleared afterwards.
CREATE FUNCTION wt_record_public(event_info int8, ctx int8, duration_us int)
  RETURNS bool AS 'MODULE_PATHNAME' LANGUAGE C STRICT;

-- A wait whose context changes after it began.
CREATE FUNCTION wt_record_ctx_change(event_info int8, ctx int8, new_ctx int8,
                                     duration_us int)
  RETURNS void AS 'MODULE_PATHNAME' LANGUAGE C STRICT;

-- A wait that is in flight while a drain runs.
CREATE FUNCTION wt_inflight_drain(event_info int8, ctx int8, duration_us int,
                                  OUT in_flight_before bool,
                                  OUT in_flight_after_drain bool,
                                  OUT start_kept bool)
  RETURNS record AS 'MODULE_PATHNAME' LANGUAGE C STRICT;

-- A wait that is in flight while the buffer is resized to the given capacity,
-- after a finished one.  Both are delivered in this call.
CREATE FUNCTION wt_resize_inflight(event_info int8, finished_ctx int8, ctx int8,
                                   capacity int, duration_us int,
                                   OUT event_kept bool,
                                   OUT new_capacity int,
                                   OUT context_after int8,
                                   OUT in_flight_kept bool,
                                   OUT duration_covers_sleep bool)
  RETURNS record AS 'MODULE_PATHNAME' LANGUAGE C STRICT;

-- A drain whose consumer waits itself (see wt_set_mode()), in the middle of
-- another wait or not, explicit or by CHECK_FOR_INTERRUPTS().  With rollback,
-- an error that escapes the drain rolls back a subtransaction around it all.
-- The last column is null if the end of the outer wait left no record.
CREATE FUNCTION wt_drain_callback_wait(event_info int8, finished_ctx int8,
                                       ctx int8, in_wait bool DEFAULT true,
                                       via_interrupts bool DEFAULT false,
                                       rollback bool DEFAULT false,
                                       OUT callbacks int,
                                       OUT callback_waits int,
                                       OUT errmsg text,
                                       OUT event_after int,
                                       OUT in_flight_kept bool,
                                       OUT duration_covers_sleep bool)
  RETURNS record AS 'MODULE_PATHNAME' LANGUAGE C STRICT;

-- An aborted wait, and an end without a start.
CREATE FUNCTION wt_abort_check(event_info int8, ctx int8,
                               OUT in_flight_after_begin bool,
                               OUT cleared_by_abort bool,
                               OUT records_added int,
                               OUT clear_after_unmatched_end bool)
  RETURNS record AS 'MODULE_PATHNAME' LANGUAGE C STRICT;

-- pgstat_report_wait_start() followed by pgstat_report_wait_end_abort(),
-- through the public API.
CREATE FUNCTION wt_abort_public_check(event_info int8, ctx int8,
                                      OUT reported_and_in_flight bool,
                                      OUT cleared_by_abort bool,
                                      OUT records_added int)
  RETURNS record AS 'MODULE_PATHNAME' LANGUAGE C STRICT;

-- errno across pgstat_report_wait_start() and pgstat_report_wait_end():
-- whether the TSC is the clock in use, and whether each call left errno
-- unchanged.
CREATE FUNCTION wt_errno_check(event_info int8, duration_us int,
                               OUT tsc_in_use bool,
                               OUT errno_kept_by_start bool,
                               OUT errno_kept_by_end bool)
  RETURNS record AS 'MODULE_PATHNAME' LANGUAGE C STRICT;

-- Drain explicitly / via CHECK_FOR_INTERRUPTS().
CREATE FUNCTION wt_drain() RETURNS void
  AS 'MODULE_PATHNAME' LANGUAGE C STRICT;
CREATE FUNCTION wt_check_interrupts() RETURNS void
  AS 'MODULE_PATHNAME' LANGUAGE C STRICT;

-- Discard the buffer, drain it, and return the number of consumer calls.
CREATE FUNCTION wt_drain_empty() RETURNS int
  AS 'MODULE_PATHNAME' LANGUAGE C STRICT;

-- Drain, catching a consumer error; also reports the raw buffer state after.
CREATE FUNCTION wt_drain_catch(OUT errmsg text, OUT raw_count int,
                               OUT draining bool)
  RETURNS record AS 'MODULE_PATHNAME' LANGUAGE C STRICT;

-- Record n waits to request a drain, raise and catch a query cancel inside
-- CHECK_FOR_INTERRUPTS() before it serves the drain, recover (by rolling back
-- an internal subtransaction, or by one more wait), and run
-- CHECK_FOR_INTERRUPTS() again.  Reports whether the request survived the
-- error, whether the recovery re-armed it, and how many test records
-- consumer 1 was handed.
CREATE FUNCTION wt_stall_recover(event_info int8, ctx int8, n int,
                                 duration_us int, via_subxact bool,
                                 OUT pending_after_error bool,
                                 OUT rearmed_after_recovery bool,
                                 OUT delivered int)
  RETURNS record AS 'MODULE_PATHNAME' LANGUAGE C STRICT;

-- Forget what all consumers have seen so far.
CREATE FUNCTION wt_reset_seen() RETURNS void
  AS 'MODULE_PATHNAME' LANGUAGE C STRICT;

-- What consumer c has been handed since wt_reset_seen(), test events only.
CREATE FUNCTION wt_seen(c int DEFAULT 1,
                        OUT callbacks int, OUT records int,
                        OUT dropped_count int8, OUT dropped_ns_positive bool,
                        OUT buffer_alive bool)
  RETURNS record AS 'MODULE_PATHNAME' LANGUAGE C STRICT;
CREATE FUNCTION wt_seen_records(c int DEFAULT 1,
                                OUT event int, OUT context int8,
                                OUT duration_ok bool, OUT end_ns_ordered bool)
  RETURNS SETOF record AS 'MODULE_PATHNAME' LANGUAGE C STRICT;

-- State of the core buffer, counting test events only.
CREATE FUNCTION wt_buffer(OUT allocated bool, OUT buffered int, OUT draining bool,
                          OUT drain_pending bool, OUT in_flight bool)
  RETURNS record AS 'MODULE_PATHNAME' LANGUAGE C STRICT;
