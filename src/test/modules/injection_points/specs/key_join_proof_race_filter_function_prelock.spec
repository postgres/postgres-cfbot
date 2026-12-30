# FOR KEY proof racing against DROP FUNCTION on a function in a matched
# filter.
#
# The referenced side keeps only the customer whose id equals filter_value().
# CREATE VIEW pauses after parse analysis has resolved filter_value() but
# before the proof has secured it, and DROP FUNCTION removes it in the
# meantime.  CREATE VIEW must then fail cleanly instead of proving the join
# from a function that no longer exists.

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
		customer_id integer NOT NULL REFERENCES key_join.customers (id)
	);
	CREATE FUNCTION key_join.filter_value() RETURNS integer
		LANGUAGE sql IMMUTABLE AS $$
		SELECT 1
		$$;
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
	SELECT FROM injection_points_attach('key-join-before-dependency-lock', 'wait');
}
step create_view
{
	CREATE VIEW key_join.consumer AS
	SELECT c.id AS customer_key, o.customer_id
	FROM (SELECT id FROM key_join.customers
		  WHERE id = key_join.filter_value()) c
	LEFT JOIN key_join.orders o FOR KEY c (id) <- o (customer_id);
}

session ddl
step drop_function
{
	DROP FUNCTION key_join.filter_value();
}

session ctl
step release
{
	SELECT FROM injection_points_wakeup('key-join-before-dependency-lock');
	SELECT FROM injection_points_detach('key-join-before-dependency-lock');
}

permutation create_view drop_function(create_view) release
