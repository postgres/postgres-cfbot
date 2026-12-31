--
-- Tests for OR-clause expansion into UNION ALL Append paths
--

-- Initial GUC check
SHOW or_expansion_limit;

CREATE TABLE orexp_a (id int, val int);
CREATE TABLE orexp_b (x int, y int, val int);

INSERT INTO orexp_a VALUES
  (1, 10),
  (2, 20),
  (3, 30),
  (4, NULL),
  (5, 50);

INSERT INTO orexp_b VALUES
  (1, 99, 100),
  (99, 2, 200),
  (3, 3, 300),
  (4, 99, 400),
  (99, 99, 500),
  (NULL, NULL, 600);

--
-- Basic OR-clause expansion
--

-- Disjunction on join keys across two tables
EXPLAIN (COSTS OFF)
SELECT a.id, b.x, b.y FROM orexp_a a, orexp_b b
WHERE a.id = b.x OR a.id = b.y
ORDER BY a.id, b.x, b.y;

SELECT a.id, b.x, b.y FROM orexp_a a, orexp_b b
WHERE a.id = b.x OR a.id = b.y
ORDER BY a.id, b.x, b.y;

-- Compare with expansion disabled to confirm semantic equivalence
SET or_expansion_limit = 0;

EXPLAIN (COSTS OFF)
SELECT a.id, b.x, b.y FROM orexp_a a, orexp_b b
WHERE a.id = b.x OR a.id = b.y
ORDER BY a.id, b.x, b.y;

SELECT a.id, b.x, b.y FROM orexp_a a, orexp_b b
WHERE a.id = b.x OR a.id = b.y
ORDER BY a.id, b.x, b.y;

RESET or_expansion_limit;

--
-- Three-valued logic and duplicate elimination
--
-- Row (3, 30) from orexp_a and (3, 3, 300) from orexp_b satisfies both arms:
-- a.id = b.x (3 = 3) AND a.id = b.y (3 = 3).
-- The (a.id = b.x) IS NOT TRUE exclusion condition in the second arm ensures
-- it is emitted exactly once. Rows with NULLs are correctly handled.
EXPLAIN (COSTS OFF)
SELECT a.id, a.val, b.x, b.y, b.val
FROM orexp_a a, orexp_b b
WHERE (a.id = b.x OR a.id = b.y) AND (a.val IS NOT NULL OR b.val > 200)
ORDER BY a.id, b.x, b.y;

SELECT a.id, a.val, b.x, b.y, b.val
FROM orexp_a a, orexp_b b
WHERE (a.id = b.x OR a.id = b.y) AND (a.val IS NOT NULL OR b.val > 200)
ORDER BY a.id, b.x, b.y;

--
-- Multi-arm expansion (3 arms)
--
-- Arm 2 excludes Arm 0; Arm 3 excludes both Arm 0 and Arm 1.
EXPLAIN (COSTS OFF)
SELECT a.id, b.x, b.y, b.val FROM orexp_a a, orexp_b b
WHERE a.id = b.x OR a.id = b.y OR a.val = b.val
ORDER BY a.id, b.x, b.y, b.val;

SELECT a.id, b.x, b.y, b.val FROM orexp_a a, orexp_b b
WHERE a.id = b.x OR a.id = b.y OR a.val = b.val
ORDER BY a.id, b.x, b.y, b.val;

--
-- Target list projection and expressions
--

-- Column order differs from scan order and includes cross-table expressions
EXPLAIN (COSTS OFF)
SELECT b.y, a.id + b.x AS sum_id_x, a.val, 'tag' AS literal
FROM orexp_a a, orexp_b b
WHERE a.id = b.x OR a.id = b.y
ORDER BY sum_id_x, b.y;

SELECT b.y, a.id + b.x AS sum_id_x, a.val, 'tag' AS literal
FROM orexp_a a, orexp_b b
WHERE a.id = b.x OR a.id = b.y
ORDER BY sum_id_x, b.y;

-- Whole-row references
EXPLAIN (COSTS OFF)
SELECT a.*, b.* FROM orexp_a a, orexp_b b
WHERE a.id = b.x OR a.id = b.y
ORDER BY a.id, b.x, b.y;

--
-- Upper planner nodes and cost propagation
--

