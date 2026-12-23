# A function definition change that waited for a concurrent one rechecks
# the function before it proceeds.  Each case runs for both ALTER FUNCTION
# and CREATE OR REPLACE FUNCTION.

setup
{
	CREATE ROLE regress_key_join_owner;
	CREATE ROLE regress_key_join_other;
	CREATE SCHEMA key_join AUTHORIZATION regress_key_join_owner;
	GRANT USAGE, CREATE ON SCHEMA key_join TO regress_key_join_other;
	SET ROLE regress_key_join_owner;
	CREATE FUNCTION key_join.f() RETURNS int LANGUAGE sql RETURN 1;
	CREATE FUNCTION key_join.g(a int) RETURNS int LANGUAGE sql RETURN a;
	RESET ROLE;
}

teardown
{
	DROP SCHEMA key_join CASCADE;
	DROP ROLE regress_key_join_owner;
	DROP ROLE regress_key_join_other;
}

session s1
step s1_begin		{ BEGIN; }
step s1_alter_f		{ ALTER FUNCTION key_join.f() STABLE; }
step s1_owner_f		{ ALTER FUNCTION key_join.f() OWNER TO regress_key_join_other; }
step s1_drop_f		{ DROP FUNCTION key_join.f(); }
step s1_default_g
{
	CREATE OR REPLACE FUNCTION key_join.g(a int DEFAULT 0) RETURNS int
	LANGUAGE sql RETURN a;
}
step s1_view_g		{ CREATE VIEW key_join.v AS SELECT key_join.g() AS x; }
step s1_commit		{ COMMIT; }

session s2
step s2_as_other	{ SET ROLE regress_key_join_other; }
step s2_as_owner	{ SET ROLE regress_key_join_owner; }
step s2_alter_f		{ ALTER FUNCTION key_join.f() IMMUTABLE; }
step s2_replace_f
{
	CREATE OR REPLACE FUNCTION key_join.f() RETURNS int LANGUAGE sql RETURN 2;
}
step s2_replace_g
{
	CREATE OR REPLACE FUNCTION key_join.g(a int) RETURNS int
	LANGUAGE sql RETURN a + 1;
}
step s2_read_v		{ SELECT x FROM key_join.v; }
# Sessions persist across permutations; start each one as the superuser.
teardown			{ RESET ROLE; }

# A non-owner fails the owner check on f() without waiting for s1.
permutation s1_begin s1_alter_f s2_as_other s2_alter_f s1_commit
permutation s1_begin s1_alter_f s2_as_other s2_replace_f s1_commit

# The owner waits for s1, which gives f() away meanwhile, so the owner check
# fails after the wait.
permutation s1_begin s1_alter_f s2_as_owner s2_alter_f s1_owner_f s1_commit
permutation s1_begin s1_alter_f s2_as_owner s2_replace_f s1_owner_f s1_commit

# A superuser waits for s1, which drops f() meanwhile, so the change reports
# that f() was concurrently dropped.
permutation s1_begin s1_alter_f s2_alter_f s1_drop_f s1_commit
permutation s1_begin s1_alter_f s2_replace_f s1_drop_f s1_commit

# A replacement of g() that drops its parameter default waits for s1, which
# adds that default and creates a view that relies on it, so the replacement
# fails after the wait and the view still works.
permutation s1_begin s1_default_g s2_replace_g s1_view_g s1_commit s2_read_v
