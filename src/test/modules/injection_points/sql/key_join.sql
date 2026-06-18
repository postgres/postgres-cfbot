CREATE EXTENSION injection_points;

SELECT injection_points_set_local();

CREATE SCHEMA injection_point_key_join;
CREATE TABLE injection_point_key_join.customers
(
    id int PRIMARY KEY,
    visible text
);
CREATE TABLE injection_point_key_join.orders
(
    id int PRIMARY KEY,
    customer_id int NOT NULL
        REFERENCES injection_point_key_join.customers (id),
    visible text
);

INSERT INTO injection_point_key_join.customers VALUES (1, 'customer-one');
INSERT INTO injection_point_key_join.orders VALUES (10, 1, 'order-one');

-- Populate the relcache FK list before attaching the injection point.
SELECT c.visible AS customer_visible, o.visible AS order_visible
FROM injection_point_key_join.customers c
JOIN injection_point_key_join.orders o FOR KEY c (id) <- o (customer_id);

SELECT injection_points_attach('key-join-after-fkey-list-copy',
                               'invalidate_system_caches');

SELECT c.visible AS customer_visible, o.visible AS order_visible
FROM injection_point_key_join.customers c
JOIN injection_point_key_join.orders o FOR KEY c (id) <- o (customer_id);

SELECT injection_points_detach('key-join-after-fkey-list-copy');

DROP SCHEMA injection_point_key_join CASCADE;
DROP EXTENSION injection_points;