-- GROUP BY and aggregate atop expanded join
EXPLAIN (COSTS OFF)
SELECT a.id, count(*), sum(b.val) FROM orexp_a a, orexp_b b
WHERE a.id = b.x OR a.id = b.y
GROUP BY a.id
ORDER BY a.id;

SELECT a.id, count(*), sum(b.val) FROM orexp_a a, orexp_b b
WHERE a.id = b.x OR a.id = b.y
GROUP BY a.id
ORDER BY a.id;

-- Zero-column target (count(*))
EXPLAIN (COSTS OFF)
SELECT count(*) FROM orexp_a a, orexp_b b
WHERE a.id = b.x OR a.id = b.y;

SELECT count(*) FROM orexp_a a, orexp_b b
WHERE a.id = b.x OR a.id = b.y;

--
-- Outer joins
--

-- LEFT JOIN where WHERE clause contains cross-relation disjunction
EXPLAIN (COSTS OFF)
SELECT a.id, b.x, b.y FROM orexp_a a LEFT JOIN orexp_b b ON a.id = b.x
WHERE b.val = 100 OR a.id = 2
ORDER BY 1, 2, 3;

SELECT a.id, b.x, b.y FROM orexp_a a LEFT JOIN orexp_b b ON a.id = b.x
WHERE b.val = 100 OR a.id = 2
ORDER BY 1, 2, 3;

-- FULL JOIN reduced to INNER join by strict WHERE quals
EXPLAIN (COSTS OFF)
SELECT a.id, b.y FROM orexp_a a FULL JOIN orexp_b b ON a.id = b.x
WHERE a.id = b.y OR b.x = a.id
ORDER BY 1, 2;

SELECT a.id, b.y FROM orexp_a a FULL JOIN orexp_b b ON a.id = b.x
WHERE a.id = b.y OR b.x = a.id
ORDER BY 1, 2;

--
-- Subqueries, derived tables, and CTEs
--

-- Pulled-up subquery participating in disjunction
EXPLAIN (COSTS OFF)
SELECT sub.id, b.y FROM (SELECT id, val FROM orexp_a) sub, orexp_b b
WHERE sub.id = b.x OR sub.val = b.y
ORDER BY 1, 2;

SELECT sub.id, b.y FROM (SELECT id, val FROM orexp_a) sub, orexp_b b
WHERE sub.id = b.x OR sub.val = b.y
ORDER BY 1, 2;

-- Derived table from VALUES list
EXPLAIN (COSTS OFF)
SELECT v.a, b.y FROM (VALUES (1, 99), (2, NULL), (3, 3)) v(a, b), orexp_b b
WHERE v.a = b.x OR v.b = b.y
ORDER BY 1, 2;

SELECT v.a, b.y FROM (VALUES (1, 99), (2, NULL), (3, 3)) v(a, b), orexp_b b
WHERE v.a = b.x OR v.b = b.y
ORDER BY 1, 2;

-- Inlined CTE is eligible for OR expansion
EXPLAIN (COSTS OFF)
WITH cte AS (SELECT id, val FROM orexp_a)
SELECT cte.id, b.x, b.y FROM cte, orexp_b b
WHERE cte.id = b.x OR cte.id = b.y
ORDER BY cte.id, b.x, b.y;

WITH cte AS (SELECT id, val FROM orexp_a)
SELECT cte.id, b.x, b.y FROM cte, orexp_b b
WHERE cte.id = b.x OR cte.id = b.y
ORDER BY cte.id, b.x, b.y;

-- Unreferenced CTE does not block OR expansion
EXPLAIN (COSTS OFF)
WITH unused_cte AS (SELECT 1 AS k)
SELECT a.id, b.x, b.y FROM orexp_a a, orexp_b b
WHERE a.id = b.x OR a.id = b.y
ORDER BY a.id, b.x, b.y;

-- Materialized CTE is excluded from OR expansion
EXPLAIN (COSTS OFF)
WITH cte AS MATERIALIZED (SELECT id, val FROM orexp_a)
SELECT cte.id, b.x, b.y FROM cte, orexp_b b
WHERE cte.id = b.x OR cte.id = b.y
ORDER BY cte.id, b.x, b.y;

--
-- Partitioned and inheritance tables
--

-- Partitioned table
CREATE TABLE orexp_part (id int, d int) PARTITION BY RANGE (d);
CREATE TABLE orexp_part1 PARTITION OF orexp_part FOR VALUES FROM (0) TO (10);
CREATE TABLE orexp_part2 PARTITION OF orexp_part FOR VALUES FROM (10) TO (20);
INSERT INTO orexp_part VALUES (1, 5), (2, 15);

