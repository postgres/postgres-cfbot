-- Test allocation and freeing of hash index overflow pages.
--
-- Searching for a free overflow page and freeing one don't lock the
-- metapage.  When there is no free page, the index is extended by a batch
-- of 64 overflow pages, all but the first left free in the bitmap.
--
-- A bucket filled with one repeated key chains overflow pages: once a split
-- of it moves no tuples it is marked unsplittable and stops driving splits
-- (see _hash_doinsert()), so further inserts of that key extend its overflow
-- chain without growing the index.  This test inspects that overflow chain.
CREATE EXTENSION pageinspect;

CREATE TABLE hash_ovfl_test (v int4) WITH (autovacuum_enabled = false);
CREATE INDEX hash_ovfl_index ON hash_ovfl_test USING hash (v);

-- Report the overflow pages (and their free bits) by walking the bitmap,
-- which lists exactly the overflow pages regardless of how many bucket
-- pages incidental splits have added.  "several" hides the exact page
-- count, which depends on the tuple width.
CREATE FUNCTION hash_ovfl_pages(OUT bit_set bool, OUT several bool)
RETURNS SETOF record LANGUAGE sql AS $$
  SELECT (hash_bitmap_info('hash_ovfl_index', b)).bitstatus, count(*) > 1
    FROM hash_metapage_info(get_raw_page('hash_ovfl_index', 0)) m,
         generate_series(m.mapp[1] + 1,
                         m.spares[m.ovflpoint + 1]
                         + m.mapp[1] - 1) b
   GROUP BY 1 ORDER BY 1
$$;
CREATE FUNCTION hash_ovfl_meta(OUT firstfree int8, OUT ovflpages int8)
LANGUAGE sql AS $$
  SELECT firstfree, spares[ovflpoint + 1]
    FROM hash_metapage_info(get_raw_page('hash_ovfl_index', 0))
$$;

-- Only the bitmap page counts as an overflow page so far.
SELECT * FROM hash_ovfl_meta();

-- Fill one bucket with a single key, past its primary page.  The bucket is
-- flagged unsplittable and chains overflow pages; the first extends the
-- index by a batch of 64, and the rest come from that batch.
INSERT INTO hash_ovfl_test SELECT 1 FROM generate_series(1, 4000);
SELECT * FROM hash_ovfl_meta();
SELECT * FROM hash_ovfl_pages();

-- Freeing overflow pages clears their bits, and leaves firstfree alone.
DELETE FROM hash_ovfl_test WHERE v = 1;
VACUUM hash_ovfl_test;
SELECT * FROM hash_ovfl_meta();
SELECT * FROM hash_ovfl_pages();

-- New inserts of the key reuse the freed overflow pages.  VACUUM cleared
-- the unsplittable mark, so the first new overflow page makes the bucket
-- split once more; finding again that the split moves nothing re-marks it,
-- and the rest of the chain is rebuilt from the freed batch.
INSERT INTO hash_ovfl_test SELECT 1 FROM generate_series(1, 1500);
SELECT * FROM hash_ovfl_meta();
SELECT * FROM hash_ovfl_pages();

-- The index still finds every row.
SET enable_seqscan = off;
SET enable_bitmapscan = off;
SELECT count(*) FROM hash_ovfl_test WHERE v = 1;
RESET enable_seqscan;
RESET enable_bitmapscan;
SELECT count(*) FROM hash_ovfl_test WHERE v = 1;

DROP TABLE hash_ovfl_test;
DROP FUNCTION hash_ovfl_pages, hash_ovfl_meta;
DROP EXTENSION pageinspect;
