# ALTER FUNCTION does not deadlock with ALTER POLICY when the policy calls
# the function.

setup
{
	CREATE SCHEMA key_join;
	CREATE TABLE key_join.customers (region int NOT NULL, id int NOT NULL,
	                                 PRIMARY KEY (region, id));
	CREATE TABLE key_join.orders (id int PRIMARY KEY, region int NOT NULL,
	                              customer_id int NOT NULL,
	                              FOREIGN KEY (region, customer_id)
	                                  REFERENCES key_join.customers (region, id));
	CREATE TABLE key_join.guarded (id int);
	INSERT INTO key_join.customers VALUES (1, 1), (2, 1);
	INSERT INTO key_join.orders VALUES (10, 1, 1), (20, 2, 1);
	CREATE FUNCTION key_join.f() RETURNS int LANGUAGE sql STABLE AS 'SELECT 1';
	ALTER TABLE key_join.guarded ENABLE ROW LEVEL SECURITY;
	CREATE POLICY pol ON key_join.guarded USING (key_join.f() = 1);
}

teardown
{
	DROP SCHEMA key_join CASCADE;
}

session s1
step s1_begin		{ BEGIN; }
step s1_lock_guarded
{
	SET deadlock_timeout = '10ms';
	LOCK TABLE key_join.guarded IN ACCESS EXCLUSIVE MODE;
}
step s1_alter_policy
{
	ALTER POLICY pol ON key_join.guarded
	USING (EXISTS (
		SELECT 1
		FROM (SELECT * FROM key_join.customers WHERE region = key_join.f()) c
		JOIN (SELECT * FROM key_join.orders WHERE region = key_join.f()) o
			FOR KEY c (region, id) <- o (region, customer_id)
	));
}
step s1_rollback	{ ROLLBACK; }

session s2
step s2_alter_function
{
	SET deadlock_timeout = '10s';
	ALTER FUNCTION key_join.f() VOLATILE;
}

# s1 holds guarded, whose policy pol calls f(), and then alters pol to a key
# join filtered through f().  Making f() VOLATILE meanwhile does not wait for
# guarded, since no stored proof relies on f(); the new key join is then
# rejected.
permutation s1_begin s1_lock_guarded s2_alter_function s1_alter_policy s1_rollback
