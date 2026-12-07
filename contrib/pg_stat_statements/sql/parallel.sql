--
-- Tests for parallel statistics
--

SET pg_stat_statements.track_utility = FALSE;

-- encourage use of parallel plans
SET parallel_setup_cost = 0;
SET parallel_tuple_cost = 0;
SET min_parallel_table_scan_size = 0;
SET max_parallel_workers_per_gather = 2;

CREATE TABLE pgss_parallel_tab (a int);

SELECT pg_stat_statements_reset() IS NOT NULL AS t;

SELECT count(*) FROM pgss_parallel_tab;

SELECT query,
  parallel_workers_to_launch > 0 AS has_workers_to_launch,
  parallel_workers_launched > 0 AS has_workers_launched
  FROM pg_stat_statements
  WHERE query ~ 'SELECT count'
  ORDER BY query COLLATE "C";

-- Buffer usage of parallel workers launched by a nested statement should be
-- counted towards the top-level statement.  With the leader not
-- participating, the workers read the whole table, so the top-level entry
-- must show at least one block access per page.  The table is spread out over
-- many pages, so that this clearly exceeds what a statement accesses
-- otherwise, e.g. for catalog lookups.
ALTER TABLE pgss_parallel_tab SET (fillfactor = 10);
INSERT INTO pgss_parallel_tab SELECT generate_series(1, 10000);
CREATE FUNCTION pgss_parallel_nested_count() RETURNS bigint
  LANGUAGE plpgsql AS $$
BEGIN
  RETURN (SELECT count(*) FROM pgss_parallel_tab);
END $$;
SET parallel_leader_participation = off;

SELECT pg_stat_statements_reset() IS NOT NULL AS t;

SELECT pgss_parallel_nested_count();

SELECT query, toplevel,
  shared_blks_hit + shared_blks_read >=
    pg_relation_size('pgss_parallel_tab') / current_setting('block_size')::int
    AS has_worker_block_accesses
  FROM pg_stat_statements
  WHERE query ~ 'pgss_parallel_nested_count'
  ORDER BY query COLLATE "C";

-- The same must hold when the nested statements have entries of their own,
-- through more than one level of nesting.  The nested statement that
-- launched the workers must show them, which also verifies that the checks
-- below are in fact about worker activity.
SET pg_stat_statements.track = 'all';
CREATE FUNCTION pgss_parallel_outer() RETURNS bigint
  LANGUAGE plpgsql AS $$
DECLARE
  n bigint;
BEGIN
  -- the FROM clause keeps this from being evaluated as a simple expression
  SELECT pgss_parallel_nested_count() INTO n FROM (VALUES (1)) v;
  RETURN n;
END $$;

SELECT pg_stat_statements_reset() IS NOT NULL AS t;

SELECT pgss_parallel_outer();

SELECT query, toplevel,
  parallel_workers_launched > 0 AS has_workers_launched,
  shared_blks_hit + shared_blks_read >=
    pg_relation_size('pgss_parallel_tab') / current_setting('block_size')::int
    AS has_worker_block_accesses
  FROM pg_stat_statements
  WHERE query ~ 'pgss_parallel'
  ORDER BY query COLLATE "C";

-- EXPLAIN must show what the workers of a nested statement did on the plan
-- node that ran the statement, and on the trigger that ran it.
CREATE FUNCTION pgss_parallel_explain_blks(query text, OUT node_blks bigint,
                                           OUT trigger_blks bigint)
  LANGUAGE plpgsql AS $$
DECLARE
  plan json;
BEGIN
  EXECUTE 'EXPLAIN (ANALYZE, BUFFERS, FORMAT JSON) ' || query INTO plan;
  node_blks := (plan->0->'Plan'->>'Shared Hit Blocks')::bigint +
               (plan->0->'Plan'->>'Shared Read Blocks')::bigint;
  trigger_blks := (plan->0->'Triggers'->0->>'Shared Hit Blocks')::bigint +
                  (plan->0->'Triggers'->0->>'Shared Read Blocks')::bigint;
END $$;

