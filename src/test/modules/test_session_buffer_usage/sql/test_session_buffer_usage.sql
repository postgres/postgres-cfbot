LOAD 'test_session_buffer_usage';
CREATE EXTENSION test_session_buffer_usage;

-- Verify all columns are non-negative
SELECT count(*) = 1 AS ok FROM test_session_buffer_usage()
WHERE shared_blks_hit >= 0 AND shared_blks_read >= 0
  AND shared_blks_dirtied >= 0 AND shared_blks_written >= 0
  AND local_blks_hit >= 0 AND local_blks_read >= 0
  AND local_blks_dirtied >= 0 AND local_blks_written >= 0
  AND temp_blks_read >= 0 AND temp_blks_written >= 0
  AND shared_blk_read_time >= 0 AND shared_blk_write_time >= 0
  AND local_blk_read_time >= 0 AND local_blk_write_time >= 0
  AND temp_blk_read_time >= 0 AND temp_blk_write_time >= 0;

-- Verify counters increase after buffer activity
SELECT test_session_buffer_usage_reset();

CREATE TEMP TABLE test_buf_activity (id int, data text);
INSERT INTO test_buf_activity SELECT i, repeat('x', 100) FROM generate_series(1, 1000) AS i;
SELECT count(*) FROM test_buf_activity;

SELECT local_blks_hit + local_blks_read > 0 AS blocks_increased
FROM test_session_buffer_usage();

DROP TABLE test_buf_activity;

-- Parallel query test
--
-- The tables of the parallel tests are sized so that scanning them dominates
-- the leader's own catalog accesses by a wide margin: with
-- RELCACHE_FORCE_RELEASE, every relation open rebuilds the relcache entry
-- from the catalogs, which costs the leader a few hundred buffer hits per
-- parallel query.
CREATE TABLE par_dc_tab (a int, b char(200));
INSERT INTO par_dc_tab SELECT i, repeat('x', 200) FROM generate_series(1, 100000) AS i;

SELECT count(*) FROM par_dc_tab;

-- Measure serial scan delta (leader does all the work)
SET max_parallel_workers_per_gather = 0;

SELECT test_session_buffer_usage_reset();
SELECT count(*) FROM par_dc_tab;

CREATE TEMP TABLE dc_serial_result AS
SELECT shared_blks_hit AS serial_delta FROM test_session_buffer_usage();

-- Measure parallel scan delta with leader NOT participating in scanning.
-- Workers do all table scanning; leader only runs the Gather node.
SET parallel_setup_cost = 0;
SET parallel_tuple_cost = 0;
SET min_parallel_table_scan_size = 0;
SET max_parallel_workers_per_gather = 2;
SET parallel_leader_participation = off;

SELECT test_session_buffer_usage_reset();
SELECT count(*) FROM par_dc_tab;

-- The session totals only describe the leader's own activity, so the scan
-- done by the workers must not show up here.
SELECT shared_blks_hit < s.serial_delta / 2 AS leader_excludes_workers
FROM test_session_buffer_usage(), dc_serial_result s;

RESET parallel_setup_cost;
RESET parallel_tuple_cost;
RESET min_parallel_table_scan_size;
RESET max_parallel_workers_per_gather;
RESET parallel_leader_participation;

DROP TABLE par_dc_tab, dc_serial_result;

--
-- Abort/exception tests: verify buffer usage survives various error paths.
--

-- Rolled-back divide-by-zero under EXPLAIN ANALYZE
CREATE TEMP TABLE exc_tab (a int, b char(20));

SELECT test_session_buffer_usage_reset();

EXPLAIN (ANALYZE, BUFFERS, COSTS OFF)
        WITH ins AS (INSERT INTO exc_tab VALUES (1, 'aaa') RETURNING a)
        SELECT a / 0 FROM ins;

SELECT local_blks_dirtied > 0 AS exception_buffers_visible
FROM test_session_buffer_usage();

DROP TABLE exc_tab;

-- Unique constraint violation in regular query
CREATE TEMP TABLE unique_tab (a int UNIQUE, b char(20));
INSERT INTO unique_tab VALUES (1, 'first');

SELECT test_session_buffer_usage_reset();
INSERT INTO unique_tab VALUES (1, 'duplicate');

SELECT local_blks_hit > 0 AS unique_violation_buffers_visible
FROM test_session_buffer_usage();

DROP TABLE unique_tab;

