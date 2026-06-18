# A key-join SELECT blocks only concurrent changes that could break its proof.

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
step s1_begin			{ BEGIN; }
step s1_lock_customers	{ LOCK TABLE key_join.customers IN ACCESS EXCLUSIVE MODE; }
step s1_key_join
{
	SELECT o.id, o.customer_id
	FROM key_join.customers c
	JOIN key_join.orders o FOR KEY c (id) <- o (customer_id);
}
step s1_commit			{ COMMIT; }

session s2
step s2_select_orders	{ SELECT id, customer_id FROM key_join.orders; }
step s2_insert_customer	{ INSERT INTO key_join.customers VALUES (99); }
step s2_create_child	{ CREATE TABLE key_join.vip_customers () INHERITS (key_join.customers); }

# A plain SELECT from orders does not wait while customers, which orders
# references, is locked: only a FOR KEY join consults the foreign key.
permutation s1_begin s1_lock_customers s2_select_orders s1_commit

# An INSERT into customers does not wait for an open key-join SELECT.
permutation s1_begin s1_key_join s2_insert_customer s1_commit

# Adding an inheritance child to customers waits until the key-join SELECT's
# transaction ends, since rows in the child would break the proof.
permutation s1_begin s1_key_join s2_create_child s1_commit
