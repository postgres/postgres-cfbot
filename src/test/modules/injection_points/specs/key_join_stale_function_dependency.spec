# Revalidation of stored FOR KEY proofs racing against DROP FUNCTION.
#
# The SQL-body function dep() contains a FOR KEY join that relies on
# orders' foreign key.  Altering that foreign key revalidates dep(); the
# ALTER pauses after finding dep() as a dependent object, and DROP FUNCTION
# removes dep() in the meantime.  The ALTER must then skip the dropped
# function and succeed.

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
		customer_id integer NOT NULL,
		CONSTRAINT orders_customer_id_fkey
			FOREIGN KEY (customer_id) REFERENCES key_join.customers (id)
	);
	CREATE FUNCTION key_join.dep() RETURNS TABLE(customer_id integer, order_id integer)
		LANGUAGE sql
		BEGIN ATOMIC
			SELECT c.id, o.id
			FROM key_join.customers c
			JOIN key_join.orders o FOR KEY c (id) <- o (customer_id);
		END;
}

teardown
{
	DROP SCHEMA key_join CASCADE;
	DROP EXTENSION injection_points;
}

session alterer
setup
{
	SELECT FROM injection_points_set_local();
	SELECT FROM injection_points_attach('key-join-before-dependent-function-lookup',
										'wait');
}
step alter_fk
{
	ALTER TABLE key_join.orders
		ALTER CONSTRAINT orders_customer_id_fkey NOT ENFORCED;
}

session ddl
step drop_function
{
	DROP FUNCTION key_join.dep();
}

session ctl
step release
{
	SELECT FROM injection_points_wakeup('key-join-before-dependent-function-lookup');
	SELECT FROM injection_points_detach('key-join-before-dependent-function-lookup');
}

permutation alter_fk drop_function(alter_fk) release
