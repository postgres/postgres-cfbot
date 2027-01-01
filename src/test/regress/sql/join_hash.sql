--
-- exercises for the hash join code
--

begin;

set local min_parallel_table_scan_size = 0;
set local parallel_setup_cost = 0;
set local enable_hashjoin = on;

-- Extract bucket and batch counts from an explain analyze plan.  In
-- general we can't make assertions about how many batches (or
-- buckets) will be required because it can vary, but we can in some
-- special cases and we can check for growth.
create or replace function find_hash(node json)
returns json language plpgsql
as
$$
declare
  x json;
  child json;
begin
  if node->>'Node Type' = 'Hash' then
    return node;
  else
    for child in select json_array_elements(node->'Plans')
    loop
      x := find_hash(child);
      if x is not null then
        return x;
      end if;
    end loop;
    return null;
  end if;
end;
$$;
create or replace function hash_join_batches(query text)
returns table (original int, final int) language plpgsql
as
$$
declare
  whole_plan json;
  hash_node json;
begin
  for whole_plan in
    execute 'explain (analyze, format ''json'') ' || query
  loop
    hash_node := find_hash(json_extract_path(whole_plan, '0', 'Plan'));
    original := hash_node->>'Original Hash Batches';
    final := hash_node->>'Hash Batches';
    return next;
  end loop;
end;
$$;

-- Make a simple relation with well distributed keys and correctly
-- estimated size.
create table simple as
  select generate_series(1, 20000) AS id, 'aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa';
insert into simple values (null, null);
alter table simple set (parallel_workers = 2);
analyze simple;

-- Make a relation whose size we will under-estimate.  We want stats
-- to say 1000 rows, but actually there are 20,000 rows.
create table bigger_than_it_looks as
  select generate_series(1, 20000) as id, 'aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa';
alter table bigger_than_it_looks set (autovacuum_enabled = 'false');
alter table bigger_than_it_looks set (parallel_workers = 2);
analyze bigger_than_it_looks;
update pg_class set reltuples = 1000 where relname = 'bigger_than_it_looks';

-- Make a relation whose size we underestimate and that also has a
-- kind of skew that breaks our batching scheme.  We want stats to say
-- 2 rows, but actually there are 20,000 rows with the same key.
create table extremely_skewed (id int, t text);
alter table extremely_skewed set (autovacuum_enabled = 'false');
alter table extremely_skewed set (parallel_workers = 2);
analyze extremely_skewed;
insert into extremely_skewed
  select 42 as id, 'aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa'
  from generate_series(1, 20000);
update pg_class
  set reltuples = 2, relpages = pg_relation_size('extremely_skewed') / 8192
  where relname = 'extremely_skewed';

-- Make a relation with several enormous tuples.
create table wide as select generate_series(1, 3) as id, rpad('', 320000, 'x') as t;
alter table wide set (parallel_workers = 2);

-- The "optimal" case: the hash table fits in memory; we plan for 1
-- batch, we stick to that number, and peak memory usage stays within
-- our work_mem budget

-- non-parallel
savepoint settings;
set local max_parallel_workers_per_gather = 0;
set local work_mem = '4MB';
set local hash_mem_multiplier = 1.0;
explain (costs off)
  select count(*) from simple r join simple s using (id);
select count(*) from simple r join simple s using (id);
select original > 1 as initially_multibatch, final > original as increased_batches
  from hash_join_batches(
$$
  select count(*) from simple r join simple s using (id);
$$);
rollback to settings;

-- parallel with parallel-oblivious hash join
savepoint settings;
set local max_parallel_workers_per_gather = 2;
set local work_mem = '4MB';
set local hash_mem_multiplier = 1.0;
set local enable_parallel_hash = off;
explain (costs off)
  select count(*) from simple r join simple s using (id);
select count(*) from simple r join simple s using (id);
select original > 1 as initially_multibatch, final > original as increased_batches
  from hash_join_batches(
$$
  select count(*) from simple r join simple s using (id);
$$);
rollback to settings;

-- parallel with parallel-aware hash join
savepoint settings;
set local max_parallel_workers_per_gather = 2;
set local work_mem = '4MB';
set local hash_mem_multiplier = 1.0;
set local enable_parallel_hash = on;
explain (costs off)
  select count(*) from simple r join simple s using (id);
select count(*) from simple r join simple s using (id);
select original > 1 as initially_multibatch, final > original as increased_batches
  from hash_join_batches(
$$
  select count(*) from simple r join simple s using (id);
$$);
rollback to settings;

-- The "good" case: batches required, but we plan the right number; we
-- plan for some number of batches, and we stick to that number, and
-- peak memory usage says within our work_mem budget

-- non-parallel
savepoint settings;
set local max_parallel_workers_per_gather = 0;
set local work_mem = '128kB';
set local hash_mem_multiplier = 1.0;
explain (costs off)
  select count(*) from simple r join simple s using (id);
select count(*) from simple r join simple s using (id);
select original > 1 as initially_multibatch, final > original as increased_batches
  from hash_join_batches(
$$
  select count(*) from simple r join simple s using (id);
$$);
rollback to settings;

-- parallel with parallel-oblivious hash join
savepoint settings;
set local max_parallel_workers_per_gather = 2;
set local work_mem = '128kB';
set local hash_mem_multiplier = 1.0;
set local enable_parallel_hash = off;
explain (costs off)
  select count(*) from simple r join simple s using (id);
select count(*) from simple r join simple s using (id);
select original > 1 as initially_multibatch, final > original as increased_batches
  from hash_join_batches(
$$
  select count(*) from simple r join simple s using (id);
$$);
rollback to settings;

-- parallel with parallel-aware hash join
savepoint settings;
set local max_parallel_workers_per_gather = 2;
set local work_mem = '192kB';
set local hash_mem_multiplier = 1.0;
set local enable_parallel_hash = on;
explain (costs off)
  select count(*) from simple r join simple s using (id);
select count(*) from simple r join simple s using (id);
select original > 1 as initially_multibatch, final > original as increased_batches
  from hash_join_batches(
$$
  select count(*) from simple r join simple s using (id);
$$);
-- parallel full multi-batch hash join
select count(*) from simple r full outer join simple s using (id);
rollback to settings;

-- The "bad" case: during execution we need to increase number of
-- batches; in this case we plan for 1 batch, and increase at least a
-- couple of times, and peak memory usage stays within our work_mem
-- budget

-- non-parallel
savepoint settings;
set local max_parallel_workers_per_gather = 0;
set local work_mem = '128kB';
set local hash_mem_multiplier = 1.0;
explain (costs off)
  select count(*) FROM simple r JOIN bigger_than_it_looks s USING (id);
