# A partitioned index must not be marked valid because of the index of a
# partition with an incomplete detach, while another partition lacks one.

setup
{
  CREATE TABLE d5_t (a int, b int) PARTITION BY RANGE (a);
  CREATE TABLE d5_t1 PARTITION OF d5_t FOR VALUES FROM (1) TO (2);
  CREATE TABLE d5_t2 PARTITION OF d5_t FOR VALUES FROM (2) TO (3);
  CREATE TABLE d5_t3 PARTITION OF d5_t FOR VALUES FROM (3) TO (4);
  CREATE TABLE d5_t4 PARTITION OF d5_t FOR VALUES FROM (4) TO (5);
  CREATE UNIQUE INDEX d5_t_ab ON ONLY d5_t (a, b);
  CREATE UNIQUE INDEX d5_t1_ab ON d5_t1 (a, b);
  CREATE UNIQUE INDEX d5_t2_ab ON d5_t2 (a, b);
  CREATE UNIQUE INDEX d5_t4_ab ON d5_t4 (a, b);
  ALTER INDEX d5_t_ab ATTACH PARTITION d5_t1_ab;
  ALTER INDEX d5_t_ab ATTACH PARTITION d5_t4_ab;
  CREATE TABLE d5_pid (pid int);
}

teardown {
  DROP TABLE IF EXISTS d5_t, d5_t4, d5_pid;
}

session s1
step s1b		{ BEGIN; }
step s1s		{ SELECT * FROM d5_t; }
step s1cancel	{ SELECT pg_cancel_backend(pid) FROM d5_pid; }
step s1c		{ COMMIT; }
step s1attach	{ ALTER INDEX d5_t_ab ATTACH PARTITION d5_t2_ab; }
step s1final	{ ALTER TABLE d5_t DETACH PARTITION d5_t4 FINALIZE; }
step s1valid	{ SELECT indisvalid FROM pg_index WHERE indexrelid = 'd5_t_ab'::regclass; }

session s2
step s2snitch	{ INSERT INTO d5_pid SELECT pg_backend_pid(); }
step s2detach	{ ALTER TABLE d5_t DETACH PARTITION d5_t4 CONCURRENTLY; }

# d5_t3 has no index, so d5_t_ab must stay invalid
permutation s2snitch s1b s1s s2detach s1cancel(s2detach) s1c s1attach s1valid s1final s1valid
