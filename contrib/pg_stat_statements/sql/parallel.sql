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

RESET parallel_leader_participation;
DROP FUNCTION pgss_parallel_nested_count();

DROP TABLE pgss_parallel_tab;