select count(*) FROM simple r JOIN bigger_than_it_looks s USING (id);
select original > 1 as initially_multibatch, final > original as increased_batches
  from hash_join_batches(
$$
  select count(*) FROM simple r JOIN bigger_than_it_looks s USING (id);
$$);
rollback to settings;

-- parallel with parallel-oblivious hash join
savepoint settings;
set local max_parallel_workers_per_gather = 2;
set local work_mem = '128kB';
set local hash_mem_multiplier = 1.0;
set local enable_parallel_hash = off;
explain (costs off)
  select count(*) from simple r join bigger_than_it_looks s using (id);
select count(*) from simple r join bigger_than_it_looks s using (id);
select original > 1 as initially_multibatch, final > original as increased_batches
  from hash_join_batches(
$$
  select count(*) from simple r join bigger_than_it_looks s using (id);
$$);
rollback to settings;

-- parallel with parallel-aware hash join
savepoint settings;
set local max_parallel_workers_per_gather = 1;
set local work_mem = '192kB';
set local hash_mem_multiplier = 1.0;
set local enable_parallel_hash = on;
explain (costs off)
  select count(*) from simple r join bigger_than_it_looks s using (id);
select count(*) from simple r join bigger_than_it_looks s using (id);
select original > 1 as initially_multibatch, final > original as increased_batches
  from hash_join_batches(
$$
  select count(*) from simple r join bigger_than_it_looks s using (id);
$$);
rollback to settings;

-- The "ugly" case: increasing the number of batches during execution
-- doesn't help, so stop trying to fit in work_mem and hope for the
-- best; in this case we plan for 1 batch, increases just once and
-- then stop increasing because that didn't help at all, so we blow
-- right through the work_mem budget and hope for the best...

-- non-parallel
savepoint settings;
set local max_parallel_workers_per_gather = 0;
set local work_mem = '128kB';
set local hash_mem_multiplier = 1.0;
explain (costs off)
  select count(*) from simple r join extremely_skewed s using (id);
select count(*) from simple r join extremely_skewed s using (id);
select * from hash_join_batches(
$$
  select count(*) from simple r join extremely_skewed s using (id);
$$);
rollback to settings;

-- parallel with parallel-oblivious hash join
savepoint settings;
set local max_parallel_workers_per_gather = 2;
set local work_mem = '128kB';
set local hash_mem_multiplier = 1.0;
set local enable_parallel_hash = off;
explain (costs off)
  select count(*) from simple r join extremely_skewed s using (id);
select count(*) from simple r join extremely_skewed s using (id);
select * from hash_join_batches(
$$
  select count(*) from simple r join extremely_skewed s using (id);
$$);
rollback to settings;

-- parallel with parallel-aware hash join
savepoint settings;
set local max_parallel_workers_per_gather = 1;
set local work_mem = '128kB';
set local hash_mem_multiplier = 1.0;
set local enable_parallel_hash = on;
explain (costs off)
  select count(*) from simple r join extremely_skewed s using (id);
select count(*) from simple r join extremely_skewed s using (id);
select * from hash_join_batches(
$$
  select count(*) from simple r join extremely_skewed s using (id);
$$);
rollback to settings;

-- A couple of other hash join tests unrelated to work_mem management.

-- Check that EXPLAIN ANALYZE has data even if the leader doesn't participate
savepoint settings;
set local max_parallel_workers_per_gather = 2;
set local work_mem = '4MB';
set local hash_mem_multiplier = 1.0;
set local parallel_leader_participation = off;
select * from hash_join_batches(
$$
  select count(*) from simple r join simple s using (id);
$$);
rollback to settings;

-- Exercise rescans.  We'll turn off parallel_leader_participation so
-- that we can check that instrumentation comes back correctly.

create table join_foo as select generate_series(1, 3) as id, 'xxxxx'::text as t;
alter table join_foo set (parallel_workers = 0);
create table join_bar as select generate_series(1, 10000) as id, 'xxxxx'::text as t;
alter table join_bar set (parallel_workers = 2);
analyze join_foo, join_bar;

-- multi-batch with rescan, parallel-oblivious
savepoint settings;
set enable_parallel_hash = off;
set parallel_leader_participation = off;
set min_parallel_table_scan_size = 0;
set parallel_setup_cost = 0;
set parallel_tuple_cost = 0;
set max_parallel_workers_per_gather = 2;
set enable_material = off;
set enable_mergejoin = off;
set work_mem = '64kB';
set hash_mem_multiplier = 1.0;
explain (costs off)
  select count(*) from join_foo
    left join (select b1.id, b1.t from join_bar b1 join join_bar b2 using (id)) ss
    on join_foo.id < ss.id + 1 and join_foo.id > ss.id - 1;
select count(*) from join_foo
  left join (select b1.id, b1.t from join_bar b1 join join_bar b2 using (id)) ss
  on join_foo.id < ss.id + 1 and join_foo.id > ss.id - 1;
select final > 1 as multibatch
  from hash_join_batches(
$$
  select count(*) from join_foo
    left join (select b1.id, b1.t from join_bar b1 join join_bar b2 using (id)) ss
    on join_foo.id < ss.id + 1 and join_foo.id > ss.id - 1;
$$);
rollback to settings;

-- single-batch with rescan, parallel-oblivious
savepoint settings;
set enable_parallel_hash = off;
set parallel_leader_participation = off;
set min_parallel_table_scan_size = 0;
set parallel_setup_cost = 0;
set parallel_tuple_cost = 0;
set max_parallel_workers_per_gather = 2;
set enable_material = off;
set enable_mergejoin = off;
set work_mem = '4MB';
set hash_mem_multiplier = 1.0;
explain (costs off)
  select count(*) from join_foo
    left join (select b1.id, b1.t from join_bar b1 join join_bar b2 using (id)) ss
    on join_foo.id < ss.id + 1 and join_foo.id > ss.id - 1;
select count(*) from join_foo
  left join (select b1.id, b1.t from join_bar b1 join join_bar b2 using (id)) ss
  on join_foo.id < ss.id + 1 and join_foo.id > ss.id - 1;
select final > 1 as multibatch
  from hash_join_batches(
$$
  select count(*) from join_foo
    left join (select b1.id, b1.t from join_bar b1 join join_bar b2 using (id)) ss
    on join_foo.id < ss.id + 1 and join_foo.id > ss.id - 1;
$$);
rollback to settings;

-- multi-batch with rescan, parallel-aware
savepoint settings;
set enable_parallel_hash = on;
set parallel_leader_participation = off;
set min_parallel_table_scan_size = 0;
set parallel_setup_cost = 0;
set parallel_tuple_cost = 0;
set max_parallel_workers_per_gather = 2;
set enable_material = off;
set enable_mergejoin = off;
set work_mem = '64kB';
set hash_mem_multiplier = 1.0;
explain (costs off)
  select count(*) from join_foo
    left join (select b1.id, b1.t from join_bar b1 join join_bar b2 using (id)) ss
    on join_foo.id < ss.id + 1 and join_foo.id > ss.id - 1;
