# Altering a function does not wait for functions that merely call it or
# that it calls: f() calls g() and contains no key join.

setup
{
	CREATE SCHEMA key_join;
	CREATE FUNCTION key_join.g() RETURNS int LANGUAGE sql RETURN 1;
	CREATE FUNCTION key_join.f() RETURNS int LANGUAGE sql RETURN key_join.g();
}

teardown
{
	DROP SCHEMA key_join CASCADE;
}

session s1
step s1_begin	{ BEGIN; }
step s1_alter_f	{ ALTER FUNCTION key_join.f() STABLE; }
step s1_alter_g	{ ALTER FUNCTION key_join.g() STABLE; }
step s1_commit	{ COMMIT; }

session s2
step s2_alter_f	{ ALTER FUNCTION key_join.f() IMMUTABLE; }
step s2_alter_g	{ ALTER FUNCTION key_join.g() IMMUTABLE; }

# Altering f() does not wait for an open transaction that altered g().
permutation s1_begin s1_alter_g s2_alter_f s1_commit

# Altering g() does not wait for an open transaction that altered f().
permutation s1_begin s1_alter_f s2_alter_g s1_commit
