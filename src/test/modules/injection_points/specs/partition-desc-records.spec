# A global invalidation arriving while PreCommit_PartitionDescRecords()
# looks up the table of a partition descriptor record.
#
# s1 builds the partition descriptor of pdr_parent, which leaves a record of
# it, and s2 drops the table.  s1's next commit looks the table up to release
# the record, and waits just before the lookup.  Meanwhile s2 sends enough
# invalidation messages to overflow the shared queue, so the lookup processes
# a cache reset: a global invalidation that flags the records again while the
# last one is being released.  s1's next transaction must still commit.

setup
{
	CREATE EXTENSION injection_points;
	CREATE SCHEMA pdr_flood;
	CREATE TABLE pdr_parent (a int) PARTITION BY LIST (a);
	CREATE TABLE pdr_part1 PARTITION OF pdr_parent FOR VALUES IN (1);
}

teardown
{
	DROP TABLE IF EXISTS pdr_parent;
	DROP EXTENSION injection_points;
}

# Disable debug_discard_caches: a descriptor built while invalidations arrive
# is not recorded, and then there would be nothing to release.
session s1
setup
{
	SET debug_discard_caches = 0;
	SELECT FROM injection_points_set_local();
	SELECT FROM injection_points_attach('partition-desc-records-lookup', 'wait');
}
step s1build	{ SELECT count(*) FROM pdr_parent; }
step s1commit	{ SELECT 1 AS released; }
step s1next		{ SELECT 2 AS next; }

# Creating 1000 tables sends several times more messages than the shared
# invalidation queue holds, and s1 reads none of them while it waits.
session s2
setup			{ SET debug_discard_caches = 0; SET client_min_messages = warning; }
step s2drop		{ DROP TABLE pdr_parent; }
step s2flood
{
	DO $$
	BEGIN
		FOR i IN 1..1000 LOOP
			EXECUTE format('CREATE TABLE pdr_flood.t%s (a int, b text)', i);
		END LOOP;
	END
	$$;
	SELECT FROM injection_points_detach('partition-desc-records-lookup');
	SELECT FROM injection_points_wakeup('partition-desc-records-lookup');
}
teardown		{ DROP SCHEMA pdr_flood CASCADE; }

permutation
	s1build
	s2drop
	s1commit(s2flood)	# waits before looking up pdr_parent
	s2flood				# overflows the invalidation queue, wakes s1
	s1next
