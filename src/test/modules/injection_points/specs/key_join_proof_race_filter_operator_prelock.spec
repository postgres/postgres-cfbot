# FOR KEY proof racing against DROP OPERATOR on an operator in a matched
# filter.
#
# The referenced side keeps only the customer whose id matches 1::bigint
# through the cross-type operator =##.  CREATE VIEW pauses after parse
# analysis has resolved =## but before the proof has secured it, and DROP
# OPERATOR removes it in the meantime.  CREATE VIEW must then fail cleanly
# instead of proving the join from an operator that no longer exists.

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
	CREATE FUNCTION key_join.filter_eq(a integer, b bigint) RETURNS boolean
		LANGUAGE sql IMMUTABLE STRICT AS $$
		SELECT a = b::integer
		$$;
	CREATE OPERATOR key_join.=## (
		LEFTARG = integer,
		RIGHTARG = bigint,
		FUNCTION = key_join.filter_eq
	);
	CREATE OPERATOR FAMILY key_join.filter_hash_ops USING hash;
	CREATE OPERATOR CLASS key_join.filter_hash_int4_ops
		FOR TYPE integer USING hash FAMILY key_join.filter_hash_ops AS
		OPERATOR 1 = (integer, integer),
		FUNCTION 1 hashint4(integer);
	ALTER OPERATOR FAMILY key_join.filter_hash_ops USING hash ADD
		OPERATOR 1 key_join.=## (integer, bigint),
		FUNCTION 1 hashint8(bigint);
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
	SELECT FROM injection_points_attach('key-join-after-fkey-list-copy', 'wait');
}
step create_view
{
	CREATE VIEW key_join.consumer AS
	SELECT c.id AS customer_key, o.customer_id
	FROM (SELECT id FROM key_join.customers
		  WHERE id OPERATOR(key_join.=##) 1::bigint) c
	LEFT JOIN key_join.orders o FOR KEY c (id) <- o (customer_id);
}

session ddl
step drop_operator
{
	DROP OPERATOR key_join.=## (integer, bigint) CASCADE;
}

session ctl
# The pause point is reached once per relation in the proof; detaching right
# after the first wakeup lets the later ones pass without pausing.
step release
{
	SELECT FROM injection_points_wakeup('key-join-after-fkey-list-copy');
	SELECT FROM injection_points_detach('key-join-after-fkey-list-copy');
}

permutation create_view drop_operator release
