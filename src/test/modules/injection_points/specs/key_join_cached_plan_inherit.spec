# Reusing a cached FOR KEY proof rechecks that customers is still childless.
# Here vip_customers becomes its child between reuse and planning in the
# second call, which, like later calls, must fail with the proof error.

setup
{
	CREATE EXTENSION injection_points;
	CREATE SCHEMA key_join;
	CREATE TABLE key_join.customers (id int PRIMARY KEY);
	CREATE TABLE key_join.vip_customers (id int NOT NULL);
	CREATE TABLE key_join.orders (id int PRIMARY KEY,
	                              customer_id int NOT NULL REFERENCES key_join.customers (id));
	INSERT INTO key_join.customers VALUES (1);
	INSERT INTO key_join.vip_customers VALUES (1);
	INSERT INTO key_join.orders VALUES (10, 1);
	-- The parameter makes each call build a custom plan.
	CREATE FUNCTION key_join.run(min_id int) RETURNS TABLE(out_order_id int, out_customer_id int)
	LANGUAGE plpgsql AS $$
	BEGIN
		RETURN QUERY
		SELECT o.id, c.id
		FROM key_join.customers c
		JOIN key_join.orders o FOR KEY c (id) <- o (customer_id)
		WHERE o.id >= min_id
		ORDER BY 1, 2;
	END $$;
	CREATE FUNCTION key_join.run_sub(min_id int) RETURNS TABLE(out_order_id int, out_customer_id int)
	LANGUAGE plpgsql AS $$
	BEGIN
		RETURN QUERY
		SELECT o.id, c.id
		FROM (SELECT id FROM key_join.customers) c
		JOIN key_join.orders o FOR KEY c (id) <- o (customer_id)
		WHERE o.id >= min_id
		ORDER BY 1, 2;
	END $$;
	CREATE VIEW key_join.customers_v AS SELECT id FROM key_join.customers;
	CREATE FUNCTION key_join.run_view(min_id int) RETURNS TABLE(out_order_id int, out_customer_id int)
	LANGUAGE plpgsql AS $$
	BEGIN
		RETURN QUERY
		SELECT o.id, c.id
		FROM key_join.customers_v c
		JOIN key_join.orders o FOR KEY c (id) <- o (customer_id)
		WHERE o.id >= min_id
		ORDER BY 1, 2;
	END $$;
}

teardown
{
	DROP SCHEMA key_join CASCADE;
	DROP EXTENSION injection_points;
}

session runner
step attach
{
	SELECT FROM injection_points_set_local();
	SELECT FROM injection_points_attach('build-cached-plan-before-key-join-check', 'wait');
}
step run1	{ SELECT * FROM key_join.run(0); }
step run2	{ SELECT * FROM key_join.run(0); }
step run3	{ SELECT * FROM key_join.run(0); }
step sub1	{ SELECT * FROM key_join.run_sub(0); }
step sub2	{ SELECT * FROM key_join.run_sub(0); }
step sub3	{ SELECT * FROM key_join.run_sub(0); }
step view1	{ SELECT * FROM key_join.run_view(0); }
step view2	{ SELECT * FROM key_join.run_view(0); }
step view3	{ SELECT * FROM key_join.run_view(0); }

session ddl
step inherit	{ ALTER TABLE key_join.vip_customers INHERIT key_join.customers; }

session ctl
step wakeup	{ SELECT FROM injection_points_wakeup('build-cached-plan-before-key-join-check'); }
step detach	{ SELECT FROM injection_points_detach('build-cached-plan-before-key-join-check'); }

# customers is a join operand itself.
permutation run1 attach run2 inherit wakeup(run2) detach run3
# customers is inside a FROM-subquery operand.
permutation sub1 attach sub2 inherit wakeup(sub2) detach sub3
# customers is inside a view operand.
permutation view1 attach view2 inherit wakeup(view2) detach view3
