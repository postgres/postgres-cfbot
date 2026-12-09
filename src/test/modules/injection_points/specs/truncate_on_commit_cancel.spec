# Test that a query cancel arriving while ON COMMIT DELETE ROWS processing
# truncates a temporary table does not leave the table unreadable.
#
# The truncation of the heap and of its indexes is not transactional, so if
# the cancel were processed between the truncation of the heap (or of an
# index) and the rebuild of the index, the table would be left with an index
# that points to blocks that no longer exist, or with an index without a
# metapage.  Later index scans in the same session would then fail with
# "could not read blocks".

setup
{
	CREATE EXTENSION injection_points;
}
teardown
{
	DROP EXTENSION injection_points;
}

session s1
setup
{
	CREATE TEMP TABLE kh (hash bigint PRIMARY KEY) ON COMMIT DELETE ROWS;
	SELECT injection_points_set_local();
}
step attach_heap
{
	SELECT injection_points_attach('heap-truncate-after-heap', 'wait');
}
step attach_index
{
	SELECT injection_points_attach('heap-truncate-after-index-truncate', 'wait');
}
step insert1	{ BEGIN; INSERT INTO kh SELECT g FROM generate_series(1, 300) g; }
# This blocks at the injection point
step commit1	{ COMMIT; }
# Make sure the index is used, a sequential scan of an empty heap would
# not notice a damaged index.
step read1
{
	SET enable_seqscan = off;
	SET enable_bitmapscan = off;
	SELECT count(*) FROM kh WHERE hash = 1;
}
step detach_heap	{ SELECT injection_points_detach('heap-truncate-after-heap'); }
step detach_index	{ SELECT injection_points_detach('heap-truncate-after-index-truncate'); }
teardown
{
	DROP TABLE kh;
}

session s2
step cancel2
{
	SELECT pg_cancel_backend(pid) FROM pg_stat_activity
	  WHERE wait_event = 'heap-truncate-after-heap';
}
step cancel2idx
{
	SELECT pg_cancel_backend(pid) FROM pg_stat_activity
	  WHERE wait_event = 'heap-truncate-after-index-truncate';
}
step wakeup2	{ SELECT injection_points_wakeup('heap-truncate-after-heap'); }
step wakeup2idx	{ SELECT injection_points_wakeup('heap-truncate-after-index-truncate'); }

# Cancel while stopped after the heap was truncated, and while stopped after
# an index was truncated but before it was rebuilt.
permutation attach_heap insert1 commit1 cancel2 wakeup2 detach_heap read1
permutation attach_index insert1 commit1 cancel2idx wakeup2idx detach_index read1