-- Caught exception in PL/pgSQL subtransaction (BEGIN...EXCEPTION)
CREATE TEMP TABLE subxact_tab (a int, b char(20));

CREATE FUNCTION subxact_exc_func() RETURNS text AS $$
BEGIN
    BEGIN
        EXECUTE 'EXPLAIN (ANALYZE, BUFFERS, COSTS OFF)
            WITH ins AS (INSERT INTO subxact_tab VALUES (1, ''aaa'') RETURNING a)
            SELECT a / 0 FROM ins';
    EXCEPTION WHEN division_by_zero THEN
        RETURN 'caught';
    END;
    RETURN 'not reached';
END;
$$ LANGUAGE plpgsql;

SELECT test_session_buffer_usage_reset();
SELECT subxact_exc_func();

SELECT local_blks_dirtied > 0 AS subxact_buffers_visible
FROM test_session_buffer_usage();

DROP FUNCTION subxact_exc_func;
DROP TABLE subxact_tab;

-- Cursor (FOR loop) in aborted subtransaction; verify post-exception tracking
CREATE TEMP TABLE cursor_tab (a int, b char(200));
INSERT INTO cursor_tab SELECT i, repeat('x', 200) FROM generate_series(1, 500) AS i;

CREATE FUNCTION cursor_exc_func() RETURNS text AS $$
DECLARE
    rec record;
    cnt int := 0;
BEGIN
    BEGIN
        FOR rec IN SELECT * FROM cursor_tab LOOP
            cnt := cnt + 1;
            IF cnt = 250 THEN
                PERFORM 1 / 0;
            END IF;
        END LOOP;
    EXCEPTION WHEN division_by_zero THEN
        RETURN 'caught after ' || cnt || ' rows';
    END;
    RETURN 'not reached';
END;
$$ LANGUAGE plpgsql;

SELECT test_session_buffer_usage_reset();
SELECT cursor_exc_func();

SELECT local_blks_hit + local_blks_read > 0
       AS cursor_subxact_buffers_visible
FROM test_session_buffer_usage();

DROP FUNCTION cursor_exc_func;
DROP TABLE cursor_tab;

-- Trigger abort under EXPLAIN ANALYZE: verify that buffer activity from a
-- trigger that throws an error is still properly propagated.
CREATE TEMP TABLE trig_err_tab (a int);
CREATE TEMP TABLE trig_work_tab (a int, b char(200));
INSERT INTO trig_work_tab SELECT i, repeat('x', 200) FROM generate_series(1, 500) AS i;

-- Warm local buffers so trig_work_tab reads become hits
SELECT count(*) FROM trig_work_tab;

CREATE FUNCTION trig_err_func() RETURNS trigger AS $$
BEGIN
    PERFORM count(*) FROM trig_work_tab;
    RAISE EXCEPTION 'trigger error';
    RETURN NEW;
END;
$$ LANGUAGE plpgsql;

CREATE TRIGGER trig_err BEFORE INSERT ON trig_err_tab
    FOR EACH ROW EXECUTE FUNCTION trig_err_func();

-- Measure how many local buffer hits a scan of trig_work_tab produces
SELECT test_session_buffer_usage_reset();
SELECT count(*) FROM trig_work_tab;

CREATE TEMP TABLE trig_serial_result AS
SELECT local_blks_hit AS serial_hits FROM test_session_buffer_usage();

-- Now trigger the same scan via a trigger that errors
SELECT test_session_buffer_usage_reset();
EXPLAIN (ANALYZE, BUFFERS, COSTS OFF)
    INSERT INTO trig_err_tab VALUES (1);

-- The trigger scanned trig_work_tab but errored before it finished.  The
-- session totals do not depend on any instrumentation entry, so the buffer
-- data is there regardless.
SELECT local_blks_hit >= s.serial_hits / 2
       AS trigger_abort_buffers_propagated
FROM test_session_buffer_usage(), trig_serial_result s;

DROP TABLE trig_err_tab, trig_work_tab, trig_serial_result;
DROP FUNCTION trig_err_func;

-- Parallel worker abort.  (The failing row is near the end of the table, so
-- that the workers scan most of it before the error.)
--
-- The session totals only ever describe the leader's own activity; what the
-- workers did is reported by the workers themselves.  That must hold when a
-- worker errors out as well: nothing of the workers' activity may leak into
-- the leader's totals, nor may the leader's instrumentation stop working
-- afterwards.
CREATE TABLE par_abort_tab (a int, b char(200));
INSERT INTO par_abort_tab SELECT i, repeat('x', 200) FROM generate_series(1, 100000) AS i;

