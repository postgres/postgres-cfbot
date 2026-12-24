# Copyright (c) 2026, PostgreSQL Global Development Group

# Window clauses, cursors and other tuplestore users give the same results
# whether their tuplestores spill (work_mem 64kB) or not (1GB), in random
# window queries and in fixed scenarios.  The summary goes to
# window-<label>.txt.
#
# SPILL_WINDOW_QUERIES (default 300) sets the number of random queries,
# SPILL_WINDOW_SEED (default 1) their seed.
use strict;
use warnings FATAL => 'all';
use FindBin;
use lib $FindBin::RealBin;
use PostgreSQL::Test::Cluster;
use PostgreSQL::Test::Utils;
use SpillResult;
use Test::More;

if (!$ENV{PG_TEST_EXTRA} || $ENV{PG_TEST_EXTRA} !~ /\bspill_stress\b/)
{
	plan skip_all => "test spill_stress not enabled in PG_TEST_EXTRA";
}

my $nqueries = $ENV{SPILL_WINDOW_QUERIES} // 300;
srand($ENV{SPILL_WINDOW_SEED} // 1);

my $node = PostgreSQL::Test::Cluster->new('main');
$node->init(extra => ['--no-locale']);
$node->start;

# o has ties for RANGE and GROUPS.  pad is computed in wv rather than stored,
# so that it reaches the tuplestore uncompressed; every 50th row is wider
# than a block.
$node->safe_psql(
	'postgres', q{
CREATE TABLE w AS
  SELECT i, i % 3 AS g, i / 7 AS o, (i * 37) % 101 AS v
  FROM generate_series(1, 3000) i;
CREATE VIEW wv AS
  SELECT i, g, o, v,
         repeat(md5(i::text), CASE WHEN i % 50 = 0 THEN 300 ELSE 1 + i % 7 END) AS pad
  FROM w OFFSET 0;
CREATE TABLE small AS SELECT i FROM generate_series(1, 100) i;
VACUUM ANALYZE w, small;
});

# Run a script with both settings; return the two outputs, and whether
# either of them has an error
sub both
{
	my ($sql) = @_;
	my @out;
	my $err = 0;
	foreach my $wm ('64kB', '1GB')
	{
		my ($stdout, $stderr);
		my $ret = $node->psql(
			'postgres', "SET work_mem = '$wm';\n$sql",
			stdout => \$stdout,
			stderr => \$stderr);
		$err = 1 if $ret != 0 || $stderr =~ /ERROR|FATAL|PANIC/;
		push @out, "$stdout\n$stderr";
	}
	return (@out, $err);
}

sub pick { return $_[ int(rand(@_)) ]; }

my @offsets = (0, 1, 5, 50, 300, 1500);

# A frame bound and its rank: start must not come after end
sub bound
{
	my ($is_start) = @_;
	my @b =
	  $is_start
	  ? (
		[ 'UNBOUNDED PRECEDING', 0 ],
		[ 'P', 1 ],
		[ 'CURRENT ROW', 2 ],
		[ 'F', 3 ])
	  : (
		[ 'P', 1 ],
		[ 'CURRENT ROW', 2 ],
		[ 'F', 3 ],
		[ 'UNBOUNDED FOLLOWING', 4 ]);
	my ($s, $r) = @{ pick(@b) };
	$s = pick(@offsets) . ' PRECEDING' if $s eq 'P';
	$s = pick(@offsets) . ' FOLLOWING' if $s eq 'F';
	return ($s, $r);
}

sub window_query
{
	my $part = rand() < 0.5 ? 'PARTITION BY g ' : '';
	my $expr;

	if (rand() < 0.25)
	{
		# functions that ignore the frame and need a total order
		my $k = pick(1, 2, 10, 300, 2000);
		$expr = pick(
			"lead(v, $k)", "lag(v, $k)",
			'row_number()', 'rank()',
			'ntile(5)', "lead(length(pad), $k)"
		) . " OVER (${part}ORDER BY o, i)";
	}
	else
	{
		my $mode = pick('ROWS', 'RANGE', 'GROUPS');
		my ($start, $sr, $end, $er);
		do
		{
			($start, $sr) = bound(1);
			($end, $er) = bound(0);
		} while ($sr > $er);
		my $excl = pick(
			'',
			'',
			' EXCLUDE CURRENT ROW',
			' EXCLUDE GROUP',
			' EXCLUDE TIES',
			' EXCLUDE NO OTHERS');

		# Peers can come in any order, so only ROWS frames, which order by
		# a unique key, may use functions that depend on the order
		my ($order, $fn);
		if ($mode eq 'ROWS')
		{
			$order = 'o, i';
			$fn = pick(
				'sum(v)', 'count(*)',
				'min(v)', 'max(v)',
				'avg(v)', 'first_value(v)',
				'last_value(v)', 'nth_value(v, 3)',
				'max(length(pad))');
		}
		else
		{
			$order = 'o';
			$fn = pick(
				'sum(v)', 'count(*)', 'min(v)', 'max(v)',
				'avg(v)', 'max(length(pad))');
		}
		$expr =
		  "$fn OVER (${part}ORDER BY $order $mode BETWEEN $start AND $end$excl)";
	}
	return "SELECT md5(string_agg(i || ':' || coalesce(f::text, '-') || ':' "
	  . "|| length(pad), ',' ORDER BY i)) FROM (SELECT i, pad, $expr AS f FROM wv) s;";
}

my @rows;
my ($fail, $first) = (0, '');
for my $q (1 .. $nqueries)
{
	my $sql = window_query();
	my ($spill, $mem, $err) = both($sql);
	next if $spill eq $mem && !$err;
	$fail++;
	$first ||= "query $q: $sql";
}
push @rows, [ 'random window queries', $nqueries, $fail, $first ];
is($fail, 0, "$nqueries random window queries") or diag($first);

my %scenarios = (
	'scroll cursor past either end' => q{
BEGIN;
DECLARE a1 SCROLL CURSOR FOR SELECT i, repeat('x', 100) AS p FROM generate_series(1, 20000) i;
FETCH LAST FROM a1;
FETCH BACKWARD 2 FROM a1;
FETCH ABSOLUTE 1 FROM a1;
FETCH BACKWARD 1 FROM a1;
FETCH BACKWARD 1 FROM a1;
FETCH FORWARD 1 FROM a1;
MOVE FORWARD ALL IN a1;
FETCH FORWARD 1 FROM a1;
FETCH BACKWARD 1 FROM a1;
MOVE BACKWARD ALL IN a1;
FETCH BACKWARD 1 FROM a1;
FETCH FORWARD 1 FROM a1;
COMMIT;
},
	'held cursors, scroll and no scroll' => q{
BEGIN;
DECLARE b1 SCROLL CURSOR WITH HOLD FOR SELECT i, repeat('x', 100) AS p FROM generate_series(1, 20000) i;
MOVE FORWARD ALL IN b1;
COMMIT;
FETCH BACKWARD 1 FROM b1;
FETCH ABSOLUTE 5 FROM b1;
CLOSE b1;
BEGIN;
DECLARE c1 NO SCROLL CURSOR WITH HOLD FOR SELECT i, repeat('x', 100) AS p FROM generate_series(1, 20000) i;
MOVE FORWARD 15000 IN c1;
COMMIT;
FETCH 1 FROM c1;
CLOSE c1;
},
	'held cursor moves' => q{
BEGIN; DECLARE c SCROLL CURSOR WITH HOLD FOR SELECT i, repeat('x', 1000) FROM small ORDER BY i; COMMIT;
FETCH PRIOR FROM c; MOVE BACKWARD 5 IN c; FETCH 1 FROM c;
MOVE FORWARD 10 IN c; FETCH 1 FROM c; MOVE BACKWARD 3 IN c; FETCH 1 FROM c;
MOVE BACKWARD ALL IN c; FETCH 1 FROM c; MOVE BACKWARD 1 IN c; MOVE BACKWARD 1 IN c; FETCH 1 FROM c;
MOVE FORWARD ALL IN c; FETCH 1 FROM c; FETCH PRIOR FROM c; MOVE FORWARD ALL IN c; MOVE BACKWARD 1 IN c; FETCH 1 FROM c;
MOVE ABSOLUTE 99 IN c; FETCH 1 FROM c; MOVE ABSOLUTE 105 IN c; FETCH PRIOR FROM c;
MOVE ABSOLUTE 0 IN c; FETCH 1 FROM c; MOVE ABSOLUTE -1 IN c; FETCH PRIOR FROM c;
MOVE ABSOLUTE 50 IN c; MOVE RELATIVE -25 IN c; FETCH 1 FROM c; MOVE RELATIVE 200 IN c; FETCH PRIOR FROM c;
MOVE RELATIVE -200 IN c; FETCH 1 FROM c; MOVE FORWARD 100 IN c; MOVE FORWARD 1 IN c; FETCH BACKWARD 1 FROM c;
CLOSE c;
},
	'CTE read twice in lockstep' => q{
SET enable_hashjoin = off;
SET enable_nestloop = off;
WITH c AS MATERIALIZED (SELECT i, repeat('x', 100) AS p FROM generate_series(1, 20000) i ORDER BY i)
SELECT count(*), sum(c1.i), sum(length(c2.p)) FROM c c1 JOIN c c2 USING (i);
WITH c AS MATERIALIZED (SELECT i, repeat('x', 100) AS p FROM generate_series(1, 5000) i)
SELECT c1.i, (SELECT count(*) FROM c c2 WHERE c2.i <= c1.i) AS n, (SELECT sum(length(p)) FROM c c3) AS s
FROM c c1 WHERE c1.i BETWEEN 1001 AND 1003;
},
	'frames over many wide rows' => q{
CREATE TEMP TABLE tsidx_rows AS
  SELECT i, (i * 7919) % 10007 AS w, md5(i::text) || repeat('z', (i % 7) * 20) AS v
  FROM generate_series(1, 8000) i;
SELECT md5(string_agg(concat_ws(',', i, m1, m2, m3, s1, f1, n1, l1, g1, g2, c1, x1), ';' ORDER BY i))
FROM (SELECT i,
  max(w) OVER (ORDER BY i ROWS BETWEEN 500 PRECEDING AND CURRENT ROW) AS m1,
  max(w) OVER (ORDER BY i ROWS BETWEEN 300 PRECEDING AND 300 FOLLOWING) AS m2,
  max(w) OVER (ORDER BY i ROWS BETWEEN CURRENT ROW AND 300 FOLLOWING) AS m3,
  sum(i) OVER (ORDER BY i ROWS BETWEEN 2000 PRECEDING AND CURRENT ROW) AS s1,
  first_value(v) OVER (ORDER BY i ROWS BETWEEN 1000 PRECEDING AND CURRENT ROW) AS f1,
  nth_value(v, 1000) OVER (ORDER BY i ROWS BETWEEN UNBOUNDED PRECEDING
                                              AND UNBOUNDED FOLLOWING) AS n1,
  last_value(v) OVER (ORDER BY i ROWS BETWEEN CURRENT ROW AND 1000 FOLLOWING) AS l1,
  lag(v, 700) OVER (ORDER BY i) AS g1,
  lead(v, 700) OVER (ORDER BY i) AS g2,
  count(*) OVER (ORDER BY i / 10 RANGE BETWEEN 50 PRECEDING AND 50 FOLLOWING) AS c1,
  max(w) OVER (ORDER BY i / 5 GROUPS BETWEEN 100 PRECEDING AND 100 FOLLOWING
               EXCLUDE CURRENT ROW) AS x1
FROM tsidx_rows) f;
},
	'held cursor moved before commit' => q{
BEGIN;
DECLARE tsidx_cur SCROLL CURSOR WITH HOLD FOR
  SELECT i FROM generate_series(1, 20000) i;
MOVE ABSOLUTE 15000 IN tsidx_cur;
COMMIT;
FETCH RELATIVE 0 FROM tsidx_cur;
FETCH ABSOLUTE 7 FROM tsidx_cur;
FETCH BACKWARD 1 FROM tsidx_cur;
FETCH ABSOLUTE 19999 FROM tsidx_cur;
CLOSE tsidx_cur;
},
	'window over many rows of 1.9kB' => q{
CREATE TEMP TABLE tsidx_wide AS
  SELECT i, repeat('x', 1900) AS p FROM generate_series(1, 20000) i;
SELECT count(*), sum(s) FROM
  (SELECT i, p, sum(i) OVER (ORDER BY i ROWS BETWEEN 100 PRECEDING AND CURRENT ROW) s
   FROM tsidx_wide) w
WHERE length(p) = 1900;
},
	'many read pointers into one store' => q{
CREATE TEMP TABLE tsidx_many AS
  SELECT i, md5(i::text) || repeat('y', i % 50) AS v FROM generate_series(1, 8000) i;
SELECT md5(string_agg(concat_ws(',', i, a1, b1, a2, b2, a3, b3, a4, b4, a5, b5,
                                a6, b6, a7, b7, a8, b8, s1, f1), ';' ORDER BY i))
FROM (SELECT i,
  lag(v, 100) OVER w AS a1, lead(v, 100) OVER w AS b1,
  lag(v, 300) OVER w AS a2, lead(v, 300) OVER w AS b2,
  lag(v, 600) OVER w AS a3, lead(v, 600) OVER w AS b3,
  lag(v, 1000) OVER w AS a4, lead(v, 1000) OVER w AS b4,
  lag(v, 1500) OVER w AS a5, lead(v, 1500) OVER w AS b5,
  lag(v, 2100) OVER w AS a6, lead(v, 2100) OVER w AS b6,
  lag(v, 2800) OVER w AS a7, lead(v, 2800) OVER w AS b7,
  lag(v, 3600) OVER w AS a8, lead(v, 3600) OVER w AS b8,
  sum(i) OVER (ORDER BY i ROWS BETWEEN 1500 PRECEDING AND 700 FOLLOWING) AS s1,
  first_value(v) OVER (ORDER BY i ROWS BETWEEN 2500 PRECEDING AND CURRENT ROW) AS f1
FROM tsidx_many WINDOW w AS (ORDER BY i)) q;
},
	'hash join of rows wider than a block' => q{
SET enable_mergejoin = off;
SET enable_nestloop = off;
SET hash_mem_multiplier = 1;
SELECT count(*), sum(length(a.p) + length(b.p)), sum(a.i * 3 + b.i)
FROM (SELECT i, repeat(md5(i::text), 400) AS p
      FROM generate_series(1, 3000) i OFFSET 0) a
JOIN (SELECT i, repeat(md5((i * 7)::text), 300) AS p
      FROM generate_series(1, 3000) i OFFSET 0) b USING (i);
},
	# Sets work_mem itself and checks its own rows, so both runs do the same
	'scroll cursor at many work_mem sizes' => q{
CREATE FUNCTION pg_temp.wide_first(n int) RETURNS TABLE (g int, p text)
LANGUAGE plpgsql AS $$
BEGIN
  RETURN QUERY SELECT i, CASE WHEN i <= 30 THEN repeat('x', 1500) ELSE '' END
    FROM generate_series(1, n) i;
END $$;
CREATE FUNCTION pg_temp.check_copyout() RETURNS text LANGUAGE plpgsql AS $$
DECLARE
  c refcursor;
  r record;
  k int;
BEGIN
  -- some of these sizes leave memtuples an odd length
  FOR kb IN 77..700 BY 13 LOOP
    PERFORM set_config('work_mem', kb || 'kB', true);
    OPEN c SCROLL FOR SELECT * FROM pg_temp.wide_first(50000);
    FOREACH k IN ARRAY ARRAY[50000, 1, 25000, 49999, 2, 37501] LOOP
      FETCH ABSOLUTE k FROM c INTO r;
      IF r.g IS DISTINCT FROM k THEN
        RAISE EXCEPTION 'work_mem %kB: row % read as %', kb, k, r.g;
      END IF;
    END LOOP;
    CLOSE c;
  END LOOP;
  RETURN 'ok';
END $$;
SELECT pg_temp.check_copyout();
},
	'transition table read several times' => q{
CREATE TEMP TABLE e1 (i int, p text);
INSERT INTO e1 SELECT i, repeat('x', 100) FROM generate_series(1, 20000) i;
CREATE FUNCTION pg_temp.e1_trig() RETURNS trigger LANGUAGE plpgsql AS $$
DECLARE r record;
BEGIN
  SELECT count(*) AS n, sum(i) AS s INTO r FROM newt;
  RAISE NOTICE 'q1 % %', r.n, r.s;
  SELECT count(*) AS n FROM newt a JOIN newt b USING (i) INTO r;
  RAISE NOTICE 'q2 %', r.n;
  FOR r IN SELECT i FROM newt WHERE i % 5000 = 0 ORDER BY i LOOP
    RAISE NOTICE 'q3 %', r.i;
  END LOOP;
  RETURN NULL;
END $$;
CREATE TRIGGER e1t AFTER UPDATE ON e1 REFERENCING NEW TABLE AS newt
  FOR EACH STATEMENT EXECUTE FUNCTION pg_temp.e1_trig();
UPDATE e1 SET i = i + 1;
},
	# Results only; that the scans take no read pointer of their own is not
	# checked here
	'transition table queries that stop or fail part way' => q{
CREATE TEMP TABLE e2 (i int, p text);
INSERT INTO e2 SELECT i, repeat('x', 100) FROM generate_series(1, 20000) i;
CREATE FUNCTION pg_temp.e2_trig() RETURNS trigger LANGUAGE plpgsql AS $$
DECLARE s bigint := 0; v int; n int := 0;
BEGIN
  -- each query stops in a different block of the spilled table
  FOR k IN 0..19999 BY 97 LOOP
    SELECT i INTO v FROM newt OFFSET k LIMIT 1;
    s := s + v;
  END LOOP;
  IF s <> (SELECT sum(k + 2) FROM generate_series(0, 19999, 97) k) THEN
    RAISE EXCEPTION 'offset sum %', s;
  END IF;
  RAISE NOTICE 'sum %', s;
  -- each query fails part way, and the error is caught
  FOR k IN 1..20000 BY 97 LOOP
    BEGIN
      PERFORM 1 FROM newt WHERE 1 / (i - 1 - k) IS NULL;
    EXCEPTION WHEN division_by_zero THEN
      n := n + 1;
    END;
  END LOOP;
  RAISE NOTICE 'caught %', n;
  -- an outer scan and a subplan rescanned for each of its rows interleave;
  -- the subplan stops past the outer row, before it, or at the end
  SELECT sum((SELECT b.i FROM newt b WHERE b.i > a.i LIMIT 1)) INTO s
    FROM newt a WHERE a.i % 1000 = 0;
  IF s <> (SELECT sum(a + 1) FROM generate_series(1000, 20000, 1000) a) THEN
    RAISE EXCEPTION 'next %', s;
  END IF;
  SELECT sum((SELECT b.i FROM newt b WHERE b.i > a.i - 500 LIMIT 1)) INTO s
    FROM newt a WHERE a.i % 1000 = 0;
  IF s <> (SELECT sum(a - 499) FROM generate_series(1000, 20000, 1000) a) THEN
    RAISE EXCEPTION 'behind %', s;
  END IF;
  SELECT sum((SELECT count(*) FROM newt b WHERE b.i > a.i)) INTO s
    FROM newt a WHERE a.i % 1000 = 0;
  IF s <> (SELECT sum(20001 - a) FROM generate_series(1000, 20000, 1000) a) THEN
    RAISE EXCEPTION 'rest %', s;
  END IF;
  RAISE NOTICE 'interleaved ok';
  RETURN NULL;
END $$;
CREATE TRIGGER e2t AFTER UPDATE ON e2 REFERENCING NEW TABLE AS newt
  FOR EACH STATEMENT EXECUTE FUNCTION pg_temp.e2_trig();
UPDATE e2 SET i = i + 1;
},);

foreach my $name (sort keys %scenarios)
{
	my ($spill, $mem, $err) = both($scenarios{$name});
	my $ok = $spill eq $mem && !$err;
	push @rows,
	  [ $name, 1, $ok ? 0 : 1, $ok ? '' : $err ? 'error' : 'output differs' ];
	ok($ok, $name) or diag("64kB:\n$spill\n1GB:\n$mem");
}

my $file = SpillResult::write_table('window', $node,
	[ 'test', 'queries', 'failures', 'first failure' ], \@rows);
note("results in $file");

$node->stop;
done_testing();
