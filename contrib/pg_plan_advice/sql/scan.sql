LOAD 'pg_plan_advice';
SET max_parallel_workers_per_gather = 0;
SET seq_page_cost = 0.1;
SET random_page_cost = 0.1;
SET cpu_tuple_cost = 0;
SET cpu_index_tuple_cost = 0;

CREATE TABLE scan_table (a int primary key, b text)
	WITH (autovacuum_enabled = false);
INSERT INTO scan_table
	SELECT g, 'some text ' || g FROM generate_series(1, 100000) g;
CREATE INDEX scan_table_b ON scan_table USING brin (b);
VACUUM ANALYZE scan_table;

-- Sequential scan
EXPLAIN (COSTS OFF, PLAN_ADVICE) SELECT * FROM scan_table;

-- Index scan
EXPLAIN (COSTS OFF, PLAN_ADVICE) SELECT * FROM scan_table WHERE a = 1;

-- Index-only scan
EXPLAIN (COSTS OFF, PLAN_ADVICE) SELECT a FROM scan_table WHERE a = 1;

-- Bitmap heap scan
EXPLAIN (COSTS OFF, PLAN_ADVICE) SELECT * FROM scan_table
	WHERE b > 'some text 8';

-- TID scan
EXPLAIN (COSTS OFF, PLAN_ADVICE) SELECT * FROM scan_table WHERE ctid = '(0,1)';

-- TID range scan
EXPLAIN (COSTS OFF, PLAN_ADVICE) SELECT * FROM scan_table
	WHERE ctid > '(1,1)' AND ctid < '(2,1)';

-- Try forcing each of our test queries to use the scan type they
-- wanted to use anyway. This should succeed.
BEGIN;
SET LOCAL pg_plan_advice.advice = 'SEQ_SCAN(scan_table)';
EXPLAIN (COSTS OFF, PLAN_ADVICE) SELECT * FROM scan_table;
SET LOCAL pg_plan_advice.advice = 'INDEX_SCAN(scan_table scan_table_pkey)';
EXPLAIN (COSTS OFF, PLAN_ADVICE) SELECT * FROM scan_table WHERE a = 1;
SET LOCAL pg_plan_advice.advice = 'INDEX_ONLY_SCAN(scan_table scan_table_pkey)';
EXPLAIN (COSTS OFF, PLAN_ADVICE) SELECT a FROM scan_table WHERE a = 1;
SET LOCAL pg_plan_advice.advice = 'BITMAP_HEAP_SCAN(scan_table)';
EXPLAIN (COSTS OFF, PLAN_ADVICE) SELECT * FROM scan_table
	WHERE b > 'some text 8';
SET LOCAL pg_plan_advice.advice = 'TID_SCAN(scan_table)';
EXPLAIN (COSTS OFF, PLAN_ADVICE) SELECT * FROM scan_table WHERE ctid = '(0,1)';
EXPLAIN (COSTS OFF, PLAN_ADVICE) SELECT * FROM scan_table
	WHERE ctid > '(1,1)' AND ctid < '(2,1)';
COMMIT;

-- Try to force a full scan of the table to use some other scan type. All
-- of these will fail. An index scan or bitmap heap scan could potentially
-- generate the correct answer, but the planner does not even consider these
-- possibilities due to the lack of a WHERE clause.
BEGIN;
SET LOCAL pg_plan_advice.advice = 'INDEX_SCAN(scan_table scan_table_pkey)';
EXPLAIN (COSTS OFF, PLAN_ADVICE) SELECT * FROM scan_table;
SET LOCAL pg_plan_advice.advice = 'INDEX_ONLY_SCAN(scan_table scan_table_pkey)';
EXPLAIN (COSTS OFF, PLAN_ADVICE) SELECT * FROM scan_table;
SET LOCAL pg_plan_advice.advice = 'BITMAP_HEAP_SCAN(scan_table)';
EXPLAIN (COSTS OFF, PLAN_ADVICE) SELECT * FROM scan_table;
SET LOCAL pg_plan_advice.advice = 'TID_SCAN(scan_table)';
EXPLAIN (COSTS OFF, PLAN_ADVICE) SELECT * FROM scan_table;
COMMIT;