EXPLAIN (COSTS OFF)
SELECT a.id, p.d FROM orexp_a a, orexp_part p
WHERE a.id = p.id OR a.val = p.d;

-- Partitioned join with GROUP BY: ensure EXPLAIN aliases stay clean
EXPLAIN (COSTS OFF)
SELECT p1.id, count(*) FROM orexp_part p1, orexp_part p2
WHERE (p1.id = p2.id AND p1.d < 10) OR (p1.d = p2.d AND p2.d >= 10)
GROUP BY p1.id
ORDER BY p1.id;

DROP TABLE orexp_part;

-- Table inheritance
CREATE TABLE orexp_inh_parent (id int, val int);
CREATE TABLE orexp_inh_child () INHERITS (orexp_inh_parent);
INSERT INTO orexp_inh_parent VALUES (1, 10);
INSERT INTO orexp_inh_child VALUES (2, 20);

EXPLAIN (COSTS OFF)
SELECT a.id, p.val FROM orexp_a a, orexp_inh_parent p
WHERE a.id = p.id OR a.val = p.val;

DROP TABLE orexp_inh_parent CASCADE;

--
-- Parallel Append
--

-- Encourage parallel query and parallel append
BEGIN;
SET LOCAL parallel_setup_cost = 0;
SET LOCAL parallel_tuple_cost = 0;
SET LOCAL min_parallel_table_scan_size = 0;
SET LOCAL max_parallel_workers_per_gather = 2;
SET LOCAL enable_parallel_append = on;

EXPLAIN (COSTS OFF)
SELECT a.id, b.x, b.y FROM orexp_a a, orexp_b b
WHERE a.id = b.x OR a.id = b.y
ORDER BY a.id, b.x, b.y;

SELECT a.id, b.x, b.y FROM orexp_a a, orexp_b b
WHERE a.id = b.x OR a.id = b.y
ORDER BY a.id, b.x, b.y;

COMMIT;

--
-- Pulled-up UNION ALL append relation
--

EXPLAIN (COSTS OFF)
SELECT u.id, a.val FROM (SELECT x AS id, val FROM orexp_b
                         UNION ALL
                         SELECT id, val FROM orexp_a) u, orexp_a a
WHERE u.val = a.val OR u.id = a.id
ORDER BY u.id, a.val;

SELECT u.id, a.val FROM (SELECT x AS id, val FROM orexp_b
                         UNION ALL
                         SELECT id, val FROM orexp_a) u, orexp_a a
WHERE u.val = a.val OR u.id = a.id
ORDER BY u.id, a.val;

--
-- LATERAL reference
--

EXPLAIN (COSTS OFF)
SELECT a.id, l.ly FROM orexp_a a,
       LATERAL (SELECT b.y AS ly FROM orexp_b b WHERE b.x = a.id OR b.y = a.val) l
WHERE a.id = l.ly OR a.val = 1
ORDER BY a.id, l.ly;

SELECT a.id, l.ly FROM orexp_a a,
       LATERAL (SELECT b.y AS ly FROM orexp_b b WHERE b.x = a.id OR b.y = a.val) l
WHERE a.id = l.ly OR a.val = 1
ORDER BY a.id, l.ly;

--
-- Self-join elimination (collapsed to single base rel -> skip OR expansion)
--

CREATE TABLE orexp_sje (id int PRIMARY KEY, x int, y int);
INSERT INTO orexp_sje VALUES (1, 10, 20), (2, 30, 40), (3, 10, 40);

EXPLAIN (COSTS OFF)
SELECT count(*) FROM orexp_sje s1, orexp_sje s2
WHERE s1.id = s2.id AND (s1.x = 10 OR s2.y = 40);

SELECT count(*) FROM orexp_sje s1, orexp_sje s2
WHERE s1.id = s2.id AND (s1.x = 10 OR s2.y = 40);

DROP TABLE orexp_sje;

--
-- PlaceHolderVar carrying AlternativeSubPlan (must bypass expansion safely)
--

EXPLAIN (COSTS OFF)
SELECT a.id, ss.s
FROM orexp_a a LEFT JOIN (SELECT b.x, b.y,
                                 EXISTS (SELECT 1 FROM orexp_a a2 WHERE a2.id = b.val) AS s
                          FROM orexp_b b) ss ON a.id = ss.x
