# While a key-join view or materialized view is being created, other
# key-join proofs over its tables and DDL that could break its proof wait for
# it, but DML and maintenance do not.

setup
{
	CREATE SCHEMA key_join;
	CREATE TABLE key_join.customers (id int PRIMARY KEY);
	CREATE TABLE key_join.orders (id int PRIMARY KEY,
	                              customer_id int NOT NULL REFERENCES key_join.customers (id));
	INSERT INTO key_join.customers VALUES (1), (2), (3);
	INSERT INTO key_join.orders VALUES (10, 1), (20, 2);
}

teardown
{
	DROP SCHEMA key_join CASCADE;
}

session s1
step s1_begin	{ BEGIN; }
step s1_create_view
{
	CREATE VIEW key_join.v AS
	SELECT o.id, o.customer_id
	FROM key_join.customers c
	JOIN key_join.orders o FOR KEY c (id) <- o (customer_id);
}
step s1_create_matview
{
	CREATE MATERIALIZED VIEW key_join.mv AS
	SELECT o.id, o.customer_id
	FROM key_join.customers c
	JOIN key_join.orders o FOR KEY c (id) <- o (customer_id)
	WITH NO DATA;
}
step s1_commit	{ COMMIT; }

session s2
step s2_create_view
{
	CREATE OR REPLACE VIEW key_join.v2 AS
	SELECT o.id, o.customer_id
	FROM key_join.customers c
	JOIN key_join.orders o FOR KEY c (id) <- o (customer_id);
}
step s2_create_child	{ CREATE TABLE key_join.vip_customers () INHERITS (key_join.customers); }
step s2_insert_customer	{ INSERT INTO key_join.customers VALUES (99); }
step s2_analyze			{ ANALYZE key_join.customers; }
step s2_vacuum			{ VACUUM key_join.customers; }

# A second key-join view over customers and orders waits for the first.
permutation s1_begin s1_create_view s2_create_view s1_commit

# Adding an inheritance child to customers waits for the materialized view,
# then fails, since rows in the child would break its proof.
permutation s1_begin s1_create_matview s2_create_child s1_commit

# An INSERT into customers does not wait for the view.
permutation s1_begin s1_create_view s2_insert_customer s1_commit

# ANALYZE and VACUUM of customers do not wait for the view.
permutation s1_begin s1_create_view s2_analyze s2_vacuum s1_commit
