# ALTER COLUMN SET EXPRESSION with an incomplete detach
#
# The partition is not altered, but it would lose its indexes and foreign keys
# if those of the partitioned table were rebuilt.
#
# See detach-partition-concurrently-3 for the use of "s1cancel" and "s1noop".

setup
{
  CREATE TABLE d5_pk (x int PRIMARY KEY);
  CREATE TABLE d5_part (a int,
    b int GENERATED ALWAYS AS (a * 2) STORED,
    c int GENERATED ALWAYS AS (a * 2) STORED REFERENCES d5_pk,
    d int GENERATED ALWAYS AS (a * 2) STORED CHECK (d < 100),
    PRIMARY KEY (a, b)) PARTITION BY RANGE (a);
  CREATE TABLE d5_part1 PARTITION OF d5_part FOR VALUES FROM (0) TO (10) PARTITION BY RANGE (a);
  CREATE TABLE d5_part11 PARTITION OF d5_part1 FOR VALUES FROM (0) TO (10);
  CREATE TABLE d5_part2 PARTITION OF d5_part FOR VALUES FROM (10) TO (20);
  CREATE TABLE d5_ref (a int, b int, FOREIGN KEY (a, b) REFERENCES d5_part) PARTITION BY RANGE (a);
  CREATE TABLE d5_ref1 PARTITION OF d5_ref FOR VALUES FROM (0) TO (10);
  CREATE TABLE d5_pid (pid int);
}

teardown {
  DROP TABLE IF EXISTS d5_ref, d5_ref1, d5_part, d5_part11, d5_pk, d5_pid;
}

session s1
step s1b			{ BEGIN; }
step s1s			{ SELECT count(*) FROM d5_part, d5_ref; }
step s1cancel		{ SELECT pg_cancel_backend(pid) FROM d5_pid; }
step s1noop			{ }
step s1c			{ COMMIT; }

session s2
step s2snitch		{ INSERT INTO d5_pid SELECT pg_backend_pid(); }
step s2detach		{ ALTER TABLE d5_part1 DETACH PARTITION d5_part11 CONCURRENTLY; }
step s2detachref	{ ALTER TABLE d5_ref DETACH PARTITION d5_ref1 CONCURRENTLY; }
step s2final		{ ALTER TABLE d5_part1 DETACH PARTITION d5_part11 FINALIZE; }
step s2finalref		{ ALTER TABLE d5_ref DETACH PARTITION d5_ref1 FINALIZE; }
step s2index		{ ALTER TABLE d5_part ALTER COLUMN b SET EXPRESSION AS (a * 3); }
step s2fk			{ ALTER TABLE d5_part ALTER COLUMN c SET EXPRESSION AS (a * 3); }
step s2onlyfk		{ ALTER TABLE ONLY d5_part ALTER COLUMN c SET EXPRESSION AS (a * 3); }
step s2check		{ ALTER TABLE d5_part ALTER COLUMN d SET EXPRESSION AS (a * 3); }
step s2addfk		{ ALTER TABLE d5_part ADD CONSTRAINT d5_late FOREIGN KEY (d) REFERENCES d5_pk; }
step s2list			{ SELECT conrelid::regclass, conname, contype, coninhcount FROM pg_constraint
					  WHERE conrelid IN ('d5_part11'::regclass, 'd5_ref1'::regclass)
					  AND contype <> 'n' ORDER BY conrelid::regclass::text, conname; }

# The partition at the lowest level is pending detach.  The CHECK constraint
# is not a problem, as it stays in place in the partition.  Neither is a
# foreign key that was added later, as the partition does not have it.
permutation s2snitch s1b s1s s2detach s1cancel(s2detach) s1noop s1c s2index s2fk s2onlyfk s2addfk s2check s2final s2index s2fk s2list

# Likewise for a partition of a table that references the altered one
permutation s2snitch s1b s1s s2detachref s1cancel(s2detachref) s1noop s1c s2index s2fk s2finalref s2index s2list
