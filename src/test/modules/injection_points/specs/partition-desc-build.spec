# Events in the middle of building a partition descriptor
#
# s1 has built the descriptor of pdb before, and the next build stops before it
# reads the bound of the first partition.
#
# In the first permutation, the build fails there.  The next one must work, and
# nothing that the session had kept for the failed one can be left in memory.
#
# In the second one, s1 has used pdb while pdb3 was being detached, and waits
# there.  s2 then completes the detach, attaches pdb3 with another bound, and
# sends enough invalidation messages to overflow the shared queue, so that s1
# finds a cache reset instead of the messages about pdb3.  s1 must not route a
# row to pdb3 by its old bound.  s2 can finish the detach while s1 uses the
# table because its snapshot is the older one.
#
# In the last one, s1 is terminated there.  It has a temporary table, so it
# still runs a transaction while it exits.

setup
{
	CREATE EXTENSION injection_points;
	CREATE SCHEMA pdb_flood;
	CREATE TABLE pdb (a int) PARTITION BY RANGE (a);
	CREATE TABLE pdb1 PARTITION OF pdb FOR VALUES FROM (0) TO (10);
	CREATE TABLE pdb2 PARTITION OF pdb FOR VALUES FROM (10) TO (20);
	CREATE TABLE pdb3 PARTITION OF pdb FOR VALUES FROM (20) TO (30);
	CREATE TABLE pdb_pid (pid int);
}

teardown
{
	DROP TABLE IF EXISTS pdb, pdb3, pdb_pid;
	DROP EXTENSION injection_points;
}

session s1
setup
{
	SELECT FROM injection_points_set_local();
}
step s1temp		{ CREATE TEMP TABLE pdb_temp (a int); }
step s1first
{
	BEGIN ISOLATION LEVEL REPEATABLE READ;
	INSERT INTO pdb VALUES (25);
	ROLLBACK;
	INSERT INTO pdb_pid VALUES (pg_backend_pid());
	SELECT FROM injection_points_attach('partition-desc-read-bound', 'wait');
}
step s1insert
{
	BEGIN ISOLATION LEVEL REPEATABLE READ;
	INSERT INTO pdb VALUES (25);
	COMMIT;
}
step s1error
{
	SELECT count(*) FROM pdb;
	SELECT FROM injection_points_attach('partition-desc-read-bound', 'error');
}
step s1detach	{ SELECT FROM injection_points_detach('partition-desc-read-bound'); }
step s1rollback	{ ROLLBACK; }
step s1records
{
	SELECT count(*) FROM pg_backend_memory_contexts
	  WHERE name = 'partition descriptor record';
}
step s1again	{ INSERT INTO pdb VALUES (26); }

# Creating 1000 tables sends several times more messages than the shared
# invalidation queue holds, and s1 reads none of them while it waits.
session s2
setup			{ SET client_min_messages = warning; }
step s2use		{ BEGIN; SELECT count(*) FROM pdb; }
step s2cancel	{ SELECT pg_cancel_backend(pid), pg_sleep(0.01) FROM pdb_pid; }
step s2commit	{ COMMIT; TRUNCATE pdb_pid; }
step s2touch
{
	ALTER TABLE pdb1 SET (fillfactor = 50);
	ALTER TABLE pdb ALTER a SET STATISTICS 10;
}
step s2begin	{ BEGIN ISOLATION LEVEL REPEATABLE READ; SELECT 1 AS snap; }
step s2move
{
	ALTER TABLE pdb DETACH PARTITION pdb3 FINALIZE;
	ALTER TABLE pdb ATTACH PARTITION pdb3 FOR VALUES FROM (200) TO (300);
	DO $$
	BEGIN
		FOR i IN 1..1000 LOOP
			EXECUTE format('CREATE TABLE pdb_flood.t%s (a int, b text)', i);
		END LOOP;
	END
	$$;
	COMMIT;
}
step s2terminate	{ SELECT pg_terminate_backend(pid, 10000) FROM pdb_pid; }
step s2check	{ SELECT count(*) FROM pdb3; }
teardown		{ DROP SCHEMA pdb_flood CASCADE; }

session s3
step s3pid		{ INSERT INTO pdb_pid VALUES (pg_backend_pid()); }
step s3detach	{ ALTER TABLE pdb DETACH PARTITION pdb3 CONCURRENTLY; }
step s3xid		{ SELECT pg_current_xact_id() IS NOT NULL AS assigned; }
step s3wake
{
	SELECT FROM injection_points_detach('partition-desc-read-bound');
	SELECT FROM injection_points_wakeup('partition-desc-read-bound');
}

permutation
	s1error
	s2touch
	s1insert		# fails
	s1rollback
	s1detach
	s1records
	s1insert
	s1records
	s2check

permutation
	s2use s3pid s3detach(s2cancel) s2cancel s2commit	# leaves pdb3 detach pending
	s1first
	s2touch			# s1 has to build again, and to read pdb1's row
	s2begin s3xid	# s2's snapshot is older than the one of s1insert
	s1insert(s3wake)
	s2move
	s3wake
	s1rollback
	s1again
	s2check

permutation
	s1temp
	s1first
	s2touch
	s1insert(s2terminate)
	s2terminate
	s2check
