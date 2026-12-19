--
-- errno across the timed wait reporting functions
--
-- Callers look at errno after pgstat_report_wait_end(), so the timed slow
-- paths must leave it unchanged.  wt_errno_check() sets errno before
-- pgstat_report_wait_start() and before pgstat_report_wait_end() and
-- reports whether each call kept it.
--
-- The system clock is always there.  The TSC clock source exists only on
-- x86-64 and is accepted only where the TSC is usable; elsewhere the check
-- hook rejects it and the TSC half is skipped (wait_timing_errno_1.out).

CREATE EXTENSION test_wait_timing;

CREATE FUNCTION tsc_accepted() RETURNS bool LANGUAGE plpgsql AS $$
BEGIN
  PERFORM set_config('timing_clock_source', 'tsc', true);
  RETURN true;
EXCEPTION WHEN invalid_parameter_value THEN
  RETURN false;
END $$;
SELECT tsc_accepted() AS tsc_accepted \gset

SELECT wt_enable(2048);

SET timing_clock_source = system;
SELECT * FROM wt_errno_check(wt_code(1), 100);

\if :tsc_accepted
SET timing_clock_source = tsc;
SELECT * FROM wt_errno_check(wt_code(1), 100);
\endif

RESET timing_clock_source;
SELECT wt_disable();
DROP FUNCTION tsc_accepted();
DROP EXTENSION test_wait_timing;