select count(*) from join_foo
  left join (select b1.id, b1.t from join_bar b1 join join_bar b2 using (id)) ss
  on join_foo.id < ss.id + 1 and join_foo.id > ss.id - 1;
select final > 1 as multibatch
  from hash_join_batches(
$$
  select count(*) from join_foo
    left join (select b1.id, b1.t from join_bar b1 join join_bar b2 using (id)) ss
    on join_foo.id < ss.id + 1 and join_foo.id > ss.id - 1;
$$);
rollback to settings;

-- single-batch with rescan, parallel-aware
savepoint settings;
set enable_parallel_hash = on;
set parallel_leader_participation = off;
set min_parallel_table_scan_size = 0;
set parallel_setup_cost = 0;
set parallel_tuple_cost = 0;
set max_parallel_workers_per_gather = 2;
set enable_material = off;
set enable_mergejoin = off;
set work_mem = '4MB';
set hash_mem_multiplier = 1.0;
explain (costs off)
  select count(*) from join_foo
    left join (select b1.id, b1.t from join_bar b1 join join_bar b2 using (id)) ss
    on join_foo.id < ss.id + 1 and join_foo.id > ss.id - 1;
select count(*) from join_foo
  left join (select b1.id, b1.t from join_bar b1 join join_bar b2 using (id)) ss
  on join_foo.id < ss.id + 1 and join_foo.id > ss.id - 1;
select final > 1 as multibatch
  from hash_join_batches(
$$
  select count(*) from join_foo
    left join (select b1.id, b1.t from join_bar b1 join join_bar b2 using (id)) ss
    on join_foo.id < ss.id + 1 and join_foo.id > ss.id - 1;
$$);
rollback to settings;

-- A full outer join where every record is matched.

-- non-parallel
savepoint settings;
set local max_parallel_workers_per_gather = 0;
explain (costs off)
     select  count(*) from simple r full outer join simple s using (id);
select  count(*) from simple r full outer join simple s using (id);
rollback to settings;

-- parallelism not possible with parallel-oblivious full hash join
savepoint settings;
set enable_parallel_hash = off;
set local max_parallel_workers_per_gather = 2;
explain (costs off)
     select  count(*) from simple r full outer join simple s using (id);
select  count(*) from simple r full outer join simple s using (id);
rollback to settings;

-- parallelism is possible with parallel-aware full hash join
savepoint settings;
set local max_parallel_workers_per_gather = 2;
explain (costs off)
     select  count(*) from simple r full outer join simple s using (id);
select  count(*) from simple r full outer join simple s using (id);
rollback to settings;

-- A full outer join where every record is not matched.

-- non-parallel
savepoint settings;
set local max_parallel_workers_per_gather = 0;
explain (costs off)
     select  count(*) from simple r full outer join simple s on (r.id = 0 - s.id);
select  count(*) from simple r full outer join simple s on (r.id = 0 - s.id);
rollback to settings;

-- parallelism not possible with parallel-oblivious full hash join
savepoint settings;
set enable_parallel_hash = off;
set local max_parallel_workers_per_gather = 2;
explain (costs off)
     select  count(*) from simple r full outer join simple s on (r.id = 0 - s.id);
select  count(*) from simple r full outer join simple s on (r.id = 0 - s.id);
rollback to settings;

-- parallelism is possible with parallel-aware full hash join
savepoint settings;
set local max_parallel_workers_per_gather = 2;
explain (costs off)
     select  count(*) from simple r full outer join simple s on (r.id = 0 - s.id);
select  count(*) from simple r full outer join simple s on (r.id = 0 - s.id);
rollback to settings;


-- exercise special code paths for huge tuples (note use of non-strict
-- expression and left join required to get the detoasted tuple into
-- the hash table)

