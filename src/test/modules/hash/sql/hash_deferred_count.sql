-- Test the deferred tuple count of hash index inserts.
--
-- An insert that finds the metapage lock taken leaves its tuple uncounted,
-- in this backend's pending count for the index, instead of waiting for the
-- lock.  A later insert that gets the lock adds the pending tuples to the
-- count.  Once HASH_MAX_PENDING_TUPLES (256) would be pending, the insert
-- waits for the lock and flushes its pending tuples.  While attached,
-- hash-insert-defer-count forces the conditional lock attempt to fail
-- in every backend, not just the one that attached it.
CREATE EXTENSION injection_points;
CREATE EXTENSION pageinspect;
SELECT injection_points_set_local();

-- Keep the index relcache entries for these cross-statement count checks,
-- even in builds that release unused entries at the end of a statement.
BEGIN;
CREATE TABLE hash_count_test (v int4) WITH (autovacuum_enabled = false);
CREATE INDEX hash_count_index ON hash_count_test USING hash (v);

-- Without contention, the count is exact
INSERT INTO hash_count_test SELECT g FROM generate_series(1, 10) g;
SELECT ntuples FROM hash_metapage_info(get_raw_page('hash_count_index', 0));

-- Deferred inserts leave the count alone
SELECT injection_points_attach('hash-insert-defer-count', 'notice');
INSERT INTO hash_count_test SELECT g FROM generate_series(1, 20) g;
SELECT ntuples FROM hash_metapage_info(get_raw_page('hash_count_index', 0));

-- The next insert that gets the lock counts this tuple and the 20 pending
SELECT injection_points_detach('hash-insert-defer-count');
INSERT INTO hash_count_test VALUES (1);
SELECT ntuples FROM hash_metapage_info(get_raw_page('hash_count_index', 0));

-- The insert that would leave 256 pending waits for the lock instead and
-- counts them all: of these 300, the first 255 defer and the 256th flushes
-- all 256, leaving 44 pending
SELECT injection_points_attach('hash-insert-defer-count', 'notice');
INSERT INTO hash_count_test SELECT g FROM generate_series(1, 300) g;
SELECT ntuples FROM hash_metapage_info(get_raw_page('hash_count_index', 0));

-- With the lock free again, the next insert counts itself and the 44 pending
SELECT injection_points_detach('hash-insert-defer-count');
INSERT INTO hash_count_test VALUES (1);
SELECT ntuples FROM hash_metapage_info(get_raw_page('hash_count_index', 0));
SELECT count(*) FROM hash_count_test;

-- Each index keeps its own pending count, in its own relcache entry.  On a
-- fresh table with two hash indexes, deferred inserts leave both counts at
-- their build value, and a later counted insert advances each by the same
-- amount, so one index's pending tuples never leak into the other.
TRUNCATE hash_count_test;
INSERT INTO hash_count_test SELECT g FROM generate_series(1, 10) g;
CREATE INDEX hash_count_index2 ON hash_count_test USING hash (v);
SELECT injection_points_attach('hash-insert-defer-count', 'notice');
INSERT INTO hash_count_test SELECT g FROM generate_series(1, 20) g;
SELECT injection_points_detach('hash-insert-defer-count');
-- both built on 10 rows, both still show 10 with 20 tuples pending each
SELECT ntuples FROM hash_metapage_info(get_raw_page('hash_count_index', 0));
SELECT ntuples FROM hash_metapage_info(get_raw_page('hash_count_index2', 0));
-- one counted insert flushes each index's own 21, independently
INSERT INTO hash_count_test VALUES (1);
SELECT ntuples FROM hash_metapage_info(get_raw_page('hash_count_index', 0));
SELECT ntuples FROM hash_metapage_info(get_raw_page('hash_count_index2', 0));

COMMIT;

-- A single writer that repeatedly flushes its pending tuples can split
-- a two-bucket index even when every conditional lock attempt fails.
DROP INDEX hash_count_index, hash_count_index2;
TRUNCATE hash_count_test;
INSERT INTO hash_count_test SELECT 1 FROM generate_series(1, 10);
ANALYZE hash_count_test;
CREATE INDEX hash_count_index ON hash_count_test USING hash (v);
SELECT maxbucket FROM hash_metapage_info(get_raw_page('hash_count_index', 0));
SELECT injection_points_attach('hash-insert-defer-count', 'notice');
INSERT INTO hash_count_test SELECT g FROM generate_series(1, 10000) g;
SELECT injection_points_detach('hash-insert-defer-count');
SELECT maxbucket > 1 AS split,
       ntuples >= 10010 - 255 AND ntuples <= 10010 AS count_ok
  FROM hash_metapage_info(get_raw_page('hash_count_index', 0));

-- Index scans see the deferred tuples
SET enable_seqscan = off;
SET enable_bitmapscan = off;
SELECT count(*) FROM hash_count_test WHERE v = 1;
SELECT count(*) FROM hash_count_test WHERE v = 9999;
RESET enable_seqscan;
RESET enable_bitmapscan;

DROP TABLE hash_count_test;
DROP EXTENSION pageinspect;
DROP EXTENSION injection_points;
