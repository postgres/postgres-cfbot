-- Test that bucket splits are driven by overflow-page allocation.
--
-- An insert no longer bumps a tuple counter; instead, needing a new overflow
-- page is the signal to split.  A bucket of equal hash codes that a split
-- cannot separate is marked unsplittable and stops driving splits, and the
-- mark is cleared when deletes may have made it splittable again.
CREATE EXTENSION pageinspect;

CREATE TABLE hash_split_test (v int8) WITH (autovacuum_enabled = false);
CREATE INDEX hash_split_index ON hash_split_test USING hash (v);

-- Distinct keys split the index as it grows.
INSERT INTO hash_split_test SELECT g FROM generate_series(1, 200000) g;
SELECT maxbucket > 1 AS grew
  FROM hash_metapage_info(get_raw_page('hash_split_index', 0));

-- The index finds every row (probe equals a sequential count).
SET enable_seqscan = off;
SET enable_bitmapscan = off;
SELECT count(*) FROM hash_split_test WHERE v BETWEEN 1 AND 50000;
RESET enable_seqscan;
RESET enable_bitmapscan;

-- A bucket of a single repeated key cannot be separated by splitting, so it
-- is marked unsplittable and the index does not over-split.  200000 equal
-- keys leave maxbucket small, not in the hundreds.
CREATE TABLE hash_dup_test (v int8) WITH (autovacuum_enabled = false);
CREATE INDEX hash_dup_index ON hash_dup_test USING hash (v);
INSERT INTO hash_dup_test SELECT 42 FROM generate_series(1, 200000);
SELECT maxbucket < 64 AS bounded
  FROM hash_metapage_info(get_raw_page('hash_dup_index', 0));
SET enable_seqscan = off;
SET enable_bitmapscan = off;
SELECT count(*) FROM hash_dup_test WHERE v = 42;
RESET enable_seqscan;
RESET enable_bitmapscan;

-- Deleting the duplicates and vacuuming clears the unsplittable mark, so the
-- bucket can split again once distinct keys refill it.
DELETE FROM hash_dup_test;
VACUUM hash_dup_test;
INSERT INTO hash_dup_test SELECT g FROM generate_series(1, 200000) g;
SELECT maxbucket > 1 AS splits_again
  FROM hash_metapage_info(get_raw_page('hash_dup_index', 0));

DROP TABLE hash_split_test;
DROP TABLE hash_dup_test;
DROP EXTENSION pageinspect;