-- Warm shared buffers so all reads become hits
SELECT count(*) FROM par_abort_tab;

-- Measure serial scan delta as a reference (leader reads all blocks)
SET max_parallel_workers_per_gather = 0;

SELECT test_session_buffer_usage_reset();
SELECT b::int2 FROM par_abort_tab WHERE a > 99000;

CREATE TABLE par_abort_serial_result AS
SELECT shared_blks_hit AS serial_delta FROM test_session_buffer_usage();

-- Now force parallel with leader NOT participating in scanning
SET parallel_setup_cost = 0;
SET parallel_tuple_cost = 0;
SET min_parallel_table_scan_size = 0;
SET max_parallel_workers_per_gather = 2;
SET parallel_leader_participation = off;
SET debug_parallel_query = on; -- Ensure we get CONTEXT line consistently

SELECT test_session_buffer_usage_reset();
SELECT b::int2 FROM par_abort_tab WHERE a > 99000;

RESET debug_parallel_query;

-- The workers scanned the table, but the leader's delta must be far less
-- than a serial scan: the session totals only describe the leader's own
-- activity, also after a worker error.
SELECT shared_blks_hit < s.serial_delta / 2
       AS worker_abort_leader_totals_only
FROM test_session_buffer_usage(), par_abort_serial_result s;

-- The leader's own instrumentation must be intact after the error: a serial
-- full scan is tracked in full again, i.e. at least one hit per page.
SET max_parallel_workers_per_gather = 0;
SELECT test_session_buffer_usage_reset();
SELECT count(*) FROM par_abort_tab;
CREATE TABLE par_abort_after_result AS
SELECT shared_blks_hit AS count_delta FROM test_session_buffer_usage();
SELECT count_delta >= pg_relation_size('par_abort_tab') / current_setting('block_size')::int
       AS tracking_intact_after_worker_abort
FROM par_abort_after_result;

RESET parallel_setup_cost;
RESET parallel_tuple_cost;
RESET min_parallel_table_scan_size;
RESET max_parallel_workers_per_gather;
RESET parallel_leader_participation;

DROP TABLE par_abort_tab, par_abort_serial_result, par_abort_after_result;

-- Cursor whose query fails in the middle of a fetch, with query-level
-- instrumentation on the cursor's own query (as it would be with
-- pg_stat_statements loaded).
--
-- A cursor's query entry passes on its usage at the end of each fetch.  Here
-- the fetch never gets there: the error leaves the entry on the stack, and
-- the portal is dropped as failed without ExecutorFinish ever running.  The
-- abort cleanup must pass on the buffer activity of the failed fetch, so that
-- it still is in the session totals.
SET test_session_buffer_usage.track_queries = on;

CREATE TABLE cursor_abort_tab (a int, b char(200));
INSERT INTO cursor_abort_tab SELECT i, repeat('x', 200) FROM generate_series(1, 5000) AS i;

-- Warm shared buffers so all reads become hits
SELECT count(*) FROM cursor_abort_tab;

-- Reference: a complete scan outside of a cursor
SELECT test_session_buffer_usage_reset();
SELECT count(*) FROM cursor_abort_tab;

CREATE TABLE cursor_abort_serial_result AS
SELECT shared_blks_hit AS serial_delta FROM test_session_buffer_usage();

-- Same scan through a cursor, failing on the last row of the table
SELECT test_session_buffer_usage_reset();
BEGIN;
DECLARE cursor_abort_cur CURSOR FOR
    SELECT 1 / (a - 5000) FROM cursor_abort_tab;
MOVE ALL IN cursor_abort_cur;
ROLLBACK;

SELECT shared_blks_hit >= s.serial_delta / 2
       AS cursor_abort_buffers_visible
FROM test_session_buffer_usage(), cursor_abort_serial_result s;

RESET test_session_buffer_usage.track_queries;
DROP TABLE cursor_abort_tab, cursor_abort_serial_result;

