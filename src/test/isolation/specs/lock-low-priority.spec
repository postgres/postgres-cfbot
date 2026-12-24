setup
{
  CREATE TABLE parent ();
  CREATE TABLE child () INHERITS (parent);
  CREATE VIEW v1 AS SELECT FROM child;
  CREATE VIEW v2 AS SELECT FROM v1;
  CREATE FUNCTION lock_child() RETURNS void LANGUAGE sql PARALLEL SAFE
    AS 'LOCK TABLE child IN ACCESS SHARE MODE';
}

teardown { DROP TABLE child, parent CASCADE; DROP FUNCTION lock_child(); }

session h
step h_lock	{ BEGIN; LOCK TABLE child IN ACCESS SHARE MODE; }
step h_commit	{ COMMIT; }
step h_worker	{ SELECT granted FROM pg_locks JOIN pg_stat_activity USING (pid) WHERE relation = 'child'::regclass AND backend_type = 'parallel worker'; }

session l1
step l1_lock	{ BEGIN; LOCK TABLE child LOW PRIORITY; }
step l1_commit	{ COMMIT; }
step l1_upgrade	{ BEGIN; SET LOCAL deadlock_timeout = '100s'; LOCK TABLE child IN ROW EXCLUSIVE MODE; LOCK TABLE child LOW PRIORITY; COMMIT; }
step l1_timeout	{ BEGIN; SET LOCAL lock_timeout = '10ms'; LOCK TABLE child LOW PRIORITY; }
step l1_rollback	{ ROLLBACK; }

session l2
step l2_lock	{ BEGIN; LOCK TABLE parent IN ACCESS EXCLUSIVE MODE LOW PRIORITY; COMMIT; }
step l2_view	{ BEGIN; LOCK TABLE v2 LOW PRIORITY; COMMIT; }

session r
step r_nowait	{ BEGIN; LOCK TABLE child IN ACCESS SHARE MODE NOWAIT; COMMIT; }
step r_worker	{ SET debug_parallel_query = on; SET max_parallel_workers_per_gather = 1; SET max_parallel_workers = 1; SELECT FROM lock_child(); }

session w
step w_lock	{ BEGIN; LOCK TABLE child; }
step w_commit	{ COMMIT; }
step w_share	{ BEGIN; SET LOCAL deadlock_timeout = '100s'; SET LOCAL lock_timeout = '30s'; LOCK TABLE child IN SHARE MODE; COMMIT; }

session n
step n_lock	{ BEGIN; LOCK TABLE child IN ACCESS SHARE MODE; }
step n_commit	{ COMMIT; }

permutation h_lock l1_lock l2_lock w_lock n_lock r_worker(l2_lock) h_commit w_commit n_commit h_worker l1_commit
permutation h_lock l2_view r_nowait h_commit
permutation h_lock l1_upgrade w_share h_commit
permutation h_lock l1_timeout(*) l1_rollback h_commit