-- Try again to force index use. This should now succeed for the INDEX_SCAN
-- and BITMAP_HEAP_SCAN, but the INDEX_ONLY_SCAN can't be forced because the
-- query fetches columns not included in the index.
BEGIN;
SET LOCAL pg_plan_advice.advice = 'INDEX_SCAN(scan_table scan_table_pkey)';
EXPLAIN (COSTS OFF, PLAN_ADVICE) SELECT * FROM scan_table WHERE a > 0;
SET LOCAL pg_plan_advice.advice = 'INDEX_ONLY_SCAN(scan_table scan_table_pkey)';
EXPLAIN (COSTS OFF, PLAN_ADVICE) SELECT * FROM scan_table WHERE a > 0;
SET LOCAL pg_plan_advice.advice = 'BITMAP_HEAP_SCAN(scan_table)';
EXPLAIN (COSTS OFF, PLAN_ADVICE) SELECT * FROM scan_table WHERE a > 0;
COMMIT;

-- We can force a primary key lookup to use a sequential scan, but we
-- can't force it to use an index-only scan (due to the column list)
-- or a TID scan (due to the absence of a TID qual). If we apply DO_NOT_SCAN
-- here, we should get a valid plan anyway, but with the scan disabled.
BEGIN;
SET LOCAL pg_plan_advice.advice = 'SEQ_SCAN(scan_table)';
EXPLAIN (COSTS OFF, PLAN_ADVICE) SELECT * FROM scan_table WHERE a = 1;
SET LOCAL pg_plan_advice.advice = 'INDEX_ONLY_SCAN(scan_table scan_table_pkey)';
EXPLAIN (COSTS OFF, PLAN_ADVICE) SELECT * FROM scan_table WHERE a = 1;
SET LOCAL pg_plan_advice.advice = 'TID_SCAN(scan_table)';
EXPLAIN (COSTS OFF, PLAN_ADVICE) SELECT * FROM scan_table WHERE a = 1;
SET LOCAL pg_plan_advice.advice = 'DO_NOT_SCAN(scan_table)';
EXPLAIN (COSTS OFF, PLAN_ADVICE) SELECT * FROM scan_table WHERE a = 1;
COMMIT;

-- We can forcibly downgrade an index-only scan to an index scan, but we can't
-- force the use of an index that the planner thinks is inapplicable.
BEGIN;
SET LOCAL pg_plan_advice.advice = 'INDEX_SCAN(scan_table scan_table_pkey)';
EXPLAIN (COSTS OFF, PLAN_ADVICE) SELECT * FROM scan_table WHERE a = 1;
SET LOCAL pg_plan_advice.advice = 'INDEX_SCAN(scan_table public.scan_table_pkey)';
EXPLAIN (COSTS OFF, PLAN_ADVICE) SELECT * FROM scan_table WHERE a = 1;
SET LOCAL pg_plan_advice.advice = 'INDEX_SCAN(scan_table scan_table_b)';
EXPLAIN (COSTS OFF, PLAN_ADVICE) SELECT * FROM scan_table WHERE a = 1;
COMMIT;

-- We can force the use of a sequential scan in place of a bitmap heap scan,
-- but a plain index scan on a BRIN index is not possible.
BEGIN;
SET LOCAL pg_plan_advice.advice = 'SEQ_SCAN(scan_table)';
EXPLAIN (COSTS OFF, PLAN_ADVICE) SELECT * FROM scan_table
	WHERE b > 'some text 8';