WHERE a.id = 1 OR ss.y = 2
ORDER BY 1;

SELECT a.id, ss.s
FROM orexp_a a LEFT JOIN (SELECT b.x, b.y,
                                 EXISTS (SELECT 1 FROM orexp_a a2 WHERE a2.id = b.val) AS s
                          FROM orexp_b b) ss ON a.id = ss.x
WHERE a.id = 1 OR ss.y = 2
ORDER BY 1;

-- Non-PHV correlated EXISTS in outer targetlist (executes above Append, safe)
EXPLAIN (COSTS OFF)
SELECT a.id, b.y,
       EXISTS (SELECT 1 FROM orexp_a a2 WHERE a2.val = a.val) AS has_match
FROM orexp_a a, orexp_b b
WHERE a.id = b.x OR a.id = b.y
ORDER BY a.id, b.y;

SELECT a.id, b.y,
       EXISTS (SELECT 1 FROM orexp_a a2 WHERE a2.val = a.val) AS has_match
FROM orexp_a a, orexp_b b
WHERE a.id = b.x OR a.id = b.y
ORDER BY a.id, b.y;

-- GROUPING SETS with LEFT JOIN and PlaceHolderVar (exercises group_rtindex)
EXPLAIN (COSTS OFF)
SELECT a.id, ss.v, count(*)
FROM orexp_a a LEFT JOIN (SELECT b.x, b.y, b.val + 1 AS v FROM orexp_b b) ss
  ON a.id = ss.x
WHERE a.id = 1 OR ss.y = 2
GROUP BY GROUPING SETS ((a.id, ss.v), ())
ORDER BY 1 NULLS LAST, 2 NULLS LAST;

SELECT a.id, ss.v, count(*)
FROM orexp_a a LEFT JOIN (SELECT b.x, b.y, b.val + 1 AS v FROM orexp_b b) ss
  ON a.id = ss.x
WHERE a.id = 1 OR ss.y = 2
GROUP BY GROUPING SETS ((a.id, ss.v), ())
ORDER BY 1 NULLS LAST, 2 NULLS LAST;

-- HAVING TRUE with LIMIT 1 (exercises root->hasHavingQual)
SELECT count(*) FROM orexp_a a, orexp_b b
WHERE a.id = b.x OR a.id = b.y
HAVING true
LIMIT 1;

--
-- Provably empty (dummy) arms are dropped along with their IS NOT TRUE guards
--
EXPLAIN (COSTS OFF)
SELECT a.id, b.x, b.y FROM orexp_a a, orexp_b b
WHERE (a.id = 1 AND a.id = 2) OR a.id = b.x OR a.id = b.y
ORDER BY a.id, b.x, b.y;

SELECT a.id, b.x, b.y FROM orexp_a a, orexp_b b
WHERE (a.id = 1 AND a.id = 2) OR a.id = b.x OR a.id = b.y
ORDER BY a.id, b.x, b.y;

--
-- Ineligible queries (safety gates correctly bypass expansion)
--

-- Volatile function in WHERE
EXPLAIN (COSTS OFF)
SELECT a.id, b.y FROM orexp_a a, orexp_b b
WHERE a.id = b.x OR (a.id = b.y AND random() < 0.5);

-- Correlated SubPlan in WHERE
EXPLAIN (COSTS OFF)
SELECT a.id, b.y FROM orexp_a a, orexp_b b
WHERE (a.id = b.x OR a.id = b.y)
  AND a.val > (SELECT max(b2.val) FROM orexp_b b2 WHERE b2.x = a.id);

-- TABLESAMPLE
EXPLAIN (COSTS OFF)
SELECT a.id, b.y FROM orexp_a a, orexp_b b TABLESAMPLE SYSTEM (50)
WHERE a.id = b.x OR a.id = b.y;

-- Unreduced FULL JOIN
EXPLAIN (COSTS OFF)
SELECT a.id, b.y FROM orexp_a a FULL JOIN orexp_b b ON a.id = b.x
WHERE a.val IS NULL OR b.val IS NULL;

-- Active unflattened subquery with grouping
EXPLAIN (COSTS OFF)
SELECT a.id, s.n FROM orexp_a a,
       (SELECT x AS sx, count(*) AS n FROM orexp_b GROUP BY x) s
