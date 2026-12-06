# A partition descriptor rebuilt after another session added partitions
#
# The partition bound cache hands the bounds of the previous descriptor to
# partition_bounds_create() in their canonical order, followed by the new
# ones.  Here the new partitions have increasing OIDs but decreasing bounds,
# so they arrive out of order and must be sorted and merged in.
#
# Then another session moves a partition to another bound while the first
# session keeps its descriptor: the next rebuild must not reuse the old bound.
#
# Last, the first session's record of a table survives the move, and is
# released after another session drops the table, once the first session
# has committed one more transaction.  A build that sees invalidations
# arrive is not recorded (as with debug_discard_caches), so that case only
# compares counts.

setup
{
  CREATE TABLE pdr_range (a int) PARTITION BY RANGE (a);
  CREATE TABLE pdr_list (a int) PARTITION BY LIST (a);
  CREATE TABLE pdr_hash (a int) PARTITION BY HASH (a);
  DO $$
  BEGIN
    FOR i IN 0..19 LOOP
      EXECUTE format('CREATE TABLE pdr_range_%s PARTITION OF pdr_range FOR VALUES FROM (%s) TO (%s)', i, i * 10, i * 10 + 10);
      EXECUTE format('CREATE TABLE pdr_list_%s PARTITION OF pdr_list FOR VALUES IN (%s)', i, i);
    END LOOP;
    FOR i IN 0..31 LOOP
      IF i NOT IN (23, 27, 31) THEN
        EXECUTE format('CREATE TABLE pdr_hash_%s PARTITION OF pdr_hash FOR VALUES WITH (MODULUS 32, REMAINDER %s)', i, i);
      END IF;
    END LOOP;
  END
  $$;
}

teardown
{
  DROP TABLE IF EXISTS pdr_range, pdr_list, pdr_hash;
}

session s1
step s1build
{
  INSERT INTO pdr_range VALUES (5);
  INSERT INTO pdr_list VALUES (5);
  SELECT count(*) FROM pdr_hash;
}
step s1route
{
  INSERT INTO pdr_range VALUES (950), (750), (550), (195);
  INSERT INTO pdr_list VALUES (90), (70), (50), (19);
  INSERT INTO pdr_hash SELECT g FROM generate_series(1, 200) g;
  SELECT tableoid::regclass, a FROM pdr_range WHERE a >= 195 ORDER BY a;
  SELECT tableoid::regclass, a FROM pdr_list WHERE a >= 19 ORDER BY a;
  SELECT count(*) FROM pdr_hash;
  SELECT count(*) FROM pdr_hash WHERE satisfies_hash_partition('pdr_hash'::regclass, 32, 23, a) <> (tableoid = 'pdr_hash_x23'::regclass);
}

step s1moved		{ INSERT INTO pdr_range VALUES (2500); }
step s1movedold		{ INSERT INTO pdr_range VALUES (15); }
step s1movedcheck
{
  SELECT tableoid::regclass, a FROM pdr_range WHERE a IN (15, 2500) ORDER BY a;
}
step s1record		{ SELECT count(*) FROM pdr_range; }
step s1save
{
  CREATE TEMP TABLE pdr_records AS
    SELECT count(*) AS n FROM pg_backend_memory_contexts
    WHERE name = 'partition descriptor record';
}
step s1kept
{
  SELECT count(*) = (SELECT n FROM pdr_records) AS kept
  FROM pg_backend_memory_contexts
  WHERE name = 'partition descriptor record';
}
step s1trivial		{ SELECT 1; }
step s1released
{
  SELECT count(*) AS records FROM pg_backend_memory_contexts
  WHERE name = 'partition descriptor record';
  DROP TABLE pdr_records;
}

session s2
step s2move
{
  ALTER TABLE pdr_range DETACH PARTITION pdr_range_1;
  ALTER TABLE pdr_range ATTACH PARTITION pdr_range_1 FOR VALUES FROM (2000) TO (3000);
}
step s2drop		{ DROP TABLE pdr_range; }
step s2add
{
  CREATE TABLE pdr_range_x1 PARTITION OF pdr_range FOR VALUES FROM (900) TO (1000);
  CREATE TABLE pdr_range_x2 PARTITION OF pdr_range FOR VALUES FROM (700) TO (800);
  CREATE TABLE pdr_range_x3 PARTITION OF pdr_range FOR VALUES FROM (500) TO (600);
  CREATE TABLE pdr_list_x1 PARTITION OF pdr_list FOR VALUES IN (90);
  CREATE TABLE pdr_list_x2 PARTITION OF pdr_list FOR VALUES IN (70);
  CREATE TABLE pdr_list_x3 PARTITION OF pdr_list FOR VALUES IN (50);
  CREATE TABLE pdr_hash_x31 PARTITION OF pdr_hash FOR VALUES WITH (MODULUS 32, REMAINDER 31);
  CREATE TABLE pdr_hash_x27 PARTITION OF pdr_hash FOR VALUES WITH (MODULUS 32, REMAINDER 27);
  CREATE TABLE pdr_hash_x23 PARTITION OF pdr_hash FOR VALUES WITH (MODULUS 32, REMAINDER 23);
}

permutation s1build s2add s1route
permutation s1build s2move s1moved s1movedold s1movedcheck
permutation s1record s1save s2move s1moved s1kept s2drop s1trivial s1released