SET LOCAL pg_plan_advice.advice = 'INDEX_SCAN(scan_table scan_table_b)';
EXPLAIN (COSTS OFF, PLAN_ADVICE) SELECT * FROM scan_table WHERE a = 1;
COMMIT;

-- We can force the use of a sequential scan rather than a TID scan or
-- TID range scan.
BEGIN;
SET LOCAL pg_plan_advice.advice = 'SEQ_SCAN(scan_table)';
EXPLAIN (COSTS OFF, PLAN_ADVICE) SELECT * FROM scan_table WHERE ctid = '(0,1)';
EXPLAIN (COSTS OFF, PLAN_ADVICE) SELECT * FROM scan_table
	WHERE ctid > '(1,1)' AND ctid < '(2,1)';
COMMIT;

-- Test more complex scenarios with index scans.
BEGIN;
-- Should still work if we mention the schema.
SET LOCAL pg_plan_advice.advice = 'INDEX_SCAN(scan_table public.scan_table_pkey)';
EXPLAIN (COSTS OFF, PLAN_ADVICE) SELECT * FROM scan_table WHERE a = 1;
-- But not if we mention the wrong schema.
SET LOCAL pg_plan_advice.advice = 'INDEX_SCAN(scan_table cilbup.scan_table_pkey)';
EXPLAIN (COSTS OFF, PLAN_ADVICE) SELECT * FROM scan_table WHERE a = 1;
-- It's OK to repeat the same advice.
SET LOCAL pg_plan_advice.advice = 'INDEX_SCAN(scan_table scan_table_pkey scan_table scan_table_pkey)';
EXPLAIN (COSTS OFF, PLAN_ADVICE) SELECT * FROM scan_table WHERE a = 1;
-- But it doesn't work if the index target is even notionally different.
SET LOCAL pg_plan_advice.advice = 'INDEX_SCAN(scan_table scan_table_pkey scan_table public.scan_table_pkey)';
EXPLAIN (COSTS OFF, PLAN_ADVICE) SELECT * FROM scan_table WHERE a = 1;
COMMIT;

-- Test assorted incorrect advice.
BEGIN;
SET LOCAL pg_plan_advice.advice = 'SEQ_SCAN(nothing)';
EXPLAIN (COSTS OFF, PLAN_ADVICE) SELECT a FROM scan_table WHERE a = 1;
SET LOCAL pg_plan_advice.advice = 'INDEX_SCAN(nothing whatsoever)';
EXPLAIN (COSTS OFF, PLAN_ADVICE) SELECT a FROM scan_table WHERE a = 1;
SET LOCAL pg_plan_advice.advice = 'INDEX_SCAN(scan_table bogus)';
EXPLAIN (COSTS OFF, PLAN_ADVICE) SELECT a FROM scan_table WHERE a = 1;
SET LOCAL pg_plan_advice.advice = 'INDEX_ONLY_SCAN(nothing whatsoever)';
EXPLAIN (COSTS OFF, PLAN_ADVICE) SELECT a FROM scan_table WHERE a = 1;
SET LOCAL pg_plan_advice.advice = 'INDEX_ONLY_SCAN(scan_table bogus)';
EXPLAIN (COSTS OFF, PLAN_ADVICE) SELECT a FROM scan_table WHERE a = 1;
COMMIT;

-- Test our ability to refer to multiple instances of the same alias.
BEGIN;
EXPLAIN (COSTS OFF, PLAN_ADVICE)
SELECT * FROM (generate_series(1,10) g LEFT JOIN scan_table s ON g = s.a) x
    LEFT JOIN scan_table s ON g = s.a;
SET LOCAL pg_plan_advice.advice = 'SEQ_SCAN(s)';
EXPLAIN (COSTS OFF, PLAN_ADVICE)
SELECT * FROM (generate_series(1,10) g LEFT JOIN scan_table s ON g = s.a) x
    LEFT JOIN scan_table s ON g = s.a;