--
-- Per-node attribution of nested statements.
--
-- A plan node that runs a statement, e.g. through a function, must be shown
-- with what that statement did.  If the statement has no per-node buffer
-- instrumentation of its own, its activity goes straight to the calling
-- node.  If it has, as with auto_explain.log_nested_statements, its own plan
-- nodes take the activity, and the calling node is given it when each call
-- into the statement ends, or when the abort of a subtransaction abandons
-- it.  Either way the calling node must show exactly the same numbers, so
-- each case below is run both ways and compared.
--

-- Buffer hits EXPLAIN shows for the top plan node of a query, i.e. including
-- everything below it
CREATE FUNCTION node_hits(query text) RETURNS bigint AS $$
DECLARE
    plan json;
BEGIN
    EXECUTE 'EXPLAIN (ANALYZE, BUFFERS, FORMAT JSON) ' || query INTO plan;
    RETURN (plan->0->'Plan'->>'Shared Hit Blocks')::bigint
         + (plan->0->'Plan'->>'Local Hit Blocks')::bigint;
END;
$$ LANGUAGE plpgsql;

-- Run a query without and with per-node instrumentation of nested
-- statements, after warming up, and report whether its top plan node shows
-- the same number of hits, and at least 'min_hits' of them.
CREATE FUNCTION check_nested_attribution(query text, min_hits bigint,
                                         OUT same_hits bool, OUT enough_hits bool) AS $$
DECLARE
    plain bigint;
    nested bigint;
BEGIN
    PERFORM node_hits(query);
    SET LOCAL test_session_buffer_usage.track_nodes = off;
    plain := node_hits(query);
    SET LOCAL test_session_buffer_usage.track_nodes = on;
    nested := node_hits(query);
    SET LOCAL test_session_buffer_usage.track_nodes = off;
    same_hits := (plain = nested);
    enough_hits := (plain >= min_hits);
    IF NOT same_hits THEN
        RAISE NOTICE 'plain: %, nested: %', plain, nested;
    END IF;
END;
$$ LANGUAGE plpgsql;

CREATE TEMP TABLE nest_tab (a int, b char(200));
INSERT INTO nest_tab SELECT i, repeat('x', 200) FROM generate_series(1, 5000) AS i;
SELECT pg_relation_size('nest_tab') / current_setting('block_size')::int AS nest_pages \gset

-- Nested statement that completes
CREATE FUNCTION nest_ok() RETURNS int AS $$
BEGIN
    PERFORM count(*) FROM nest_tab;
    RETURN 1;
END;
$$ LANGUAGE plpgsql;

SELECT * FROM check_nested_attribution('SELECT nest_ok()', :nest_pages);

-- Nested statement that scans the whole table, fails on its last row, with
-- the error caught by the function
CREATE FUNCTION nest_caught() RETURNS int AS $$
BEGIN
    BEGIN
        PERFORM count(*) FROM nest_tab WHERE 1 / (5000 - a) >= 0;
    EXCEPTION WHEN division_by_zero THEN
        RETURN -1;
    END;
    RETURN 1;
END;
$$ LANGUAGE plpgsql;

SELECT nest_caught();
SELECT * FROM check_nested_attribution('SELECT nest_caught()', :nest_pages);

-- The same from within another nested statement, several times, so that
-- statements nested two levels deep are abandoned and the statement in
-- between goes on running
CREATE FUNCTION nest_caught_deep() RETURNS int AS $$
DECLARE
    n int;
BEGIN
    SELECT sum(nest_caught()) INTO n FROM generate_series(1, 3);
    RETURN n;
END;
$$ LANGUAGE plpgsql;

SELECT * FROM check_nested_attribution('SELECT nest_caught_deep()', 3 * :nest_pages);

-- Error caught two levels up, so that one abort abandons several nested
-- statements at once
CREATE FUNCTION nest_fail() RETURNS int AS $$
BEGIN
    PERFORM count(*) FROM nest_tab WHERE 1 / (5000 - a) >= 0;
    RETURN 1;
END;
$$ LANGUAGE plpgsql;

CREATE FUNCTION nest_caught_outer() RETURNS int AS $$
DECLARE
    n int;
BEGIN
    BEGIN
        SELECT sum(nest_fail()) INTO n FROM generate_series(1, 3);
    EXCEPTION WHEN division_by_zero THEN
        RETURN -1;
    END;
    RETURN n;
END;
$$ LANGUAGE plpgsql;

SELECT * FROM check_nested_attribution('SELECT nest_caught_outer()', :nest_pages);

