# FOR KEY proofs racing against DROP of a custom equality operator or its
# function.
#
# The customers key is a unique index with a custom btree operator class
# whose equality operator =# compares integers by bucket of ten, and the
# orders foreign key relies on that index.  CREATE VIEW pauses at three
# different points while proving the join, and concurrent DDL drops the
# operator or its function.  In each case the view is either dropped with the
# operator or not created at all.

setup
{
	CREATE EXTENSION injection_points;
	CREATE SCHEMA key_join;
	CREATE FUNCTION key_join.bucket_cmp(a integer, b integer) RETURNS integer
		LANGUAGE sql IMMUTABLE STRICT AS $$
		SELECT CASE WHEN a / 10 < b / 10 THEN -1
					WHEN a / 10 > b / 10 THEN 1
					ELSE 0 END
		$$;
	CREATE FUNCTION key_join.bucket_eq(a integer, b integer) RETURNS boolean
		LANGUAGE sql IMMUTABLE STRICT AS $$
		SELECT a / 10 = b / 10
		$$;
	CREATE OPERATOR key_join.=# (
		LEFTARG = integer,
		RIGHTARG = integer,
		FUNCTION = key_join.bucket_eq,
		COMMUTATOR = OPERATOR(key_join.=#),
		RESTRICT = eqsel,
		JOIN = eqjoinsel,
		MERGES
	);
	CREATE OPERATOR CLASS key_join.bucket_int4_ops
		FOR TYPE integer USING btree AS
		OPERATOR 3 key_join.=# (integer, integer),
		FUNCTION 1 key_join.bucket_cmp(integer, integer);

	CREATE TABLE key_join.customers
	(
		id integer NOT NULL
	);
	CREATE UNIQUE INDEX customers_bucket_idx
		ON key_join.customers USING btree (id key_join.bucket_int4_ops);
	CREATE TABLE key_join.orders
	(
		customer_id integer NOT NULL REFERENCES key_join.customers (id)
	);
	CREATE VIEW key_join.customers_v AS SELECT id FROM key_join.customers;
	CREATE VIEW key_join.orders_v AS SELECT customer_id FROM key_join.orders;
}

teardown
{
	DROP SCHEMA key_join CASCADE;
	DROP EXTENSION injection_points;
}

session creator
setup
{
	/*
	 * When the DDL and CREATE VIEW deadlock, CREATE VIEW is the one that
	 * fails: it detects the deadlock long before the DDL session does.
	 */
	SET deadlock_timeout = '100ms';
	SELECT FROM injection_points_set_local();
}
step attach_match
{
	SELECT FROM injection_points_attach('key-join-after-proof-match', 'wait');
}
step attach_fkcopy
{
	SELECT FROM injection_points_attach('key-join-after-fkey-list-copy', 'wait');
}
step attach_eqop
{
	SELECT FROM injection_points_attach('key-join-after-equality-operator-lock', 'wait');
}
step create_view
{
	CREATE VIEW key_join.consumer AS
	SELECT c.id AS customer_key, o.customer_id
	FROM key_join.customers_v c
	LEFT JOIN key_join.orders_v o FOR KEY c (id) <- o (customer_id);
}

session ddl
setup
{
	SET deadlock_timeout = '10s';
}
step drop_operator
{
	DROP OPERATOR key_join.=# (integer, integer) CASCADE;
}
step drop_function
{
	DROP FUNCTION key_join.bucket_eq(integer, integer) CASCADE;
}

session ctl
step release_match
{
	SELECT FROM injection_points_wakeup('key-join-after-proof-match');
	SELECT FROM injection_points_detach('key-join-after-proof-match');
}
step release_fkcopy
{
	SELECT FROM injection_points_wakeup('key-join-after-fkey-list-copy');
	SELECT FROM injection_points_detach('key-join-after-fkey-list-copy');
}
step release_eqop
{
	SELECT FROM injection_points_wakeup('key-join-after-equality-operator-lock');
	SELECT FROM injection_points_detach('key-join-after-equality-operator-lock');
}

# The proof has been chosen: dropping the operator cascades to the new view.
permutation attach_match create_view(drop_operator notices 1) drop_operator(create_view) release_match
# The proof has read the orders foreign keys but not yet secured the operator:
# DROP OPERATOR gets there first, and CREATE VIEW fails with a deadlock.
permutation attach_fkcopy create_view(drop_operator) drop_operator release_fkcopy
# The proof has secured the operator but not yet its function: DROP FUNCTION
# gets there first, and CREATE VIEW fails with a deadlock.
permutation attach_eqop create_view(drop_function) drop_function release_eqop