SET LOCAL pg_plan_advice.advice = 'SEQ_SCAN(s#2)';
EXPLAIN (COSTS OFF, PLAN_ADVICE)
SELECT * FROM (generate_series(1,10) g LEFT JOIN scan_table s ON g = s.a) x
    LEFT JOIN scan_table s ON g = s.a;
SET LOCAL pg_plan_advice.advice = 'SEQ_SCAN(s) SEQ_SCAN(s#2)';
EXPLAIN (COSTS OFF, PLAN_ADVICE)
SELECT * FROM (generate_series(1,10) g LEFT JOIN scan_table s ON g = s.a) x
    LEFT JOIN scan_table s ON g = s.a;
COMMIT;

-- Test our ability to refer to scans within a subquery.
EXPLAIN (COSTS OFF, PLAN_ADVICE)
SELECT * FROM (SELECT * FROM scan_table s WHERE a = 1 OFFSET 0) x;
EXPLAIN (COSTS OFF, PLAN_ADVICE)
SELECT * FROM (SELECT * FROM scan_table s WHERE a = 1 OFFSET 0);
BEGIN;
-- Should not match.
SET LOCAL pg_plan_advice.advice = 'SEQ_SCAN(s)';
EXPLAIN (COSTS OFF, PLAN_ADVICE)
SELECT * FROM (SELECT * FROM scan_table s WHERE a = 1 OFFSET 0) x;
EXPLAIN (COSTS OFF, PLAN_ADVICE)
SELECT * FROM (SELECT * FROM scan_table s WHERE a = 1 OFFSET 0);
-- Should match first query only.
SET LOCAL pg_plan_advice.advice = 'SEQ_SCAN(s@x)';
EXPLAIN (COSTS OFF, PLAN_ADVICE)
SELECT * FROM (SELECT * FROM scan_table s WHERE a = 1 OFFSET 0) x;
EXPLAIN (COSTS OFF, PLAN_ADVICE)
SELECT * FROM (SELECT * FROM scan_table s WHERE a = 1 OFFSET 0);
-- Should match second query only.
SET LOCAL pg_plan_advice.advice = 'SEQ_SCAN(s@unnamed_subquery)';
EXPLAIN (COSTS OFF, PLAN_ADVICE)
SELECT * FROM (SELECT * FROM scan_table s WHERE a = 1 OFFSET 0) x;
EXPLAIN (COSTS OFF, PLAN_ADVICE)
SELECT * FROM (SELECT * FROM scan_table s WHERE a = 1 OFFSET 0);
COMMIT;

-- Test a non-repeatable tablesample method with a scan-level Materialize.
CREATE EXTENSION tsm_system_time;
CREATE TABLE scan_tsm (i int);
EXPLAIN (COSTS OFF, PLAN_ADVICE)
SELECT 1 FROM (SELECT i FROM scan_tsm TABLESAMPLE system_time (1000)),
	LATERAL (SELECT i LIMIT 1);

-- Same, but with the scan-level Materialize on the inner side of a join.
EXPLAIN (COSTS OFF, PLAN_ADVICE)
SELECT 1 FROM (SELECT 1 AS x LIMIT 1),
	LATERAL (SELECT x FROM scan_tsm TABLESAMPLE system_time (1000));
SET seq_page_cost = 0.1;
SET random_page_cost = 0.1;
SET cpu_tuple_cost = 0;
SET cpu_index_tuple_cost = 0;

CREATE TABLE no_scan_table (a int primary key, b text)
	WITH (autovacuum_enabled = false);
INSERT INTO no_scan_table
	SELECT g, 'some text ' || g FROM generate_series(1, 100000) g;
VACUUM ANALYZE no_scan_table;

-- Baselines without advice: seq scan for a full read, index scan for a lookup.
EXPLAIN (COSTS OFF, PLAN_ADVICE)
	SELECT * FROM no_scan_table;
