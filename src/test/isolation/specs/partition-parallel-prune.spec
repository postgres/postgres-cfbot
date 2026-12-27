# Test that parallel workers reuse the leader's initial partition pruning
# results when concurrent DDL changes the result of a STABLE pruning
# expression before the workers start.

setup
{
	CREATE ROLE regress_ppp_user;
	CREATE ROLE regress_ppp_role;

	CREATE TABLE ppp_blocker (x int);
	CREATE TABLE ppp_outer (rel_oid regclass);
	INSERT INTO ppp_outer VALUES ('ppp_blocker'::regclass);
	ANALYZE ppp_outer;

	CREATE FUNCTION ppp_lock_rel(rel regclass) RETURNS bool
		LANGUAGE plpgsql VOLATILE PARALLEL RESTRICTED AS $$
	BEGIN
		EXECUTE format('LOCK TABLE %s IN ACCESS SHARE MODE', rel);
		RETURN true;
	END;
	$$;

	CREATE TABLE ppp_pt_partial (a int, v int) PARTITION BY RANGE (a);
	CREATE TABLE ppp_pt_partial_1 PARTITION OF ppp_pt_partial
		FOR VALUES FROM (1) TO (2) WITH (parallel_workers = 2);
	CREATE TABLE ppp_pt_partial_2 PARTITION OF ppp_pt_partial
		FOR VALUES FROM (2) TO (3) WITH (parallel_workers = 2);
	INSERT INTO ppp_pt_partial SELECT 1, 10 FROM generate_series(1, 100);
	INSERT INTO ppp_pt_partial VALUES (2, 20);
	ANALYZE ppp_pt_partial;

	CREATE TABLE ppp_pt_nonpartial (a int, v int) PARTITION BY RANGE (a);
	CREATE TABLE ppp_pt_nonpartial_1 PARTITION OF ppp_pt_nonpartial
		FOR VALUES FROM (1) TO (2) WITH (parallel_workers = 0);
	CREATE TABLE ppp_pt_nonpartial_2 PARTITION OF ppp_pt_nonpartial
		FOR VALUES FROM (2) TO (3) WITH (parallel_workers = 0);
	INSERT INTO ppp_pt_nonpartial SELECT 1, 10 FROM generate_series(1, 20);
	INSERT INTO ppp_pt_nonpartial VALUES (2, 20);
	ANALYZE ppp_pt_nonpartial;

	GRANT SELECT ON ppp_blocker, ppp_outer, ppp_pt_partial, ppp_pt_nonpartial
		TO regress_ppp_user;
}

teardown
{
	DROP FUNCTION ppp_lock_rel(regclass);
	DROP TABLE ppp_blocker, ppp_outer, ppp_pt_partial, ppp_pt_nonpartial;
	DROP ROLE regress_ppp_user, regress_ppp_role;
}

session s1
step s1_lock
{
	BEGIN;
	LOCK TABLE ppp_blocker IN ACCESS EXCLUSIVE MODE;
}
step s1_grant_commit
{
	GRANT regress_ppp_role TO regress_ppp_user;
	COMMIT;
}

session s2
setup
{
	SET ROLE regress_ppp_user;
	SET debug_parallel_query = off;
	SET enable_material = off;
	SET parallel_setup_cost = 0;
	SET parallel_tuple_cost = 0;
	SET parallel_leader_participation = off;
	SET max_parallel_workers_per_gather = 2;
}
step s2_select_partial
{
	SELECT DISTINCT p.v
	FROM ppp_outer o
	CROSS JOIN ppp_pt_partial p
	WHERE ppp_lock_rel(o.rel_oid)
	  AND p.a >= CASE WHEN pg_has_role(current_user, 'regress_ppp_role', 'MEMBER')
					  THEN 1 ELSE 2 END
	ORDER BY p.v;
}
step s2_select_nonpartial
{
	SELECT DISTINCT p.v
	FROM ppp_outer o
	CROSS JOIN ppp_pt_nonpartial p
	WHERE ppp_lock_rel(o.rel_oid)
	  AND p.a >= CASE WHEN pg_has_role(current_user, 'regress_ppp_role', 'MEMBER')
					  THEN 1 ELSE 2 END
	ORDER BY p.v;
}

# The leader performs initial pruning while regress_ppp_user is not a member
# of regress_ppp_role, then blocks on ppp_blocker via ppp_lock_rel() before
# Gather launches its workers. Once s1 grants the role and commits, workers
# start with the grant visible and must still scan only the partition kept by
# the leader, covering Parallel Append over both partial and non-partial
# subplans.
permutation s1_lock s2_select_partial s1_grant_commit
permutation s1_lock s2_select_nonpartial s1_grant_commit
