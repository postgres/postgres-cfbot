# Tests for locking conflicts with ANALYZE STATISTICS.
#
# ANALYZE STATISTICS locks the statistics object, so that two of them do not
# build it at once.  A role that cannot analyze one of the joined tables must
# not wait for that lock, nor hold it, as for ANALYZE of a table in
# vacuum-conflict.spec.

setup
{
	CREATE ROLE regress_join_stats_analyze;
	CREATE TABLE dim (id int PRIMARY KEY, label text);
	CREATE TABLE fact (dim_id int);
	CREATE STATISTICS join_stat (mcv) ON dim.label
		FROM fact JOIN dim ON (fact.dim_id = dim.id);
	GRANT MAINTAIN ON fact TO regress_join_stats_analyze;
}

teardown
{
	DROP TABLE fact, dim;
	DROP ROLE regress_join_stats_analyze;
}

session s1
step s1_begin		{ BEGIN; }
step s1_analyze		{ ANALYZE STATISTICS join_stat; }
step s1_drop		{ DROP STATISTICS join_stat; }
step s1_commit		{ COMMIT; }

session s2
step s2_grant		{ GRANT MAINTAIN ON dim TO regress_join_stats_analyze; }
step s2_auth		{ SET ROLE regress_join_stats_analyze; }
step s2_begin		{ BEGIN; }
step s2_analyze		{ ANALYZE STATISTICS join_stat; }
step s2_commit		{ COMMIT; }
step s2_reset		{ RESET ROLE; }

# The role has MAINTAIN on fact only, so ANALYZE STATISTICS should skip the
# statistics without waiting for the lock another ANALYZE STATISTICS holds,
permutation s1_begin s1_analyze s2_auth s2_analyze s1_commit s2_reset

# and without keeping DROP STATISTICS waiting until it commits.
permutation s2_auth s2_begin s2_analyze s1_drop s2_commit s2_reset

# With MAINTAIN on both tables, ANALYZE STATISTICS waits for the lock and
# then builds the statistics,
permutation s2_grant s1_begin s1_analyze s2_auth s2_analyze s1_commit s2_reset

# and DROP STATISTICS waits for it to commit.
permutation s2_grant s2_auth s2_begin s2_analyze s1_drop s2_commit s2_reset