EXPLAIN (COSTS OFF, PLAN_ADVICE)
	SELECT * FROM no_scan_table WHERE a = 1;

-- NO_SEQ_SCAN with no indexable qual: no alternative, so the advice fails.
BEGIN;
SET LOCAL pg_plan_advice.advice = 'NO_SEQ_SCAN(no_scan_table)';
EXPLAIN (COSTS OFF, PLAN_ADVICE)
	SELECT * FROM no_scan_table;
COMMIT;

-- NO_SEQ_SCAN with an indexable qual: falls back to index scan.
BEGIN;
SET LOCAL pg_plan_advice.advice = 'NO_SEQ_SCAN(no_scan_table)';
EXPLAIN (COSTS OFF, PLAN_ADVICE)
	SELECT * FROM no_scan_table WHERE a = 1;
COMMIT;

-- NO_INDEX_SCAN: falls back to bitmap heap scan.
BEGIN;
SET LOCAL pg_plan_advice.advice = 'NO_INDEX_SCAN(no_scan_table)';
EXPLAIN (COSTS OFF, PLAN_ADVICE)
	SELECT * FROM no_scan_table WHERE a = 1;
COMMIT;

-- NO_INDEX_ONLY_SCAN: falls back to a plain index scan.
BEGIN;
SET LOCAL pg_plan_advice.advice = 'NO_INDEX_ONLY_SCAN(no_scan_table)';
EXPLAIN (COSTS OFF, PLAN_ADVICE)
	SELECT a FROM no_scan_table WHERE a = 1;
COMMIT;

-- NO_BITMAP_HEAP_SCAN: with only a BRIN index available, falls back to seq scan.
CREATE INDEX no_scan_table_b ON no_scan_table USING brin (b);
VACUUM ANALYZE no_scan_table;
BEGIN;
SET LOCAL pg_plan_advice.advice = 'NO_BITMAP_HEAP_SCAN(no_scan_table)';
EXPLAIN (COSTS OFF, PLAN_ADVICE)
	SELECT * FROM no_scan_table WHERE b > 'some text 8';
COMMIT;

-- NO_TID_SCAN: falls back to seq scan.
BEGIN;
SET LOCAL pg_plan_advice.advice = 'NO_TID_SCAN(no_scan_table)';
EXPLAIN (COSTS OFF, PLAN_ADVICE)
	SELECT * FROM no_scan_table WHERE ctid = '(0,1)';
COMMIT;

-- Multiple NO_ scan tags stack without conflict.
BEGIN;
SET LOCAL pg_plan_advice.advice = 'NO_SEQ_SCAN(no_scan_table) NO_BITMAP_HEAP_SCAN(no_scan_table)';
EXPLAIN (COSTS OFF, PLAN_ADVICE)
	SELECT * FROM no_scan_table WHERE a = 1;
COMMIT;

-- Conflict: same method required and forbidden; both conflicting, neither applied.
BEGIN;
SET LOCAL pg_plan_advice.advice = 'SEQ_SCAN(no_scan_table) NO_SEQ_SCAN(no_scan_table)';
EXPLAIN (COSTS OFF, PLAN_ADVICE)
	SELECT * FROM no_scan_table;
COMMIT;

-- No conflict: NO_SEQ_SCAN and a positive INDEX_SCAN are compatible.
BEGIN;
SET LOCAL pg_plan_advice.advice = 'NO_SEQ_SCAN(no_scan_table) INDEX_SCAN(no_scan_table no_scan_table_pkey)';
EXPLAIN (COSTS OFF, PLAN_ADVICE)
	SELECT * FROM no_scan_table WHERE a = 1;
COMMIT;

-- No conflict: BITMAP_HEAP_SCAN and NO_INDEX_ONLY_SCAN only share the
-- PGS_CONSIDER_INDEXONLY enforcement bit, not an actual scan method.
BEGIN;
SET LOCAL pg_plan_advice.advice = 'BITMAP_HEAP_SCAN(no_scan_table) NO_INDEX_ONLY_SCAN(no_scan_table)';
EXPLAIN (COSTS OFF, PLAN_ADVICE)
	SELECT * FROM no_scan_table WHERE b > 'some text 8';
