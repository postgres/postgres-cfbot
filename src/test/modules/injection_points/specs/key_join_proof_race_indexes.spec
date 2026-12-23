# FOR KEY proof racing against DROP INDEX CONCURRENTLY.
#
# The view customers_orders_v left-joins customers to orders, so
# customers_orders_v.customer_id is unique only because of the unique index
# orders_customer_id_bare_idx on orders (customer_id).  The new view's proof
# relies on that.  CREATE VIEW pauses right after it has chosen the proof, and
# DROP INDEX CONCURRENTLY must then fail because the new view depends on the
# index.

setup
{
	CREATE EXTENSION injection_points;
	CREATE SCHEMA key_join;
	CREATE TABLE key_join.customers
	(
		id integer PRIMARY KEY
	);
	CREATE TABLE key_join.orders
	(
		id integer PRIMARY KEY,
		customer_id integer NOT NULL REFERENCES key_join.customers (id)
	);
	CREATE UNIQUE INDEX orders_customer_id_bare_idx
		ON key_join.orders (customer_id);
	CREATE TABLE key_join.invoices
	(
		id integer PRIMARY KEY,
		customer_id integer NOT NULL REFERENCES key_join.customers (id)
	);
	CREATE VIEW key_join.customers_v AS SELECT id FROM key_join.customers;
	CREATE VIEW key_join.orders_v AS SELECT id, customer_id FROM key_join.orders;
	CREATE VIEW key_join.invoices_v AS
		SELECT id, customer_id FROM key_join.invoices;
	CREATE VIEW key_join.customers_orders_v AS
		SELECT c.id AS customer_id, o.id AS order_id,
			   o.customer_id AS order_customer_id
		FROM key_join.customers_v c
		LEFT JOIN key_join.orders_v o FOR KEY c (id) <- o (customer_id);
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
	SELECT co.customer_id, co.order_id, i.id AS invoice_id
	FROM key_join.customers_orders_v co
	JOIN key_join.invoices_v i FOR KEY co (customer_id) <- i (customer_id);
}

session ddl
step drop_idx
{
	DROP INDEX CONCURRENTLY key_join.orders_customer_id_bare_idx;
}

session ctl
step release
{
	SELECT FROM injection_points_wakeup('key-join-after-proof-match');
	SELECT FROM injection_points_detach('key-join-after-proof-match');
}

permutation create_view drop_idx(create_view) release