SELECT node_blks >=
    pg_relation_size('pgss_parallel_tab') / current_setting('block_size')::int
    AS node_has_worker_block_accesses
  FROM pgss_parallel_explain_blks('SELECT pgss_parallel_outer()');

CREATE TABLE pgss_parallel_trig_tab (n bigint);
CREATE FUNCTION pgss_parallel_trig_func() RETURNS trigger
  LANGUAGE plpgsql AS $$
BEGIN
  NEW.n := pgss_parallel_nested_count();
  RETURN NEW;
END $$;
CREATE TRIGGER pgss_parallel_trig BEFORE INSERT ON pgss_parallel_trig_tab
  FOR EACH ROW EXECUTE FUNCTION pgss_parallel_trig_func();

SELECT pg_stat_statements_reset() IS NOT NULL AS t;

INSERT INTO pgss_parallel_trig_tab VALUES (0);

SELECT query, toplevel,
  shared_blks_hit + shared_blks_read >=
    pg_relation_size('pgss_parallel_tab') / current_setting('block_size')::int
    AS has_worker_block_accesses
  FROM pg_stat_statements
  WHERE query ~ 'INSERT INTO pgss_parallel_trig_tab'
  ORDER BY query COLLATE "C";

SELECT trigger_blks >=
    pg_relation_size('pgss_parallel_tab') / current_setting('block_size')::int
    AS trigger_has_worker_block_accesses
  FROM pgss_parallel_explain_blks('INSERT INTO pgss_parallel_trig_tab VALUES (0)');

-- A statement that fails after a nested statement's workers have reported
-- must still pass on their usage, here to the statement that caught the
-- error.
CREATE FUNCTION pgss_parallel_fail() RETURNS bigint
  LANGUAGE plpgsql AS $$
DECLARE
  n bigint;
BEGIN
  BEGIN
    -- the FROM clause keeps this from being evaluated as a simple expression
    SELECT pgss_parallel_nested_count() / 0 INTO n FROM (VALUES (1)) v;
  EXCEPTION WHEN division_by_zero THEN
    n := -1;
  END;
  RETURN n;
END $$;

SELECT pg_stat_statements_reset() IS NOT NULL AS t;

SELECT pgss_parallel_fail();

SELECT query, toplevel,
  shared_blks_hit + shared_blks_read >=
    pg_relation_size('pgss_parallel_tab') / current_setting('block_size')::int
    AS has_worker_block_accesses
  FROM pg_stat_statements
  WHERE query ~ 'pgss_parallel_fail'
  ORDER BY query COLLATE "C";

-- For a cursor, what the workers of the statements its query ran did is
-- attributed like the cursor's own activity: to the statements that fetch
-- from it, rather than to the one that closes it.
SET pg_stat_statements.track_utility = TRUE;
SELECT pg_stat_statements_reset() IS NOT NULL AS t;

BEGIN;
DECLARE pgss_parallel_cur NO SCROLL CURSOR FOR
  SELECT pgss_parallel_nested_count() FROM generate_series(1, 2);
FETCH 1 FROM pgss_parallel_cur;
FETCH 1 FROM pgss_parallel_cur;
CLOSE pgss_parallel_cur;
COMMIT;

SELECT query, calls,
  shared_blks_hit + shared_blks_read >=
    pg_relation_size('pgss_parallel_tab') / current_setting('block_size')::int
    AS has_worker_block_accesses
  FROM pg_stat_statements
  WHERE query ~ '^(FETCH|CLOSE)'
  ORDER BY query COLLATE "C";
SET pg_stat_statements.track_utility = FALSE;

RESET pg_stat_statements.track;
RESET parallel_leader_participation;
DROP TABLE pgss_parallel_trig_tab;
DROP FUNCTION pgss_parallel_trig_func();
DROP FUNCTION pgss_parallel_fail();
DROP FUNCTION pgss_parallel_explain_blks(text);
DROP FUNCTION pgss_parallel_outer();
DROP FUNCTION pgss_parallel_nested_count();

DROP TABLE pgss_parallel_tab;