-- Cursor opened outside of a subtransaction and fetched from within one that
-- fails: what the fetches did belongs to the calling node as well
CREATE FUNCTION nest_cursor() RETURNS int AS $$
DECLARE
    c CURSOR FOR SELECT a FROM nest_tab;
    x int;
    n int := 0;
BEGIN
    OPEN c;
    BEGIN
        LOOP
            FETCH c INTO x;
            EXIT WHEN NOT FOUND;
            n := n + 1;
            IF n = 4000 THEN
                PERFORM 1 / 0;
            END IF;
        END LOOP;
    EXCEPTION WHEN division_by_zero THEN
        NULL;
    END;
    CLOSE c;
    RETURN n;
END;
$$ LANGUAGE plpgsql;

SELECT * FROM check_nested_attribution('SELECT nest_cursor()', :nest_pages / 2);

-- Cursor opened outside of a subtransaction, with a fetch from within one
-- failing in the cursor's own query
CREATE FUNCTION nest_cursor_fail() RETURNS int AS $$
DECLARE
    c CURSOR FOR SELECT 1 / (4000 - a) FROM nest_tab;
    x int;
    n int := 0;
BEGIN
    OPEN c;
    BEGIN
        LOOP
            FETCH c INTO x;
            EXIT WHEN NOT FOUND;
            n := n + 1;
        END LOOP;
    EXCEPTION WHEN division_by_zero THEN
        NULL;
    END;
    RETURN n;
END;
$$ LANGUAGE plpgsql;

SELECT * FROM check_nested_attribution('SELECT nest_cursor_fail()', :nest_pages / 2);

-- Trigger of a nested statement, which has a stack entry of its own when the
-- statement is instrumented per node: once completing, and once failing
-- after its scan, with the error caught by the function
CREATE TEMP TABLE nest_trig_tab (a int);

CREATE FUNCTION nest_trig_func() RETURNS trigger AS $$
BEGIN
    PERFORM count(*) FROM nest_tab;
    IF NEW.a < 0 THEN
        RAISE EXCEPTION 'trigger error';
    END IF;
    RETURN NEW;
END;
$$ LANGUAGE plpgsql;

CREATE TRIGGER nest_trig BEFORE INSERT ON nest_trig_tab
    FOR EACH ROW EXECUTE FUNCTION nest_trig_func();

CREATE FUNCTION nest_trigger(val int) RETURNS int AS $$
BEGIN
    BEGIN
        INSERT INTO nest_trig_tab VALUES (val);
    EXCEPTION WHEN raise_exception THEN
        RETURN -1;
    END;
    RETURN 1;
END;
$$ LANGUAGE plpgsql;

SELECT * FROM check_nested_attribution('SELECT nest_trigger(1)', :nest_pages);
SELECT * FROM check_nested_attribution('SELECT nest_trigger(-1)', :nest_pages);

-- After all these aborts, a plain statement is still tracked in full, and
-- nothing is left on the instrumentation stack
SELECT node_hits('SELECT count(*) FROM nest_tab') >= :nest_pages AS tracking_intact;

-- Nested parallel queries, with the workers doing all of the scanning
CREATE TABLE nest_par_tab (a int, b char(200));
INSERT INTO nest_par_tab SELECT i, repeat('x', 200) FROM generate_series(1, 50000) AS i;
VACUUM nest_par_tab;
SELECT pg_relation_size('nest_par_tab') / current_setting('block_size')::int AS nest_par_pages \gset

SET parallel_setup_cost = 0;
SET parallel_tuple_cost = 0;
SET min_parallel_table_scan_size = 0;
SET max_parallel_workers_per_gather = 2;
SET parallel_leader_participation = off;

CREATE FUNCTION nest_par_ok() RETURNS int AS $$
BEGIN
    PERFORM count(*) FROM nest_par_tab;
    RETURN 1;
END;
$$ LANGUAGE plpgsql;

SELECT * FROM check_nested_attribution('SELECT nest_par_ok()', :nest_par_pages);

-- Error caught after the workers of a nested statement have reported
CREATE FUNCTION nest_par_caught() RETURNS int AS $$
BEGIN
    BEGIN
        PERFORM count(*) FROM nest_par_tab;
        PERFORM 1 / 0;
    EXCEPTION WHEN division_by_zero THEN
        RETURN -1;
    END;
    RETURN 1;
END;
$$ LANGUAGE plpgsql;

