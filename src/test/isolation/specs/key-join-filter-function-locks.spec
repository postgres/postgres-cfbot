# Changing a function that a key join's matched filter calls serializes with
# the proofs that rely on it.

setup
{
	CREATE SCHEMA key_join;
	CREATE TABLE key_join.customers (region int NOT NULL, id int NOT NULL,
	                                 PRIMARY KEY (region, id));
	CREATE TABLE key_join.orders (id int PRIMARY KEY, region int NOT NULL,
	                              customer_id int NOT NULL,
	                              FOREIGN KEY (region, customer_id)
	                                  REFERENCES key_join.customers (region, id));
	INSERT INTO key_join.customers VALUES (1, 1), (2, 1);
	INSERT INTO key_join.orders VALUES (10, 1, 1), (20, 2, 1);
	CREATE FUNCTION key_join.f() RETURNS int LANGUAGE sql STABLE AS 'SELECT 1';
	CREATE VIEW key_join.v_customers AS
		SELECT * FROM key_join.customers WHERE region = key_join.f();
	CREATE VIEW key_join.v_orders AS
		SELECT * FROM key_join.orders WHERE region = key_join.f();
	CREATE FUNCTION key_join.g() RETURNS int LANGUAGE sql STABLE RETURN 1;
	CREATE FUNCTION key_join.h() RETURNS TABLE (order_id int) LANGUAGE sql
	BEGIN ATOMIC
		SELECT o.id
		FROM (SELECT * FROM key_join.customers WHERE region = key_join.g()) c
		JOIN (SELECT * FROM key_join.orders WHERE region = key_join.g()) o
			FOR KEY c (region, id) <- o (region, customer_id);
	END;
}

teardown
{
	DROP SCHEMA key_join CASCADE;
}

session s1
step s1_begin	{ BEGIN; }
step s1_replace_f
{
	CREATE OR REPLACE FUNCTION key_join.f() RETURNS int
		LANGUAGE sql VOLATILE AS 'SELECT 1';
}
step s1_alter_h	{ ALTER FUNCTION key_join.h() STABLE; }
step s1_commit	{ COMMIT; }

session s2
step s2_create_view
{
	CREATE VIEW key_join.v AS
	SELECT o.id AS order_id, c.id
	FROM key_join.v_customers c
	JOIN key_join.v_orders o FOR KEY c (region, id) <- o (region, customer_id);
}
step s2_alter_g	{ ALTER FUNCTION key_join.g() IMMUTABLE; }

# CREATE VIEW v over v_customers and v_orders, which filter through f(),
# waits for the transaction that makes f() VOLATILE, then rejects the proof.
permutation s1_begin s1_replace_f s2_create_view s1_commit

# Altering g() waits for an open transaction that altered h(), whose stored
# key join filters through g().
permutation s1_begin s1_alter_h s2_alter_g s1_commit
