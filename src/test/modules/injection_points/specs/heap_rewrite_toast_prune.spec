# Test that a heap rewrite does not prune away the TOAST data of a
# RECENTLY_DEAD tuple before writing the tuple out.
#
# A snapshot held by s1 makes the old version of the updated row
# RECENTLY_DEAD, while the xmin of the rewrite is held back only by the XID
# of s2, which is newer than the update.  Once both are gone, the TOAST
# chunks of the old version become removable before the tuple is written
# out after the sort.  The enum sort key makes the sort look up pg_enum,
# which takes a new catalog snapshot and so lets the rewrite see the new
# horizon, with which its TOAST fetches would prune the chunks.

setup
{
	CREATE EXTENSION injection_points;

	CREATE TYPE rewrite_enum AS ENUM ('b');
}

# Values added before an existing one need a lookup in pg_enum to compare.
setup
{
	ALTER TYPE rewrite_enum ADD VALUE 'a' BEFORE 'b';
}

setup
{
	CREATE TABLE rewrite_test (id int, k rewrite_enum, data text)
		WITH (autovacuum_enabled = off);
	ALTER TABLE rewrite_test ALTER COLUMN data SET STORAGE EXTERNAL;
	CREATE INDEX rewrite_test_k_idx ON rewrite_test (k);
	-- four TOAST chunks per value, which fill a TOAST page
	INSERT INTO rewrite_test VALUES (1, 'a', repeat('x', 7900));
	INSERT INTO rewrite_test VALUES (2, 'b', repeat('y', 7900));
}

teardown
{
	DROP TABLE rewrite_test;
	DROP TYPE rewrite_enum;
	DROP EXTENSION injection_points;
}

# s1 holds back the removal horizon with a snapshot.
session s1
step s1_begin
{
	BEGIN ISOLATION LEVEL REPEATABLE READ;
	SELECT 1;
}
step s1_commit	{ COMMIT; }

# s2 holds back the xmin of the rewrite with an XID that follows the update,
# and sends invalidations when it commits.
session s2
step s2_begin
{
	BEGIN;
	CREATE TEMP TABLE xid_holder (x int);
}
step s2_commit	{ COMMIT; }
step s2_wakeup
{
	SELECT FROM injection_points_detach('heap-rewrite-before-sort');
	SELECT FROM injection_points_wakeup('heap-rewrite-before-sort');
}

session s3
setup
{
	SELECT FROM injection_points_set_local();
	SELECT FROM injection_points_attach('heap-rewrite-before-sort', 'wait');
	SET enable_indexscan = off;
}
step s3_update
{
	UPDATE rewrite_test SET data = repeat('z', 7900) WHERE id = 1;
}
step s3_cluster
{
	CLUSTER rewrite_test USING rewrite_test_k_idx;
}
# reltuples counts the old version of the row, if it was kept
step s3_check_rows
{
	SELECT id, k, length(data), left(data, 1) FROM rewrite_test ORDER BY id;
	SELECT reltuples FROM pg_class WHERE oid = 'rewrite_test'::regclass;
}

permutation
	s1_begin
	s3_update
	s2_begin
	s3_cluster
	s1_commit
	s2_commit
	s2_wakeup
	s3_check_rows
