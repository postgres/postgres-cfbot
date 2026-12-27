# Tests for locking conflicts with CREATE STATISTICS on a join.
#
# The role has MAINTAIN and SELECT on both tables, as CREATE STATISTICS
# requires on every table of the join, and owns neither.

setup
{
	CREATE ROLE regress_join_stats_conflict;
	CREATE TABLE dim (id int PRIMARY KEY, label text);
	CREATE TABLE fact (dim_id int);
	GRANT MAINTAIN, SELECT ON fact, dim TO regress_join_stats_conflict;
	GRANT CREATE ON SCHEMA public TO regress_join_stats_conflict;
}

teardown
{
	DROP TABLE fact, dim;
	REVOKE CREATE ON SCHEMA public FROM regress_join_stats_conflict;
	DROP ROLE regress_join_stats_conflict;
}

session s1
step s1_begin		{ BEGIN; }
step s1_lock_share_update	{ LOCK dim IN SHARE UPDATE EXCLUSIVE MODE; }
step s1_commit		{ COMMIT; }

session s2
step s2_auth		{ SET ROLE regress_join_stats_conflict; }
step s2_create
{
	CREATE STATISTICS join_stat (mcv) ON dim.label
		FROM fact JOIN dim ON (fact.dim_id = dim.id);
}
step s2_reset		{ RESET ROLE; }

# CREATE STATISTICS only reads dim, so it does not wait for the lock VACUUM
# and ANALYZE take on it, unlike CREATE STATISTICS on a single table
permutation s1_begin s1_lock_share_update s2_auth s2_create s1_commit s2_reset