WHERE a.id = s.sx OR a.val = s.n;

--
-- GUC budget and bounded residual-arm fusion
--

-- 3-arm OR with or_expansion_limit = 2: Arm 1 standalone, Arms 2+3 fused
SET or_expansion_limit = 2;
CREATE TEMP TABLE orexp_big_a (id int PRIMARY KEY, x int);
CREATE TEMP TABLE orexp_big_b (id int PRIMARY KEY, y int, z int);
INSERT INTO orexp_big_a SELECT g, g FROM generate_series(1, 2000) g;
INSERT INTO orexp_big_b SELECT g, g, g FROM generate_series(1, 2000) g;
CREATE INDEX ON orexp_big_a (x);
CREATE INDEX ON orexp_big_b (y);
CREATE INDEX ON orexp_big_b (z);
ANALYZE orexp_big_a, orexp_big_b;

EXPLAIN (COSTS OFF)
SELECT a.id, b.id FROM orexp_big_a a, orexp_big_b b
WHERE a.id = b.id AND (a.x = 10 OR b.y = 20 OR b.z = 30)
ORDER BY a.id;

SELECT a.id, b.id FROM orexp_big_a a, orexp_big_b b
WHERE a.id = b.id AND (a.x = 10 OR b.y = 20 OR b.z = 30)
ORDER BY a.id;

SET or_expansion_limit = 0;
SELECT a.id, b.id FROM orexp_big_a a, orexp_big_b b
WHERE a.id = b.id AND (a.x = 10 OR b.y = 20 OR b.z = 30)
ORDER BY a.id;

-- Multiple top-level OR candidates share the per-query arm budget:
-- with limit = 3, candidate 1 consumes 2 arms leaving 1 (< 2), so candidate 2
-- is skipped and the unexpanded Hash Join wins; with limit = 4, both
-- candidates are planned and candidate 2 wins.
SET or_expansion_limit = 3;
EXPLAIN (COSTS OFF)
SELECT a.id, b.id FROM orexp_big_a a, orexp_big_b b
WHERE a.id = b.id
  AND (a.x <= 100 OR b.y <= 100)
  AND (a.x = 10 OR b.z = 20)
ORDER BY a.id;

SELECT a.id, b.id FROM orexp_big_a a, orexp_big_b b
WHERE a.id = b.id
  AND (a.x <= 100 OR b.y <= 100)
  AND (a.x = 10 OR b.z = 20)
ORDER BY a.id;

SET or_expansion_limit = 4;
EXPLAIN (COSTS OFF)
SELECT a.id, b.id FROM orexp_big_a a, orexp_big_b b
WHERE a.id = b.id
  AND (a.x <= 100 OR b.y <= 100)
  AND (a.x = 10 OR b.z = 20)
ORDER BY a.id;

SELECT a.id, b.id FROM orexp_big_a a, orexp_big_b b
WHERE a.id = b.id
  AND (a.x <= 100 OR b.y <= 100)
  AND (a.x = 10 OR b.z = 20)
ORDER BY a.id;

SET or_expansion_limit = 0;
SELECT a.id, b.id FROM orexp_big_a a, orexp_big_b b
WHERE a.id = b.id
  AND (a.x <= 100 OR b.y <= 100)
  AND (a.x = 10 OR b.z = 20)
ORDER BY a.id;

DROP TABLE orexp_big_a, orexp_big_b;

-- Value 1 disables expansion (same as 0)
SET or_expansion_limit = 1;
EXPLAIN (COSTS OFF)
SELECT a.id, b.x, b.y FROM orexp_a a, orexp_b b
WHERE a.id = b.x OR a.id = b.y
ORDER BY a.id, b.x, b.y;

SELECT a.id, b.x, b.y FROM orexp_a a, orexp_b b
WHERE a.id = b.x OR a.id = b.y
ORDER BY a.id, b.x, b.y;

RESET or_expansion_limit;

-- Top-level set-operation branches are separate query levels and not expanded
EXPLAIN (COSTS OFF)
SELECT a.id FROM orexp_a a, orexp_b b WHERE a.id = b.x OR a.id = b.y
UNION ALL
SELECT a.id FROM orexp_a a, orexp_b b WHERE a.id = b.x OR a.val = b.val;

--
-- Clean up
--
DROP TABLE orexp_a, orexp_b;
