# A partition descriptor rebuilt after another session's partition DDL
#
# A rebuild takes the bounds of partitions whose pg_class row is unchanged
# from the previous descriptor, in their canonical order, and sorts the bounds
# of the others in.  Here the new partitions have increasing OIDs but
# decreasing bounds, so they arrive out of order.
#
# Then another session moves a partition to another bound, or to another
# parent and to another bound there, or to another parent and back, while the
# first session has the bounds it had before: a rebuild must not use those.
#
# Last, a transaction commits while another session has pg_class locked, after
# a table that the first session had used was dropped: the commit must not
# need to read the catalogs.

setup
{
  CREATE TABLE pdr_range (a int) PARTITION BY RANGE (a);
  CREATE TABLE pdr_list (a int) PARTITION BY LIST (a);
  CREATE TABLE pdr_hash (a int) PARTITION BY HASH (a);
  CREATE TABLE pdr_plain (a int);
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
  CREATE TABLE pdr_range2 (a int) PARTITION BY RANGE (a);
  CREATE TABLE pdr_range2_0 PARTITION OF pdr_range2 FOR VALUES FROM (10000) TO (10010);
}

teardown
{
  DROP TABLE IF EXISTS pdr_range, pdr_list, pdr_hash, pdr_range2, pdr_range_1, pdr_plain;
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
step s1both
{
  SELECT count(*) FROM pdr_range;
  SELECT count(*) FROM pdr_range2;
}
step s1reparented
{
  INSERT INTO pdr_range2 VALUES (15);
  SELECT count(*) FROM pdr_range;
  SELECT tableoid::regclass, a FROM pdr_range2 ORDER BY a;
}
step s1rebound
{
  INSERT INTO pdr_range2 VALUES (3500);
  SELECT tableoid::regclass, a FROM pdr_range2 ORDER BY a;
}
step s1begin
{
  BEGIN;
  SET LOCAL lock_timeout = '10ms';
  INSERT INTO pdr_plain VALUES (1);
}
step s1commit		{ COMMIT; }
step s1count		{ SELECT count(*) FROM pdr_plain; }
step s1range2only	{ INSERT INTO pdr_range2 VALUES (15); }
step s1back
{
  SELECT count(*) FROM pdr_range;
  SELECT count(*) FROM pdr_range2;
}

session s2
step s2move
{
  ALTER TABLE pdr_range DETACH PARTITION pdr_range_1;
  ALTER TABLE pdr_range ATTACH PARTITION pdr_range_1 FOR VALUES FROM (2000) TO (3000);
}
step s2drop		{ DROP TABLE pdr_range; }
step s2lock		{ BEGIN; LOCK TABLE pg_class IN ACCESS EXCLUSIVE MODE; }
step s2unlock		{ COMMIT; }
step s2reparent
{
  ALTER TABLE pdr_range DETACH PARTITION pdr_range_1;
  ALTER TABLE pdr_range2 ATTACH PARTITION pdr_range_1 FOR VALUES FROM (10) TO (20);
}
step s2rebound
{
  ALTER TABLE pdr_range2 DETACH PARTITION pdr_range_1;
  DELETE FROM pdr_range_1;
  ALTER TABLE pdr_range2 ATTACH PARTITION pdr_range_1 FOR VALUES FROM (3000) TO (4000);
}
step s2back
{
  ALTER TABLE pdr_range2 DETACH PARTITION pdr_range_1;
  ALTER TABLE pdr_range ATTACH PARTITION pdr_range_1 FOR VALUES FROM (10) TO (20);
}
step s2moveempty
{
  ALTER TABLE pdr_range DETACH PARTITION pdr_range_1;
  DELETE FROM pdr_range_1;
  ALTER TABLE pdr_range ATTACH PARTITION pdr_range_1 FOR VALUES FROM (2000) TO (3000);
}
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
permutation s1both s2reparent s1reparented s2rebound s1rebound
permutation s1both s2reparent s1range2only s2back s1back s2moveempty s1moved s1movedcheck
permutation s1both s2drop s1begin s2lock s1commit s2unlock s1count