COMMIT;

-- A conflict on one method must not cancel enforcement of an unrelated NO_
-- tag: NO_SEQ_SCAN conflicts with SEQ_SCAN here, but NO_BITMAP_HEAP_SCAN
-- does not, so it still applies.
BEGIN;
SET LOCAL pg_plan_advice.advice = 'SEQ_SCAN(no_scan_table) NO_SEQ_SCAN(no_scan_table) NO_BITMAP_HEAP_SCAN(no_scan_table)';
EXPLAIN (COSTS OFF, PLAN_ADVICE)
	SELECT * FROM no_scan_table WHERE b > 'some text 8';
COMMIT;

-- A conflicting INDEX_SCAN request must not have the side effect of
-- disabling every other index: with two equivalent indexes, an
-- INDEX_SCAN/NO_INDEX_SCAN conflict on the relation must leave the
-- planner's natural index choice alone.
CREATE TABLE no_scan_idx_conflict (a int)
	WITH (autovacuum_enabled = false);
INSERT INTO no_scan_idx_conflict SELECT g FROM generate_series(1, 100000) g;
CREATE INDEX no_scan_idx_conflict_a1 ON no_scan_idx_conflict (a);
CREATE INDEX no_scan_idx_conflict_a2 ON no_scan_idx_conflict (a);
VACUUM ANALYZE no_scan_idx_conflict;

-- Baseline: which index does the planner naturally pick?
EXPLAIN (COSTS OFF, PLAN_ADVICE)
	SELECT * FROM no_scan_idx_conflict ORDER BY a LIMIT 5;

-- INDEX_SCAN names the other index, and NO_INDEX_SCAN forbids index scans
-- entirely on the same relation, so the two conflict; neither should have
-- any effect, and in particular the un-named index must not be disabled.
BEGIN;
SET LOCAL pg_plan_advice.advice =
	'INDEX_SCAN(no_scan_idx_conflict no_scan_idx_conflict_a1) NO_INDEX_SCAN(no_scan_idx_conflict)';
EXPLAIN (COSTS OFF, PLAN_ADVICE)
	SELECT * FROM no_scan_idx_conflict ORDER BY a LIMIT 5;
COMMIT;

DROP TABLE no_scan_idx_conflict;

-- Scan tags forbid sublists (simple_target_list): this is a syntax error.
SET pg_plan_advice.advice = 'NO_SEQ_SCAN((no_scan_table no_scan_table))';

DROP TABLE no_scan_table;

-- When positive scan tags conflict, an unrelated NO_ tag must be enforced
-- the same way regardless of the order in which the tags appear.
CREATE TABLE scan_order_conflict (a int primary key, b text)
	WITH (autovacuum_enabled = false);
INSERT INTO scan_order_conflict
	SELECT g, 'some text ' || g FROM generate_series(1, 100000) g;
VACUUM ANALYZE scan_order_conflict;

BEGIN;
SET LOCAL pg_plan_advice.advice =
	'SEQ_SCAN(t) INDEX_SCAN(t scan_order_conflict_pkey) NO_SEQ_SCAN(t)';
EXPLAIN (COSTS OFF, PLAN_ADVICE)
	SELECT * FROM scan_order_conflict t WHERE a > 10;
SET LOCAL pg_plan_advice.advice =
	'INDEX_SCAN(t scan_order_conflict_pkey) SEQ_SCAN(t) NO_SEQ_SCAN(t)';
EXPLAIN (COSTS OFF, PLAN_ADVICE)
	SELECT * FROM scan_order_conflict t WHERE a > 10;
COMMIT;

DROP TABLE scan_order_conflict;
