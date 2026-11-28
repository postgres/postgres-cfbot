# Test that flushing the block I/O a backend has counted for a tablespace
# does not bring back the statistics entry of the tablespace, if it has been
# dropped in the meantime.

setup { SET allow_in_place_tablespaces = on; }
setup { CREATE TABLESPACE regress_tblspace_drop LOCATION ''; }
setup
{
	CREATE TABLE t_drop (a int) TABLESPACE regress_tblspace_drop;
	CREATE TABLE ts_oid AS
	  SELECT oid FROM pg_tablespace WHERE spcname = 'regress_tblspace_drop';
}

teardown { DROP TABLE ts_oid; }

session s1
setup		{ SELECT pg_stat_force_next_flush(); }
step s1_extend	{ INSERT INTO t_drop SELECT generate_series(1, 1000); }
step s1_flush	{ SELECT pg_stat_force_next_flush(); }

session s2
step s2_drop_table	{ DROP TABLE t_drop; }
step s2_drop_ts		{ DROP TABLESPACE regress_tblspace_drop; }
step s2_check
{
	SELECT pg_stat_have_stats('tablespace', 0, oid::int8) FROM ts_oid;
}

permutation s2_check s1_extend s2_drop_table s2_drop_ts s1_flush s2_check
