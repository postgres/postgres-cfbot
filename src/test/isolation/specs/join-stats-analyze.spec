# ANALYZE STATISTICS while one of the tables is locked.
#
# ANALYZE STATISTICS locks the tables before the statistics object, as DROP
# TABLE and ALTER TABLE do, so it waits for a locked table as ANALYZE of a
# table does, without deadlocking with them.  With SKIP_LOCKED it skips the
# statistics instead, with a warning only if the user named them.

setup
{
	CREATE TABLE dim (id int PRIMARY KEY, label text);
	CREATE TABLE fact (dim_id int) WITH (autovacuum_enabled = false);
	ALTER TABLE dim SET (autovacuum_enabled = false);
	INSERT INTO dim SELECT g, 'label ' || g % 3 FROM generate_series(1, 100) g;
	INSERT INTO fact SELECT 1 + g % 100 FROM generate_series(1, 1000) g;
	CREATE STATISTICS join_stat (mcv) ON dim.label
		FROM fact JOIN dim ON (fact.dim_id = dim.id);
}

teardown
{
	DROP TABLE fact, dim;
}

# If ANALYZE STATISTICS held the lock on the statistics object while it
# waited for dim, this session would detect the deadlock
session s1
setup		{ SET deadlock_timeout = '10ms'; }
step lock_dim
{
	BEGIN;
	LOCK dim IN ACCESS EXCLUSIVE MODE;
}
step alter_dim	{ ALTER TABLE dim ALTER COLUMN label TYPE varchar(20); }
step commit		{ COMMIT; }

session s2
setup			{ SET deadlock_timeout = '10s'; }
step analyze_stats	{ ANALYZE STATISTICS join_stat; }
step analyze_stats_skip	{ ANALYZE (SKIP_LOCKED) STATISTICS join_stat; }
step analyze_all_skip	{ ANALYZE (SKIP_LOCKED); }
step built
{
	SELECT d.stxdmcv IS NOT NULL AS built
	FROM pg_statistic_ext s
	LEFT JOIN pg_statistic_ext_data d ON (d.stxoid = s.oid)
	WHERE s.stxname = 'join_stat';
}

# ANALYZE STATISTICS waits for dim without holding the lock on the
# statistics, so ALTER TABLE re-creates them meanwhile, and the statistics it
# waited for no longer exist
permutation lock_dim analyze_stats alter_dim commit built

# With SKIP_LOCKED, it skips them with a warning, as it would a named table
permutation lock_dim analyze_stats_skip commit built

# A database-wide ANALYZE with SKIP_LOCKED skips them silently, as it skips
# dim, since the user named neither
permutation lock_dim analyze_all_skip commit built
