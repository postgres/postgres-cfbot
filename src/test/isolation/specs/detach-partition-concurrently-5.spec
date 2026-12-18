# Test runtime partition pruning on a multi-level partitioned table when a
# sub-partition is in the detach-pending state, and when a plan-time-pruned
# sub-partition finishes detaching while another query is still planning.
#
# Note: Mark s2detach as blocking s1cancel / s3unlock so reporting order is
# deterministic (see detach-partition-concurrently-3.spec).

setup
{
  CREATE TABLE d5_p (a int, b int) PARTITION BY LIST (a);
  CREATE TABLE d5_p1 PARTITION OF d5_p FOR VALUES IN (1);
  CREATE TABLE d5_p2 PARTITION OF d5_p FOR VALUES IN (2) PARTITION BY LIST (b);
  CREATE TABLE d5_p2_1 PARTITION OF d5_p2 FOR VALUES IN (1);
  CREATE TABLE d5_p2_2 PARTITION OF d5_p2 FOR VALUES IN (2);
  CREATE TABLE d5_pid (pid int);
  INSERT INTO d5_p VALUES (2, 2);
}

teardown
{
  DROP TABLE IF EXISTS d5_p, d5_p1, d5_p2, d5_p2_1, d5_p2_2, d5_pid;
}

session s1
step s1b         { BEGIN; }
step s1brr       { BEGIN ISOLATION LEVEL REPEATABLE READ; SELECT 1; }
step s1s         { SELECT * FROM d5_p; }
step s1cancel    { SELECT pg_cancel_backend(pid) FROM d5_pid; }
step s1c         { COMMIT; }
step s1generic   { EXPLAIN (COSTS OFF, GENERIC_PLAN) SELECT * FROM d5_p WHERE b = $1; }
step s1prep      { SET plan_cache_mode = force_generic_plan; PREPARE d5_q(int) AS SELECT * FROM d5_p WHERE a = $1; }
step s1initprune { EXECUTE d5_q(2); }
step s1execprune { SELECT * FROM d5_p WHERE a = (SELECT 2); }
step s1prune2    { SELECT * FROM d5_p WHERE a = (SELECT 2) AND b = 2; }
step s1upd       { UPDATE d5_p SET b = 2 WHERE a = (SELECT 2) RETURNING *; }
step s1del       { DELETE FROM d5_p WHERE a = (SELECT 2) RETURNING *; }
teardown         { DEALLOCATE ALL; RESET plan_cache_mode; }

session s2
step s2snitch      { INSERT INTO d5_pid SELECT pg_backend_pid(); }
step s2detach      { ALTER TABLE d5_p2 DETACH PARTITION d5_p2_1 CONCURRENTLY; }
step s2detachfinal { ALTER TABLE d5_p2 DETACH PARTITION d5_p2_1 FINALIZE; }

session s3
step s3lock   { BEGIN; LOCK TABLE d5_p2_2 IN ACCESS EXCLUSIVE MODE; SAVEPOINT sp; LOCK TABLE d5_p2_1 IN ACCESS SHARE MODE; }
step s3unlock { ROLLBACK TO SAVEPOINT sp; }
step s3c      { COMMIT; }

# After s2detach is canceled, d5_p2_1 is detach-pending.  EXPLAIN
# (GENERIC_PLAN), initial pruning (generic plan with $1), and execution-time
# pruning (a = (SELECT 2)) must all still include the live sibling d5_p2_2.
permutation s2snitch s1b s1s s2detach s1cancel(s2detach) s1c s1generic s1prep s1initprune s1execprune s1upd s1del s2detachfinal

# Detach a plan-time-pruned partition (d5_p2_1) while s1 (REPEATABLE READ) is
# paused mid-planning waiting on d5_p2_2, so the executor sees fewer partitions
# than the planner.
permutation s1brr s3lock s2detach s1prune2 s3unlock(s2detach) s3c s1c
