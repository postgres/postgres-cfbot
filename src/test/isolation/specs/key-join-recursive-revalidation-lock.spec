# Revalidation follows only the dependencies a proof relies on.

setup
{
	CREATE SCHEMA key_join;
	CREATE TABLE key_join.x (id int);
	ALTER TABLE key_join.x ENABLE ROW LEVEL SECURITY;
	CREATE TABLE key_join.customers (region int NOT NULL, id int NOT NULL,
	                                 PRIMARY KEY (region, id));
	CREATE TABLE key_join.orders (id int PRIMARY KEY, region int NOT NULL,
	                              customer_id int NOT NULL,
	                              FOREIGN KEY (region, customer_id)
	                                  REFERENCES key_join.customers (region, id));
	INSERT INTO key_join.x VALUES (1);
	INSERT INTO key_join.customers VALUES (1, 1), (2, 1);
	INSERT INTO key_join.orders VALUES (10, 1, 1), (20, 2, 1);
	CREATE VIEW key_join.dep AS
		SELECT c.region, c.id, (SELECT count(*) FROM key_join.x) AS marker
		FROM key_join.customers c;
	CREATE VIEW key_join.consumer AS
		SELECT o.id AS order_id, dep.id
		FROM key_join.dep
		JOIN key_join.orders o FOR KEY dep (region, id) <- o (region, customer_id);
}

teardown
{
	DROP SCHEMA key_join CASCADE;
}

session s1
step s1_disable_rls
{
	SET deadlock_timeout = '10ms';
	ALTER TABLE key_join.x DISABLE ROW LEVEL SECURITY;
}

session s2
step s2_replace_dep
{
	SET deadlock_timeout = '10s';
	BEGIN;
	ALTER VIEW key_join.dep SET (security_barrier = false);
	CREATE OR REPLACE VIEW key_join.dep AS
		SELECT c.region, c.id, (SELECT count(*) FROM key_join.x) AS marker
		FROM key_join.customers c;
	COMMIT;
}

session s3
step s3_begin		{ BEGIN; }
step s3_lock_orders	{ LOCK TABLE key_join.orders IN ACCESS EXCLUSIVE MODE; }
step s3_commit		{ COMMIT; }

# consumer's proof relies on dep, but not on x, which dep reads only in a
# scalar subquery.  Disabling row-level security on x does not wait for s3,
# which holds orders; replacing dep waits for s3 without deadlocking.
permutation s3_begin s3_lock_orders s1_disable_rls s2_replace_dep s3_commit