SELECT * FROM check_nested_attribution('SELECT nest_par_caught()', :nest_par_pages);

-- The leader's session totals still exclude what the workers did, also when
-- the plan nodes of the nested statement are on the instrumentation stack
SET test_session_buffer_usage.track_nodes = on;
SELECT test_session_buffer_usage_reset();
SELECT nest_par_ok();
SELECT shared_blks_hit < :nest_par_pages / 2 AS leader_excludes_nested_workers
FROM test_session_buffer_usage();
RESET test_session_buffer_usage.track_nodes;

RESET parallel_setup_cost;
RESET parallel_tuple_cost;
RESET min_parallel_table_scan_size;
RESET max_parallel_workers_per_gather;
RESET parallel_leader_participation;

DROP FUNCTION nest_ok, nest_caught, nest_caught_deep, nest_fail,
     nest_caught_outer, nest_cursor, nest_cursor_fail, nest_trigger, nest_par_ok,
     nest_par_caught, check_nested_attribution, node_hits;
DROP TABLE nest_tab, nest_trig_tab, nest_par_tab;
DROP FUNCTION nest_trig_func;

--
-- WAL written by parallel workers must not be reported by the leader.
--
-- The workers of a parallel vacuum write WAL for the indexes they process,
-- and report it to the cumulative statistics system themselves.  The leader
-- imports it for the totals of the statement, but its own WAL counters, which
-- are what it reports, must only contain what it wrote itself.
--
-- How much the workers get to do varies, as the leader processes indexes as
-- well.  So vacuum two identical tables, one of them without workers, and
-- check that the leader's own WAL records and those it imported add up to
-- what it takes to do all of the work alone.
--
CREATE TABLE wal_par_tab (a int, b int, c int, d int, e char(100))
    WITH (autovacuum_enabled = off);
INSERT INTO wal_par_tab SELECT i, i, i, i, 'x' FROM generate_series(1, 50000) AS i;
CREATE INDEX ON wal_par_tab (a);
CREATE INDEX ON wal_par_tab (b);
CREATE INDEX ON wal_par_tab (c);
CREATE INDEX ON wal_par_tab (d);
CREATE TABLE wal_ser_tab (LIKE wal_par_tab INCLUDING INDEXES)
    WITH (autovacuum_enabled = off);
INSERT INTO wal_ser_tab SELECT * FROM wal_par_tab;
DELETE FROM wal_par_tab WHERE a % 2 = 0;
DELETE FROM wal_ser_tab WHERE a % 2 = 0;

SET min_parallel_index_scan_size = 0;
SET max_parallel_maintenance_workers = 4;
SET test_session_buffer_usage.track_utility = on;

SELECT pg_stat_force_next_flush();
SELECT s.wal_records AS reported_0, u.own_wal_records AS own_0,
       u.worker_wal_records AS worker_0
FROM pg_stat_get_backend_wal(pg_backend_pid()) s, test_session_wal_usage() u \gset

VACUUM (PARALLEL 0) wal_ser_tab;

SELECT pg_stat_force_next_flush();
SELECT s.wal_records AS reported_1, u.own_wal_records AS own_1,
       u.worker_wal_records AS worker_1
FROM pg_stat_get_backend_wal(pg_backend_pid()) s, test_session_wal_usage() u \gset

VACUUM (PARALLEL 4) wal_par_tab;

SELECT pg_stat_force_next_flush();
SELECT s.wal_records AS reported_2, u.own_wal_records AS own_2,
       u.worker_wal_records AS worker_2
FROM pg_stat_get_backend_wal(pg_backend_pid()) s, test_session_wal_usage() u \gset

-- Allow for a few records written by the statements above themselves
SELECT :own_1 - :own_0 > 0 AS serial_wrote_wal,
       :worker_1 - :worker_0 = 0 AS serial_imported_nothing,
       abs((:own_2 - :own_1) + (:worker_2 - :worker_1) - (:own_1 - :own_0)) <= 20
           AS own_and_imported_add_up,
       abs((:reported_2 - :reported_1) - (:own_2 - :own_1)) <= 20
           AS leader_reports_own_wal_only;

RESET test_session_buffer_usage.track_utility;
RESET min_parallel_index_scan_size;
RESET max_parallel_maintenance_workers;
DROP TABLE wal_par_tab, wal_ser_tab;

-- Cleanup
DROP EXTENSION test_session_buffer_usage;
