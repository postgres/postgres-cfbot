-- Tests for condition variables

-- Checking for closed client connections isn't supported on all platforms.
-- Use a long interval, so that later checks can't hide a lost wakeup.
SET client_connection_check_interval = '1h';
\if :ERROR
\quit
\endif

CREATE EXTENSION injection_points;

-- Signal a sleeping backend while it is processing an interrupt that also
-- resets its latch.  The signal should not be lost.
SELECT injection_points_attach('client-connection-check',
  'injection_points', 'cv_signal_sleeper', NULL);

-- If it is lost, fail instead of sleeping until the next check.
\set env_timeout ''
\getenv env_timeout PG_TEST_TIMEOUT_DEFAULT
SELECT COALESCE(NULLIF(:'env_timeout', ''), '180') || 's' AS timeout \gset
SET statement_timeout = :'timeout';

-- Interrupt arrives after starting to wait.
SELECT cv_sleep_interrupted(false);
-- Interrupt is already pending, but the latch has been reset.
SELECT cv_sleep_interrupted(true);

RESET statement_timeout;
SELECT injection_points_detach('client-connection-check');
DROP EXTENSION injection_points;
