# Revalidation copes with a key-join view that is dropped while revalidation
# waits for it.

setup
{
	CREATE SCHEMA key_join;
	CREATE TABLE key_join.customers (id int PRIMARY KEY);
	CREATE TABLE key_join.orders (id int PRIMARY KEY,
	                              customer_id int NOT NULL,
	                              CONSTRAINT orders_customer_id_fkey FOREIGN KEY (customer_id)
	                                  REFERENCES key_join.customers (id));
	INSERT INTO key_join.customers VALUES (1);
	INSERT INTO key_join.orders VALUES (10, 1);
	CREATE VIEW key_join.consumer AS
		SELECT c.id AS customer_id, o.id AS order_id
		FROM key_join.customers c
		JOIN key_join.orders o FOR KEY c (id) <- o (customer_id);
}

teardown
{
	DROP SCHEMA key_join CASCADE;
}

session s1
step s1_begin			{ BEGIN; }
step s1_lock_rewrite
{
	SET deadlock_timeout = '100ms';
	LOCK TABLE pg_rewrite IN ACCESS EXCLUSIVE MODE;
}
step s1_drop_consumer	{ DROP VIEW key_join.consumer; }
step s1_commit			{ COMMIT; }

session s2
step s2_alter_fk
{
	SET deadlock_timeout = '10s';
	ALTER TABLE key_join.orders
		ALTER CONSTRAINT orders_customer_id_fkey NOT ENFORCED;
}

# s1 holds pg_rewrite, so making orders_customer_id_fkey NOT ENFORCED waits
# while s1 drops consumer.  It then succeeds, since no proof relies on the
# foreign key any more.
permutation s1_begin s1_lock_rewrite s2_alter_fk s1_drop_consumer s1_commit
