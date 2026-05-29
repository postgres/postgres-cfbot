# FOR KEY proofs racing against DDL on the base tables behind their views.
#
# CREATE VIEW pauses right after it has chosen a proof that reads the keys of
# customers and orders through customers_v and orders_v.  Concurrent DDL then
# removes or weakens one of those keys.  The DDL must either fail because the
# new view now depends on the key, or cascade to the new view; it must never
# leave a view whose proof no longer holds.

setup
{
	CREATE EXTENSION injection_points;
	CREATE SCHEMA key_join;
	CREATE TABLE key_join.customers
	(
		id integer CONSTRAINT customers_pkey PRIMARY KEY
	);
	CREATE TABLE key_join.orders
	(
		id integer PRIMARY KEY,
		customer_id integer CONSTRAINT orders_customer_id_not_null NOT NULL,
		CONSTRAINT orders_customer_id_fkey
			FOREIGN KEY (customer_id) REFERENCES key_join.customers (id)
	);
	CREATE VIEW key_join.customers_v AS SELECT id FROM key_join.customers;
	CREATE VIEW key_join.orders_v AS SELECT id, customer_id FROM key_join.orders;
}

teardown
{
	DROP SCHEMA key_join CASCADE;
	DROP EXTENSION injection_points;
}

session creator
setup
{
	SELECT FROM injection_points_set_local();
	SELECT FROM injection_points_attach('key-join-after-proof-match', 'wait');
}
step create_view
{
	CREATE VIEW key_join.consumer AS
	SELECT c.id AS customer_id, o.id AS order_id,
		   o.customer_id AS order_customer_id
	FROM key_join.customers_v c
	LEFT JOIN key_join.orders_v o FOR KEY c (id) <- o (customer_id);
}

session ddl
step drop_fk
{
	ALTER TABLE key_join.orders DROP CONSTRAINT orders_customer_id_fkey;
}
step drop_not_null
{
	ALTER TABLE key_join.orders ALTER COLUMN customer_id DROP NOT NULL;
}
step drop_pk_cascade
{
	ALTER TABLE key_join.customers DROP CONSTRAINT customers_pkey CASCADE;
}
step enable_rls
{
	ALTER TABLE key_join.customers ENABLE ROW LEVEL SECURITY;
}
step add_inherits
{
	CREATE TABLE key_join.vip_customers () INHERITS (key_join.customers);
}

session ctl
step release
{
	SELECT FROM injection_points_wakeup('key-join-after-proof-match');
	SELECT FROM injection_points_detach('key-join-after-proof-match');
}

# The foreign key and the NOT NULL constraint cannot be dropped while the view
# depends on them.
permutation create_view drop_fk(create_view) release
permutation create_view drop_not_null(create_view) release
# Dropping the referenced key with CASCADE also drops the view.
permutation create_view(drop_pk_cascade notices 1) drop_pk_cascade(create_view) release
# Row-level security on customers could hide referenced rows, and an
# inheritance child would add rows that the customers key does not cover, so
# the DDL fails because the view's proof would no longer hold.
permutation create_view enable_rls(create_view) release
permutation create_view add_inherits(create_view) release
