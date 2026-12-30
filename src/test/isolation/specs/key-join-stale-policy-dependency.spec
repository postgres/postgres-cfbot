# Revalidation copes with a key-join policy that is dropped while
# revalidation waits for it.

setup
{
	CREATE SCHEMA key_join;
	CREATE TABLE key_join.customers (id int PRIMARY KEY);
	CREATE TABLE key_join.orders (id int PRIMARY KEY,
	                              customer_id int NOT NULL,
	                              CONSTRAINT orders_customer_id_fkey FOREIGN KEY (customer_id)
	                                  REFERENCES key_join.customers (id));
	CREATE TABLE key_join.guarded (id int);
	INSERT INTO key_join.customers VALUES (1);
	INSERT INTO key_join.orders VALUES (10, 1);
	ALTER TABLE key_join.guarded ENABLE ROW LEVEL SECURITY;
	CREATE POLICY pol ON key_join.guarded
	USING (EXISTS (
		SELECT 1
		FROM key_join.customers c
		JOIN key_join.orders o FOR KEY c (id) <- o (customer_id)
	));
}

teardown
{
	DROP SCHEMA key_join CASCADE;
}

session s1
step s1_begin		{ BEGIN; }
step s1_drop_policy	{ DROP POLICY pol ON key_join.guarded; }
step s1_commit		{ COMMIT; }

session s2
step s2_alter_fk
{
	ALTER TABLE key_join.orders
		ALTER CONSTRAINT orders_customer_id_fkey NOT ENFORCED;
}

# Making orders_customer_id_fkey NOT ENFORCED waits for s1's uncommitted
# DROP POLICY of pol, then succeeds, since no proof relies on the foreign key
# any more.
permutation s1_begin s1_drop_policy s2_alter_fk s1_commit
