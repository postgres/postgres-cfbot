# FOR KEY proof racing against a change to a view two levels down.
#
# The new view reads outer_customers_v, which reads inner_customers_v, which
# reads all of customers.  CREATE VIEW pauses right after it has chosen a
# proof that every order finds its customer through outer_customers_v.
# Concurrent CREATE OR REPLACE VIEW then filters inner_customers_v, so some
# customers disappear, and must fail because the new view's proof would no
# longer hold.

setup
{
	CREATE EXTENSION injection_points;
	CREATE SCHEMA key_join;
	CREATE TABLE key_join.customers
	(
		id integer PRIMARY KEY,
		visible boolean NOT NULL
	);
	CREATE TABLE key_join.orders
	(
		id integer PRIMARY KEY,
		customer_id integer NOT NULL REFERENCES key_join.customers (id)
	);
	CREATE VIEW key_join.inner_customers_v AS
		SELECT id, visible FROM key_join.customers;
	CREATE VIEW key_join.outer_customers_v AS
		SELECT id FROM key_join.inner_customers_v;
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
	FROM key_join.outer_customers_v c
	JOIN key_join.orders_v o FOR KEY c (id) <- o (customer_id);
}

session ddl
step replace_inner
{
	CREATE OR REPLACE VIEW key_join.inner_customers_v AS
	SELECT id, visible FROM key_join.customers WHERE visible;
}

session ctl
step release
{
	SELECT FROM injection_points_wakeup('key-join-after-proof-match');
	SELECT FROM injection_points_detach('key-join-after-proof-match');
}

permutation create_view replace_inner(create_view) release