-- parallel with parallel-aware hash join (hits ExecParallelHashLoadTuple and
-- sts_puttuple oversized tuple cases because it's multi-batch)
savepoint settings;
set max_parallel_workers_per_gather = 2;
set enable_parallel_hash = on;
set work_mem = '128kB';
set hash_mem_multiplier = 1.0;
explain (costs off)
  select length(max(s.t))
  from wide left join (select id, coalesce(t, '') || '' as t from wide where id < 3) s using (id);
select length(max(s.t))
from wide left join (select id, coalesce(t, '') || '' as t from wide where id < 3) s using (id);
select final > 1 as multibatch
  from hash_join_batches(
$$
  select length(max(s.t))
  from wide left join (select id, coalesce(t, '') || '' as t from wide where id < 3) s using (id);
$$);
rollback to settings;


-- Hash join reuses the HOT status bit to indicate match status. This can only
-- be guaranteed to produce correct results if all the hash join tuple match
-- bits are reset before reuse. This is done upon loading them into the
-- hashtable.
SAVEPOINT settings;
SET enable_parallel_hash = on;
SET min_parallel_table_scan_size = 0;
SET parallel_setup_cost = 0;
SET parallel_tuple_cost = 0;
CREATE TABLE hjtest_matchbits_t1(id int);
CREATE TABLE hjtest_matchbits_t2(id int);
INSERT INTO hjtest_matchbits_t1 VALUES (1);
INSERT INTO hjtest_matchbits_t2 VALUES (2);
-- Update should create a HOT tuple. If this status bit isn't cleared, we won't
-- correctly emit the NULL-extended unmatching tuple in full hash join.
UPDATE hjtest_matchbits_t2 set id = 2;
SELECT * FROM hjtest_matchbits_t1 t1 FULL JOIN hjtest_matchbits_t2 t2 ON t1.id = t2.id
  ORDER BY t1.id;
-- Test serial full hash join.
-- Resetting parallel_setup_cost should force a serial plan.
-- Just to be safe, however, set enable_parallel_hash to off, as parallel full
-- hash joins are only supported with shared hashtables.
RESET parallel_setup_cost;
SET enable_parallel_hash = off;
SELECT * FROM hjtest_matchbits_t1 t1 FULL JOIN hjtest_matchbits_t2 t2 ON t1.id = t2.id;
ROLLBACK TO settings;

--
-- Retain spilled multi-batch serial hash tables across rescans.
--
SAVEPOINT settings;
SET LOCAL max_parallel_workers_per_gather = 0;
SET LOCAL work_mem = '128kB';
SET LOCAL hash_mem_multiplier = 1.0;
SET LOCAL enable_material = off;
SET LOCAL enable_mergejoin = off;
SET LOCAL enable_nestloop = on;
SET LOCAL join_collapse_limit = 1;

CREATE OR REPLACE FUNCTION find_hashjoin(node json)
RETURNS json LANGUAGE plpgsql AS
$$
DECLARE
  x json;
  child json;
BEGIN
  IF node->>'Node Type' = 'Hash Join' THEN
    RETURN node;
  END IF;
  FOR child IN SELECT json_array_elements(node->'Plans') LOOP
    x := find_hashjoin(child);
    IF x IS NOT NULL THEN
      RETURN x;
    END IF;
  END LOOP;
  RETURN NULL;
END;
$$;

CREATE OR REPLACE FUNCTION hash_join_rescan_stats(query text)
RETURNS TABLE (original int, final int, loops int, hj_loops int, temp_written bigint)
LANGUAGE plpgsql AS
$$
DECLARE
  whole_plan json;
  hj_node json;
  hash_node json;
BEGIN
  FOR whole_plan IN
    EXECUTE 'EXPLAIN (ANALYZE, BUFFERS, FORMAT ''json'') ' || query
  LOOP
    hj_node := find_hashjoin(json_extract_path(whole_plan, '0', 'Plan'));
    hash_node := find_hash(hj_node);
    original := hash_node->>'Original Hash Batches';
    final := hash_node->>'Hash Batches';
    loops := (hash_node->>'Actual Loops')::int;
    hj_loops := (hj_node->>'Actual Loops')::int;
    temp_written := coalesce((hj_node->>'Temp Written Blocks')::bigint, 0);
    RETURN NEXT;
  END LOOP;
END;
$$;

-- Basic NestLoop rescan over a multi-batch HashJoin
EXPLAIN (COSTS OFF)
SELECT v.pass, count(ss.id)
FROM (VALUES (1), (2), (3)) v(pass)
LEFT JOIN (SELECT r.id FROM simple r JOIN simple s ON r.id = s.id OFFSET 0) ss ON true
GROUP BY v.pass ORDER BY v.pass;

SELECT v.pass, count(ss.id)
FROM (VALUES (1), (2), (3)) v(pass)
LEFT JOIN (SELECT r.id FROM simple r JOIN simple s ON r.id = s.id OFFSET 0) ss ON true
GROUP BY v.pass ORDER BY v.pass;

SELECT original > 1 AS multibatch, final >= original AS sane, hj_loops, loops
FROM hash_join_rescan_stats($$
  SELECT v.pass, count(ss.id)
  FROM (VALUES (1), (2), (3)) v(pass)
  LEFT JOIN (SELECT r.id FROM simple r JOIN simple s ON r.id = s.id OFFSET 0) ss ON true
  GROUP BY v.pass
$$);

-- Dynamic batch growth (1 -> N) on rescan
SAVEPOINT grow_settings;
SET LOCAL work_mem = '256kB';
SELECT v.pass, count(ss.id)
FROM (VALUES (1), (2), (3)) v(pass)
LEFT JOIN (SELECT r.id FROM simple r JOIN bigger_than_it_looks b ON r.id = b.id OFFSET 0) ss ON true
GROUP BY v.pass ORDER BY v.pass;

SELECT original = 1 AS started_one, final > 1 AS grew, hj_loops, loops
FROM hash_join_rescan_stats($$
  SELECT v.pass, count(ss.id)
  FROM (VALUES (1), (2), (3)) v(pass)
  LEFT JOIN (SELECT r.id FROM simple r JOIN bigger_than_it_looks b ON r.id = b.id OFFSET 0) ss ON true
  GROUP BY v.pass
$$);
ROLLBACK TO grow_settings;

-- Skewed outer relation with NULLs for skew retention and join-type tests
CREATE TEMP TABLE hj_skew_outer AS
  SELECT CASE WHEN i <= 3000 THEN ((i - 1) / 600) + 1 ELSE i END AS id,
         lpad(i::text, 32, 'x') AS pad
  FROM generate_series(1, 6000) i
  UNION ALL SELECT NULL::int, 'null_o1'
  UNION ALL SELECT NULL::int, 'null_o2';
CREATE TEMP TABLE hj_skew_inner AS
  SELECT i AS id, lpad(i::text, 32, 'y') AS pad
  FROM generate_series(1, 7000) i
  WHERE i % 2 = 0 OR i IN (1, 3, 5)
  UNION ALL SELECT 1, 'dup_1'
  UNION ALL SELECT 3, 'dup_3'
  UNION ALL SELECT NULL::int, 'null_i1';
ANALYZE hj_skew_outer, hj_skew_inner;

SAVEPOINT skew_settings;
SET LOCAL work_mem = '64kB';

-- Pass 1 probes only skew MCVs (skipping later batches); Pass 2 probes all
SELECT v.pass, count(ss.iid)
FROM (VALUES (1, 5), (2, 10000), (3, 5)) v(pass, max_id)
LEFT JOIN LATERAL (
  SELECT i.id AS iid FROM hj_skew_outer o JOIN hj_skew_inner i ON o.id = i.id
  WHERE o.id <= v.max_id OFFSET 0
) ss ON true
GROUP BY v.pass ORDER BY v.pass;

SELECT original > 1 AS multibatch, hj_loops, loops
FROM hash_join_rescan_stats($$
  SELECT v.pass, count(ss.iid)
  FROM (VALUES (1, 5), (2, 10000), (3, 5)) v(pass, max_id)
  LEFT JOIN LATERAL (
    SELECT i.id AS iid FROM hj_skew_outer o JOIN hj_skew_inner i ON o.id = i.id
    WHERE o.id <= v.max_id OFFSET 0
  ) ss ON true
  GROUP BY v.pass
$$);

-- RIGHT JOIN with varying outer filters (skew match reset, null_tuple_store, empty outer)
SELECT v.pass,
       count(*) FILTER (WHERE ss.iid = 1) AS id1_rows,
       count(*) FILTER (WHERE ss.iid = 1 AND ss.oid IS NULL) AS id1_unmatched,
       count(*) FILTER (WHERE ss.iid IS NULL) AS null_inner,
       count(*) AS total_rows
FROM (VALUES (1, 0), (2, 1), (3, 100000), (4, 0)) v(pass, min_id)
LEFT JOIN LATERAL (
  SELECT o.id AS oid, i.id AS iid
  FROM hj_skew_outer o RIGHT JOIN hj_skew_inner i ON o.id = i.id AND o.id > v.min_id
  OFFSET 0
) ss ON true
GROUP BY v.pass ORDER BY v.pass;

SELECT original > 1 AS multibatch, hj_loops, loops
FROM hash_join_rescan_stats($$
  SELECT v.pass, count(ss.iid)
  FROM (VALUES (1, 0), (2, 1), (3, 100000), (4, 0)) v(pass, min_id)
  LEFT JOIN LATERAL (
    SELECT o.id AS oid, i.id AS iid
    FROM hj_skew_outer o RIGHT JOIN hj_skew_inner i ON o.id = i.id AND o.id > v.min_id
    OFFSET 0
  ) ss ON true
  GROUP BY v.pass
$$);

-- FULL, RIGHT ANTI, and RIGHT SEMI joins across rescans
SELECT v.pass, count(ss.*) AS cnt, count(ss.oid) AS o_cnt, count(ss.iid) AS i_cnt
FROM (VALUES (1), (2), (3)) v(pass)
LEFT JOIN (SELECT o.id AS oid, i.id AS iid
           FROM hj_skew_outer o FULL JOIN hj_skew_inner i ON o.id = i.id OFFSET 0) ss ON true
GROUP BY v.pass ORDER BY v.pass;

SELECT original > 1 AS multibatch, hj_loops, loops
FROM hash_join_rescan_stats($$
  SELECT v.pass, count(ss.*)
  FROM (VALUES (1), (2), (3)) v(pass)
  LEFT JOIN (SELECT o.id AS oid, i.id AS iid
             FROM hj_skew_outer o FULL JOIN hj_skew_inner i ON o.id = i.id OFFSET 0) ss ON true
  GROUP BY v.pass
$$);

SELECT v.pass, count(ss.id)
FROM (VALUES (1), (2), (3)) v(pass)
LEFT JOIN (SELECT coalesce(i.id, -1) AS id FROM hj_skew_inner i
           WHERE NOT EXISTS (SELECT 1 FROM hj_skew_outer o WHERE o.id = i.id) OFFSET 0) ss ON true
GROUP BY v.pass ORDER BY v.pass;

SELECT original > 1 AS multibatch, hj_loops, loops
FROM hash_join_rescan_stats($$
  SELECT v.pass, count(ss.id)
  FROM (VALUES (1), (2), (3)) v(pass)
  LEFT JOIN (SELECT coalesce(i.id, -1) AS id FROM hj_skew_inner i
             WHERE NOT EXISTS (SELECT 1 FROM hj_skew_outer o WHERE o.id = i.id) OFFSET 0) ss ON true
  GROUP BY v.pass
$$);

SELECT v.pass, count(ss.id)
FROM (VALUES (1), (2), (3)) v(pass)
LEFT JOIN (SELECT i.id FROM hj_skew_inner i
           WHERE EXISTS (SELECT 1 FROM hj_skew_outer o WHERE o.id = i.id) OFFSET 0) ss ON true
GROUP BY v.pass ORDER BY v.pass;

SELECT original > 1 AS multibatch, hj_loops, loops
FROM hash_join_rescan_stats($$
  SELECT v.pass, count(ss.id)
  FROM (VALUES (1), (2), (3)) v(pass)
  LEFT JOIN (SELECT i.id FROM hj_skew_inner i
             WHERE EXISTS (SELECT 1 FROM hj_skew_outer o WHERE o.id = i.id) OFFSET 0) ss ON true
  GROUP BY v.pass
$$);

-- Regular Hash Semi and Hash Anti joins across rescans
SAVEPOINT semi_anti_settings;
SET LOCAL enable_hashagg = off;

SELECT v.pass, count(ss.id)
FROM (VALUES (1), (2), (3)) v(pass)
LEFT JOIN (SELECT o.id FROM hj_skew_outer o
           WHERE EXISTS (SELECT 1 FROM hj_skew_inner i WHERE i.id = o.id) OFFSET 0) ss ON true
GROUP BY v.pass ORDER BY v.pass;

SELECT original > 1 AS multibatch, hj_loops, loops
FROM hash_join_rescan_stats($$
  SELECT v.pass, count(ss.id)
  FROM (VALUES (1), (2), (3)) v(pass)
  LEFT JOIN (SELECT o.id FROM hj_skew_outer o
             WHERE EXISTS (SELECT 1 FROM hj_skew_inner i WHERE i.id = o.id) OFFSET 0) ss ON true
  GROUP BY v.pass
$$);

SELECT v.pass, count(ss.id)
FROM (VALUES (1), (2), (3)) v(pass)
LEFT JOIN (SELECT o.id FROM hj_skew_outer o
           WHERE NOT EXISTS (SELECT 1 FROM hj_skew_inner i WHERE i.id = o.id) OFFSET 0) ss ON true
GROUP BY v.pass ORDER BY v.pass;

SELECT original > 1 AS multibatch, hj_loops, loops
FROM hash_join_rescan_stats($$
  SELECT v.pass, count(ss.id)
  FROM (VALUES (1), (2), (3)) v(pass)
  LEFT JOIN (SELECT o.id FROM hj_skew_outer o
             WHERE NOT EXISTS (SELECT 1 FROM hj_skew_inner i WHERE i.id = o.id) OFFSET 0) ss ON true
  GROUP BY v.pass
$$);

ROLLBACK TO semi_anti_settings;

-- Skew bucket eviction during Pass 1 build
CREATE TEMP TABLE hj_skew_evict_inner AS
  SELECT (i % 5) + 1 AS id, lpad(i::text, 240, 'y') AS pad FROM generate_series(1, 100) i
  UNION ALL
  SELECT i AS id, lpad(i::text, 64, 'z') AS pad FROM generate_series(6, 3000) i;
ANALYZE hj_skew_evict_inner;

SELECT v.pass, count(ss.iid)
FROM (VALUES (1), (2), (3)) v(pass)
LEFT JOIN (SELECT i.id AS iid FROM hj_skew_outer o JOIN hj_skew_evict_inner i ON o.id = i.id OFFSET 0) ss ON true
GROUP BY v.pass ORDER BY v.pass;

SELECT original > 1 AS multibatch, hj_loops, loops
FROM hash_join_rescan_stats($$
  SELECT v.pass, count(ss.iid)
  FROM (VALUES (1), (2), (3)) v(pass)
  LEFT JOIN (SELECT i.id AS iid FROM hj_skew_outer o JOIN hj_skew_evict_inner i ON o.id = i.id OFFSET 0) ss ON true
  GROUP BY v.pass
$$);

-- Interrupted Pass 1 (leftover outer batch cleanup and warm batch-0 match-flag reset)
SELECT v.x
FROM (VALUES (600), (-1), (10000), (-1), (20001)) AS v(x)
WHERE EXISTS (SELECT 1
              FROM (SELECT r.id FROM simple r JOIN simple s ON r.id = s.id OFFSET 0) ss
              WHERE ss.id > 500 AND ss.id < v.x)
ORDER BY v.x;

SELECT final > 1 AS multibatch, hj_loops, loops
FROM hash_join_rescan_stats($$
  SELECT v.x
  FROM (VALUES (600), (-1), (10000), (-1)) AS v(x)
  WHERE EXISTS (SELECT 1
                FROM (SELECT r.id FROM simple r JOIN simple s ON r.id = s.id OFFSET 0) ss
                WHERE ss.id > 500 AND ss.id < v.x)
$$);

SELECT v.x
FROM (VALUES (2), (3), (2)) AS v(x)
WHERE EXISTS (SELECT 1
              FROM (SELECT i.id FROM hj_skew_outer o RIGHT JOIN hj_skew_inner i ON o.id = i.id OFFSET 0) ss
              WHERE ss.id < v.x)
ORDER BY v.x;

-- Parameterless and correlated SubPlans
SELECT v.x
FROM (VALUES (-1), (5), (20001)) AS v(x)
WHERE v.x < ALL (SELECT r.id FROM simple r JOIN simple s ON r.id = s.id)
ORDER BY v.x;

SELECT original > 1 AS multibatch, hj_loops, loops
FROM hash_join_rescan_stats($$
  SELECT v.x
  FROM (VALUES (-1), (5), (20001)) AS v(x)
  WHERE v.x < ALL (SELECT r.id FROM simple r JOIN simple s ON r.id = s.id)
$$);

SELECT v.x,
       (SELECT count(i.pad) FROM simple r JOIN hj_skew_inner i ON r.id = i.id WHERE r.id > v.x * 0) AS cnt
FROM (VALUES (1), (2), (3)) v(x) ORDER BY v.x;

SELECT original > 1 AS multibatch, hj_loops, loops
FROM hash_join_rescan_stats($$
  SELECT v.x,
         (SELECT count(i.pad) FROM simple r JOIN hj_skew_inner i ON r.id = i.id WHERE r.id > v.x * 0) AS cnt
  FROM (VALUES (1), (2), (3)) v(x)
$$);

-- Empty inner table planned as multi-batch (INNER vs LEFT join)
CREATE TEMP TABLE hj_empty_inner (id int, pad text);
ALTER TABLE hj_empty_inner SET (autovacuum_enabled = 'false');
INSERT INTO hj_empty_inner SELECT i, lpad(i::text, 64, 'z') FROM generate_series(1, 5000) i;
ANALYZE hj_empty_inner;
DELETE FROM hj_empty_inner;

SELECT v.pass, count(ss.id)
FROM (VALUES (1), (2), (3)) v(pass)
LEFT JOIN (SELECT r.id FROM simple r JOIN hj_empty_inner e ON r.id = e.id OFFSET 0) ss ON true
GROUP BY v.pass ORDER BY v.pass;

SELECT v.pass, count(ss.id)
FROM (VALUES (1), (2), (3)) v(pass)
LEFT JOIN (SELECT r.id FROM simple r LEFT JOIN hj_empty_inner e ON r.id = e.id OFFSET 0) ss ON true
GROUP BY v.pass ORDER BY v.pass;

SELECT original > 1 AS multibatch, hj_loops, loops
FROM hash_join_rescan_stats($$
  SELECT v.pass, count(ss.id)
  FROM (VALUES (1), (2), (3)) v(pass)
  LEFT JOIN (SELECT r.id FROM simple r JOIN hj_empty_inner e ON r.id = e.id OFFSET 0) ss ON true
  GROUP BY v.pass
$$);

-- Join and partitioned Append underneath Hash
CREATE TEMP TABLE hj_part_inner (p int NOT NULL, id int NOT NULL, pad text NOT NULL)
  PARTITION BY LIST (p);
CREATE TEMP TABLE hj_part_inner_1 PARTITION OF hj_part_inner FOR VALUES IN (1);
CREATE TEMP TABLE hj_part_inner_2 PARTITION OF hj_part_inner FOR VALUES IN (2);
INSERT INTO hj_part_inner SELECT 1, i, repeat('p', 64) FROM generate_series(1, 3000) i;
ANALYZE hj_part_inner;

SELECT v.pass, count(ss.id)
FROM (VALUES (1), (2), (3)) v(pass)
LEFT JOIN (
  SELECT r.id FROM simple r
  JOIN (SELECT p.id, p.pad FROM hj_part_inner p JOIN simple s2 ON p.id = s2.id
        WHERE p.p = current_setting('server_version_num')::int * 0 + 1) h ON r.id = h.id
  OFFSET 0
) ss ON true
GROUP BY v.pass ORDER BY v.pass;

SELECT original > 1 AS multibatch, hj_loops, loops
FROM hash_join_rescan_stats($$
  SELECT v.pass, count(ss.id)
  FROM (VALUES (1), (2), (3)) v(pass)
  LEFT JOIN (
    SELECT r.id FROM simple r
    JOIN (SELECT p.id, p.pad FROM hj_part_inner p JOIN simple s2 ON p.id = s2.id
          WHERE p.p = current_setting('server_version_num')::int * 0 + 1) h ON r.id = h.id
    OFFSET 0
  ) ss ON true
  GROUP BY v.pass
$$);

-- Late batch growth during curbatch >= 1 across passes (repartitioning stale files)
SAVEPOINT grow_late_settings;
SET LOCAL work_mem = '96kB';
CREATE TEMP TABLE hj_grow_inner (id int, pad text);
ALTER TABLE hj_grow_inner SET (autovacuum_enabled = 'false');
INSERT INTO hj_grow_inner SELECT i, repeat('d', 160) FROM generate_series(1, 300) i;
ANALYZE hj_grow_inner;
INSERT INTO hj_grow_inner
SELECT k, repeat('d', 160)
FROM (VALUES (6, 100), (7, 100), (1, 400), (3, 400)) v(k, n),
     LATERAL generate_series(1, v.n);
UPDATE pg_class
  SET reltuples = 600,
      relpages = pg_relation_size('hj_grow_inner') / current_setting('block_size')::int
  WHERE oid = 'hj_grow_inner'::regclass;

CREATE TEMP TABLE hj_grow_outer AS
  SELECT v.pass, v.k AS id, repeat('o', 160) AS opad
  FROM (VALUES (1, 15), (2, 6), (3, 5), (3, 1), (4, 2)) v(pass, k),
       generate_series(1, 500);
ANALYZE hj_grow_outer;

SELECT v.pass, count(ss.pad)
FROM (VALUES (1), (2), (3), (4)) v(pass)
LEFT JOIN LATERAL (
  SELECT i.pad, o.opad FROM hj_grow_outer o JOIN hj_grow_inner i ON o.id = i.id
  WHERE o.pass = v.pass OFFSET 0
) ss ON true
GROUP BY v.pass ORDER BY v.pass;

SELECT original > 1 AS started_mb, final > original AS grew_later, hj_loops, loops
FROM hash_join_rescan_stats($$
  SELECT v.pass, count(ss.pad), count(ss.opad)
  FROM (VALUES (1), (2), (3), (4)) v(pass)
  LEFT JOIN LATERAL (
    SELECT i.pad, o.opad FROM hj_grow_outer o JOIN hj_grow_inner i ON o.id = i.id
    WHERE o.pass = v.pass OFFSET 0
  ) ss ON true
  GROUP BY v.pass
$$);
ROLLBACK TO grow_late_settings;

-- Pass-2 on-rescan fallback: outer-loop-parameterized Hash, spilling HashAgg, plan_rows = 1
SELECT a.id,
       (SELECT count(*)
        FROM (VALUES (1), (2), (3)) b(bid)
        JOIN LATERAL (
          SELECT r.id FROM simple r
          JOIN (SELECT id, pad FROM hj_skew_inner WHERE id > a.id * 0 OFFSET 0) d ON d.id = r.id
          WHERE r.id > b.bid * 0 OFFSET 0
        ) hj ON true) AS cnt
FROM (VALUES (1), (2)) a(id) ORDER BY a.id;

SELECT final > 1 AS multibatch, hj_loops, loops
FROM hash_join_rescan_stats($$
  SELECT a.id,
         (SELECT count(*)
          FROM (VALUES (1), (2), (3)) b(bid)
          JOIN LATERAL (
            SELECT r.id FROM simple r
            JOIN (SELECT id, pad FROM hj_skew_inner WHERE id > a.id * 0 OFFSET 0) d ON d.id = r.id
            WHERE r.id > b.bid * 0 OFFSET 0
          ) hj ON true) AS cnt
  FROM (VALUES (1), (2)) a(id)
$$);

SAVEPOINT spill_agg_settings;
SET LOCAL enable_sort = off;
SELECT original > 1 AS multibatch, hj_loops, loops
FROM hash_join_rescan_stats($$
  SELECT v.pass, count(ss.g)
  FROM (VALUES (1), (2), (3), (4)) v(pass)
  LEFT JOIN (SELECT r.id % 3000 AS g, count(*) FROM simple r JOIN hj_skew_inner i ON r.id = i.id
             GROUP BY r.id % 3000 OFFSET 0) ss ON true
  GROUP BY v.pass
$$);
ROLLBACK TO spill_agg_settings;

CREATE TEMP TABLE hj_est1_outer (pass int);
ALTER TABLE hj_est1_outer SET (autovacuum_enabled = 'false');
INSERT INTO hj_est1_outer SELECT g FROM generate_series(1, 4) g;
ANALYZE hj_est1_outer;
UPDATE pg_class SET reltuples = 1 WHERE oid = 'hj_est1_outer'::regclass;

SELECT original > 1 AS multibatch, hj_loops, loops
FROM hash_join_rescan_stats($$
  SELECT o.pass, count(ss.id)
  FROM hj_est1_outer o
  LEFT JOIN (SELECT r.id FROM simple r JOIN hj_skew_inner i ON r.id = i.id OFFSET 0) ss ON true
  GROUP BY o.pass
$$);

-- On-rescan retention clears when a param change invalidates the hash table
WITH first_rep AS (
  SELECT temp_written AS tw FROM hash_join_rescan_stats($$
    SELECT a.id,
           (SELECT count(*) FROM (VALUES (1),(2)) b(bid)
            JOIN LATERAL (
              SELECT r.id FROM simple r
              JOIN (SELECT id, pad FROM hj_skew_inner WHERE id > a.id * 0 OFFSET 0) d ON d.id = r.id
              WHERE r.id > b.bid * 0 OFFSET 0
            ) hj ON true WHERE b.bid <= a.n)
    FROM (VALUES (1, 2), (2, 1), (3, 1), (4, 1)) a(id, n)
  $$)
),
last_rep AS (
  SELECT temp_written AS tw FROM hash_join_rescan_stats($$
    SELECT a.id,
           (SELECT count(*) FROM (VALUES (1),(2)) b(bid)
            JOIN LATERAL (
              SELECT r.id FROM simple r
              JOIN (SELECT id, pad FROM hj_skew_inner WHERE id > a.id * 0 OFFSET 0) d ON d.id = r.id
              WHERE r.id > b.bid * 0 OFFSET 0
            ) hj ON true WHERE b.bid <= a.n)
    FROM (VALUES (1, 1), (2, 1), (3, 1), (4, 2)) a(id, n)
  $$)
)
SELECT f.tw = l.tw AS retain_cleared_on_param_change FROM first_rep f, last_rep l;

-- Same reset when the repeated pass skipped building the hash table (empty outer)
WITH first_rep AS (
  SELECT temp_written AS tw FROM hash_join_rescan_stats($$
    SELECT a.id,
           (SELECT count(*) FROM (VALUES (1),(2)) b(bid)
            JOIN LATERAL (
              SELECT r.id FROM simple r
              LEFT JOIN (SELECT id, pad FROM hj_skew_inner WHERE id > a.id * 0 OFFSET 0) d ON d.id = r.id
              WHERE r.id > CASE WHEN b.bid = 2 THEN 999999 ELSE 0 END OFFSET 0
            ) hj ON true WHERE b.bid <= a.n)
    FROM (VALUES (1, 2), (2, 1), (3, 1), (4, 1)) a(id, n)
  $$)
),
last_rep AS (
  SELECT temp_written AS tw FROM hash_join_rescan_stats($$
    SELECT a.id,
           (SELECT count(*) FROM (VALUES (1),(2)) b(bid)
            JOIN LATERAL (
              SELECT r.id FROM simple r
              LEFT JOIN (SELECT id, pad FROM hj_skew_inner WHERE id > a.id * 0 OFFSET 0) d ON d.id = r.id
              WHERE r.id > CASE WHEN b.bid = 2 THEN 999999 ELSE 0 END OFFSET 0
            ) hj ON true WHERE b.bid <= a.n)
    FROM (VALUES (1, 1), (2, 1), (3, 1), (4, 2)) a(id, n)
  $$)
)
SELECT f.tw = l.tw AS retain_cleared_on_null_ht FROM first_rep f, last_rep l;

-- Buffering Sort, HashAggregate, Materialize, and HashSetOp strip EXEC_FLAG_RESCAN
WITH base AS (
  SELECT temp_written AS tw FROM hash_join_rescan_stats(
    $$ SELECT count(*) FROM simple r JOIN simple s ON r.id = s.id $$)
),
checks(node, q) AS (VALUES
  ('sort', $$ SELECT v.pass, count(ss.id) FROM (VALUES (1),(2)) v(pass)
              LEFT JOIN (SELECT r.id FROM simple r JOIN simple s ON r.id = s.id ORDER BY r.id OFFSET 0) ss ON true
              GROUP BY v.pass $$),
  ('hashagg', $$ SELECT v.pass, count(ss.g) FROM (VALUES (1),(2)) v(pass)
                 LEFT JOIN (SELECT (r.id < 100) AS g, count(*) FROM simple r JOIN simple s ON r.id = s.id
                            GROUP BY (r.id < 100) OFFSET 0) ss ON true
                 GROUP BY v.pass $$),
  ('hashsetop', $$ SELECT v.pass, count(ss.g) FROM (VALUES (1),(2)) v(pass)
                   LEFT JOIN (SELECT r.id % 5 AS g FROM simple r JOIN simple s ON r.id = s.id
                              INTERSECT SELECT i FROM generate_series(0, 4) i) ss ON true
                   GROUP BY v.pass $$)
)
SELECT c.node, s.original > 1 AS mb, s.hj_loops, s.loops, s.temp_written = b.tw AS no_batch0_spill
FROM checks c, base b, LATERAL hash_join_rescan_stats(c.q) s;

SAVEPOINT mat_strip_settings;
SET LOCAL enable_material = on;
WITH base AS (
  SELECT temp_written AS tw FROM hash_join_rescan_stats(
    $$ SELECT count(*) FROM simple r JOIN simple s ON r.id = s.id $$)
)
SELECT 'material' AS node, s.original > 1 AS mb, s.hj_loops, s.loops, s.temp_written = b.tw AS no_batch0_spill
FROM base b, hash_join_rescan_stats(
  $$ SELECT v.pass, count(ss.id) FROM (VALUES (1),(2)) v(pass)
     LEFT JOIN (SELECT r.id FROM simple r JOIN simple s ON r.id = s.id OFFSET 0) ss ON true
     GROUP BY v.pass $$) s;
ROLLBACK TO mat_strip_settings;

ROLLBACK TO skew_settings;
ROLLBACK TO settings;

rollback;

-- Verify that hash key expressions reference the correct
-- nodes. Hashjoin's hashkeys need to reference its outer plan, Hash's
-- need to reference Hash's outer plan (which is below HashJoin's
-- inner plan). It's not trivial to verify that the references are
-- correct (we don't display the hashkeys themselves), but if the
-- hashkeys contain subplan references, those will be displayed. Force
-- subplans to appear just about everywhere.
--
-- Bug report:
-- https://www.postgresql.org/message-id/CAPpHfdvGVegF_TKKRiBrSmatJL2dR9uwFCuR%2BteQ_8tEXU8mxg%40mail.gmail.com
--
BEGIN;
SET LOCAL enable_sort = OFF; -- avoid mergejoins
SET LOCAL from_collapse_limit = 1; -- allows easy changing of join order

CREATE TABLE hjtest_1 (a text, b int, id int, c bool);
CREATE TABLE hjtest_2 (a bool, id int, b text, c int);

INSERT INTO hjtest_1(a, b, id, c) VALUES ('text', 2, 1, false); -- matches
INSERT INTO hjtest_1(a, b, id, c) VALUES ('text', 1, 2, false); -- fails id join condition
INSERT INTO hjtest_1(a, b, id, c) VALUES ('text', 20, 1, false); -- fails < 50
INSERT INTO hjtest_1(a, b, id, c) VALUES ('text', 1, 1, false); -- fails (SELECT hjtest_1.b * 5) = (SELECT hjtest_2.c*5)

INSERT INTO hjtest_2(a, id, b, c) VALUES (true, 1, 'another', 2); -- matches
INSERT INTO hjtest_2(a, id, b, c) VALUES (true, 3, 'another', 7); -- fails id join condition
INSERT INTO hjtest_2(a, id, b, c) VALUES (true, 1, 'another', 90);  -- fails < 55
INSERT INTO hjtest_2(a, id, b, c) VALUES (true, 1, 'another', 3); -- fails (SELECT hjtest_1.b * 5) = (SELECT hjtest_2.c*5)
INSERT INTO hjtest_2(a, id, b, c) VALUES (true, 1, 'text', 1); --  fails hjtest_1.a <> hjtest_2.b;

EXPLAIN (COSTS OFF, VERBOSE)
SELECT hjtest_1.a a1, hjtest_2.a a2,hjtest_1.tableoid::regclass t1, hjtest_2.tableoid::regclass t2
FROM hjtest_1, hjtest_2
WHERE
    hjtest_1.id = (SELECT 1 WHERE hjtest_2.id = 1)
    AND (SELECT hjtest_1.b * 5) = (SELECT hjtest_2.c*5)
    AND (SELECT hjtest_1.b * 5) < 50
    AND (SELECT hjtest_2.c * 5) < 55
    AND hjtest_1.a <> hjtest_2.b;

SELECT hjtest_1.a a1, hjtest_2.a a2,hjtest_1.tableoid::regclass t1, hjtest_2.tableoid::regclass t2
FROM hjtest_1, hjtest_2
WHERE
    hjtest_1.id = (SELECT 1 WHERE hjtest_2.id = 1)
    AND (SELECT hjtest_1.b * 5) = (SELECT hjtest_2.c*5)
    AND (SELECT hjtest_1.b * 5) < 50
    AND (SELECT hjtest_2.c * 5) < 55
    AND hjtest_1.a <> hjtest_2.b;

EXPLAIN (COSTS OFF, VERBOSE)
SELECT hjtest_1.a a1, hjtest_2.a a2,hjtest_1.tableoid::regclass t1, hjtest_2.tableoid::regclass t2
FROM hjtest_2, hjtest_1
WHERE
    hjtest_1.id = (SELECT 1 WHERE hjtest_2.id = 1)
    AND (SELECT hjtest_1.b * 5) = (SELECT hjtest_2.c*5)
    AND (SELECT hjtest_1.b * 5) < 50
    AND (SELECT hjtest_2.c * 5) < 55
    AND hjtest_1.a <> hjtest_2.b;

SELECT hjtest_1.a a1, hjtest_2.a a2,hjtest_1.tableoid::regclass t1, hjtest_2.tableoid::regclass t2
FROM hjtest_2, hjtest_1
WHERE
    hjtest_1.id = (SELECT 1 WHERE hjtest_2.id = 1)
    AND (SELECT hjtest_1.b * 5) = (SELECT hjtest_2.c*5)
    AND (SELECT hjtest_1.b * 5) < 50
    AND (SELECT hjtest_2.c * 5) < 55
    AND hjtest_1.a <> hjtest_2.b;

ROLLBACK;

-- Verify that we behave sanely when the inner hash keys contain parameters
-- (that is, outer or lateral references).  This situation has to defeat
-- re-use of the inner hash table across rescans.
begin;
set local enable_hashjoin = on;

explain (costs off)
select i8.q2, ss.* from
int8_tbl i8,
lateral (select t1.fivethous, i4.f1 from tenk1 t1 join int4_tbl i4
         on t1.fivethous = i4.f1+i8.q2 order by 1,2) ss;

select i8.q2, ss.* from
int8_tbl i8,
lateral (select t1.fivethous, i4.f1 from tenk1 t1 join int4_tbl i4
         on t1.fivethous = i4.f1+i8.q2 order by 1,2) ss;

rollback;
