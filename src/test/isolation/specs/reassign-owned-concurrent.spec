# Tests for REASSIGN OWNED while an object owned by the role is concurrently
# dropped or given to another owner.

setup
{
	CREATE ROLE regress_reassign_old;
	CREATE ROLE regress_reassign_new;
	CREATE ROLE regress_reassign_other;
	CREATE TABLE reassign_keep (a int);
	CREATE TABLE reassign_target (a int);
	CREATE FUNCTION reassign_func() RETURNS int LANGUAGE sql AS 'SELECT 1';
	ALTER TABLE reassign_keep OWNER TO regress_reassign_old;
	ALTER TABLE reassign_target OWNER TO regress_reassign_old;
	ALTER FUNCTION reassign_func() OWNER TO regress_reassign_old;
	SELECT lo_create(424242);
	ALTER LARGE OBJECT 424242 OWNER TO regress_reassign_old;
	CREATE SCHEMA reassign_schema AUTHORIZATION regress_reassign_old;
}

teardown
{
	DROP TABLE IF EXISTS reassign_keep, reassign_target;
	DROP SCHEMA reassign_schema;
	DROP FUNCTION reassign_func();
	SELECT lo_unlink(oid) FROM pg_largeobject_metadata WHERE oid = 424242;
	DROP ROLE regress_reassign_old;
	DROP ROLE regress_reassign_new;
	DROP ROLE regress_reassign_other;
}

session s1
step s1_begin	{ BEGIN; }
step s1_drop	{ DROP TABLE reassign_target; }
step s1_alter	{ ALTER TABLE reassign_target OWNER TO regress_reassign_other; }
step s1_lock	{ LOCK TABLE reassign_keep; }
step s1_commit	{ COMMIT; }

session s2
step s2_reassign	{ REASSIGN OWNED BY regress_reassign_old TO regress_reassign_new; }
step s2_owners
{
	SELECT 'table ' || relname AS object, pg_get_userbyid(relowner) AS owner
	FROM pg_class WHERE relname LIKE 'reassign_%'
	UNION ALL
	SELECT 'function', pg_get_userbyid(proowner)
	FROM pg_proc WHERE proname = 'reassign_func'
	UNION ALL
	SELECT 'large object', pg_get_userbyid(lomowner)
	FROM pg_largeobject_metadata WHERE oid = 424242
	UNION ALL
	SELECT 'schema', pg_get_userbyid(nspowner)
	FROM pg_namespace WHERE nspname = 'reassign_schema'
	ORDER BY 1;
}

# Session s3 changes objects while REASSIGN OWNED waits for the lock on
# reassign_keep held by s1.  This relies on REASSIGN OWNED visiting
# reassign_keep first: it processes the role's pg_shdepend entries in physical
# order, and reassign_keep is the first object setup gives to the role.
session s3
step s3_change
{
	ALTER FUNCTION reassign_func() OWNER TO regress_reassign_other;
	SELECT lo_unlink(424242);
	ALTER SCHEMA reassign_schema OWNER TO regress_reassign_other;
}
step s3_give_away
{
	ALTER TABLE reassign_target OWNER TO regress_reassign_other;
	ALTER SCHEMA reassign_schema OWNER TO regress_reassign_other;
}
step s3_give_back
{
	ALTER TABLE reassign_target OWNER TO regress_reassign_old;
	ALTER SCHEMA reassign_schema OWNER TO regress_reassign_old;
}

# REASSIGN OWNED blocks on the table that is being dropped, and must skip it
# once the drop has committed.
permutation s1_begin s1_drop s2_reassign s1_commit s2_owners

# REASSIGN OWNED blocks on the table whose owner is being changed, and must
# leave it alone once the table no longer belongs to the old role.
permutation s1_begin s1_alter s2_reassign s1_commit s2_owners

# Objects given to another owner or dropped while REASSIGN OWNED waits must
# be left alone.
permutation s1_begin s1_lock s2_reassign s3_change s1_commit s2_owners

# Objects given to another owner and back while REASSIGN OWNED waits still
# belong to the old role, so they must be reassigned.
permutation s1_begin s1_lock s2_reassign s3_give_away s3_give_back s1_commit s2_owners
