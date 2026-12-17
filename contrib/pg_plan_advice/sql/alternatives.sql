LOAD 'pg_plan_advice';
SET max_parallel_workers_per_gather = 0;

CREATE TABLE alt_t1 (a int) WITH (autovacuum_enabled = false);
CREATE TABLE alt_t2 (a int) WITH (autovacuum_enabled = false);
CREATE INDEX ON alt_t2(a);
INSERT INTO alt_t1 SELECT generate_series(1, 1000);
INSERT INTO alt_t2 SELECT generate_series(1, 100000);
VACUUM ANALYZE alt_t1;
VACUUM ANALYZE alt_t2;

-- This query uses an OR to prevent the EXISTS from being converted to a
-- semi-join, forcing the planner through the AlternativeSubPlan path.
EXPLAIN (COSTS OFF, PLAN_ADVICE)
SELECT * FROM alt_t1
WHERE EXISTS (SELECT 1 FROM alt_t2 WHERE alt_t2.a = alt_t1.a) OR alt_t1.a < 0;

-- We should be able to force either AlternativeSubPlan by advising against
-- scanning the other relation.
BEGIN;
SET LOCAL pg_plan_advice.advice = 'DO_NOT_SCAN(alt_t2@exists_1)';
EXPLAIN (COSTS OFF, PLAN_ADVICE)
SELECT * FROM alt_t1
WHERE EXISTS (SELECT 1 FROM alt_t2 WHERE alt_t2.a = alt_t1.a) OR alt_t1.a < 0;
SET LOCAL pg_plan_advice.advice = 'DO_NOT_SCAN(alt_t2@exists_to_any_1)';
EXPLAIN (COSTS OFF, PLAN_ADVICE)
SELECT * FROM alt_t1
WHERE EXISTS (SELECT 1 FROM alt_t2 WHERE alt_t2.a = alt_t1.a) OR alt_t1.a < 0;
COMMIT;

-- Now let's test a case involving MinMaxAggPath, which we treat similarly
-- to the AlternativeSubPlan case.
CREATE TABLE alt_minmax (a int) WITH (autovacuum_enabled = false);
CREATE INDEX ON alt_minmax(a);
INSERT INTO alt_minmax SELECT generate_series(1, 10000);
VACUUM ANALYZE alt_minmax;

-- Using an Index Scan inside of an InitPlan should win over a full table
-- scan.
EXPLAIN (COSTS OFF, PLAN_ADVICE)
SELECT min(a), max(a) FROM alt_minmax;

-- Advising against the scan of alt_minmax at the root query level should
-- change nothing, but if we say we don't want either of or both of the
-- minmax-variant scans, the plan should switch to a full table scan.
BEGIN;
SET LOCAL pg_plan_advice.advice = 'DO_NOT_SCAN(alt_minmax)';
EXPLAIN (COSTS OFF, PLAN_ADVICE)
SELECT min(a), max(a) FROM alt_minmax;
SET LOCAL pg_plan_advice.advice = 'DO_NOT_SCAN(alt_minmax@minmax_1)';
EXPLAIN (COSTS OFF, PLAN_ADVICE)
SELECT min(a), max(a) FROM alt_minmax;
SET LOCAL pg_plan_advice.advice = 'DO_NOT_SCAN(alt_minmax@minmax_1) DO_NOT_SCAN(alt_minmax@minmax_2)';
EXPLAIN (COSTS OFF, PLAN_ADVICE)
SELECT min(a), max(a) FROM alt_minmax;
COMMIT;

-- Now test OR-clause expansion, where winning expansion arms are wrapped in
-- synthetic RTE_SUBQUERY entries in the outer query level.
CREATE TABLE alt_ora (id int, x int) WITH (autovacuum_enabled = false);
CREATE TABLE alt_orb (id int, y int) WITH (autovacuum_enabled = false);
INSERT INTO alt_ora SELECT g, g FROM generate_series(1, 5000) g;
INSERT INTO alt_orb SELECT g, g FROM generate_series(1, 5000) g;
CREATE INDEX alt_ora_id_idx ON alt_ora (id);
CREATE INDEX alt_ora_x_idx ON alt_ora (x);
CREATE INDEX alt_orb_id_idx ON alt_orb (id);
CREATE INDEX alt_orb_y_idx ON alt_orb (y);
VACUUM ANALYZE alt_ora, alt_orb;

-- OR expansion should win and emit DO_NOT_SCAN(a b) for the discarded
-- top-level join.
EXPLAIN (COSTS OFF, PLAN_ADVICE)
SELECT a.id, b.id FROM alt_ora a, alt_orb b
WHERE a.id = b.id AND (a.x = 1 OR b.y = 2);

-- Pinning OR expansion with DO_NOT_SCAN(a b) must survive an adverse cost
-- shift and match cleanly, while DO_NOT_SCAN on the arm rels must force the
-- unexpanded plan.
BEGIN;
SET LOCAL pg_plan_advice.feedback_warnings = on;
SET LOCAL random_page_cost = 1000;
SET LOCAL cpu_index_tuple_cost = 10;
SET LOCAL pg_plan_advice.advice = 'DO_NOT_SCAN(a b)';
EXPLAIN (COSTS OFF, PLAN_ADVICE)
SELECT a.id, b.id FROM alt_ora a, alt_orb b
WHERE a.id = b.id AND (a.x = 1 OR b.y = 2);
COMMIT;

BEGIN;
SET LOCAL pg_plan_advice.feedback_warnings = on;
SET LOCAL pg_plan_advice.advice = 'DO_NOT_SCAN(a@orexpand_1 b@orexpand_1 a@orexpand_2 b@orexpand_2)';
EXPLAIN (COSTS OFF, PLAN_ADVICE)
SELECT a.id, b.id FROM alt_ora a, alt_orb b
WHERE a.id = b.id AND (a.x = 1 OR b.y = 2);
COMMIT;

-- User table aliased to collide with an arm plan name ("orexpand_1") must
-- still be classified as a real relation, not skipped as an arm wrapper.
EXPLAIN (COSTS OFF, PLAN_ADVICE)
SELECT orexpand_1.id, b.id FROM alt_ora AS orexpand_1, alt_orb b
WHERE orexpand_1.id = b.id AND (orexpand_1.x = 1 OR b.y = 2);

-- Self-join elimination collapses to a single base rel before OR-expansion
-- arm planning runs, so no @orexpand DO_NOT_SCAN advice should be emitted.
CREATE TABLE alt_orsje (id int PRIMARY KEY, x int, y int) WITH (autovacuum_enabled = false);
INSERT INTO alt_orsje SELECT g, g, g FROM generate_series(1, 5000) g;
CREATE INDEX alt_orsje_x_idx ON alt_orsje (x);
CREATE INDEX alt_orsje_y_idx ON alt_orsje (y);
VACUUM ANALYZE alt_orsje;

EXPLAIN (COSTS OFF, PLAN_ADVICE)
SELECT count(*) FROM alt_orsje a, alt_orsje b
WHERE a.id = b.id AND (a.x = 1 OR b.y = 2);

DROP TABLE alt_t1, alt_t2, alt_minmax, alt_ora, alt_orb, alt_orsje;
