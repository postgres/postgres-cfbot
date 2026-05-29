# Revalidating key-join proofs does not lock views that contain no key join.

setup
{
	CREATE SCHEMA key_join;
	CREATE TABLE key_join.t (id int PRIMARY KEY);
	CREATE VIEW key_join.v AS SELECT id FROM key_join.t;
}

teardown
{
	DROP SCHEMA key_join CASCADE;
}

session s1
step s1_begin		{ BEGIN; }
step s1_enable_rls	{ ALTER TABLE key_join.t ENABLE ROW LEVEL SECURITY; }
step s1_alter_view	{ ALTER VIEW key_join.v SET (security_barrier = true); }
step s1_commit		{ COMMIT; }

session s2
step s2_enable_rls	{ ALTER TABLE key_join.t ENABLE ROW LEVEL SECURITY; }
step s2_alter_view	{ ALTER VIEW key_join.v SET (security_barrier = true); }

# Altering v does not wait for an open transaction that enabled row-level
# security on t, which v reads.
permutation s1_begin s1_enable_rls s2_alter_view s1_commit

# Enabling row-level security on t does not wait for an open transaction
# that altered v, which reads t.
permutation s1_begin s1_alter_view s2_enable_rls s1_commit
