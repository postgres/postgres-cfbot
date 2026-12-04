# Copyright (c) 2026, PostgreSQL Global Development Group

# Time queries that spill to temporary files.  Each case runs once to warm
# up and then SPILL_BENCH_RUNS times (default 5).  bench-<label>.txt gets
# the median, minimum and maximum time, the temporary blocks read and
# written per run, and a digest of the results.
#
# Use a build without assertions; times from other builds mean little.
use strict;
use warnings FATAL => 'all';
use Digest::MD5 qw(md5_hex);
use FindBin;
use lib $FindBin::RealBin;
use PostgreSQL::Test::Cluster;
use PostgreSQL::Test::Utils;
use SpillResult;
use Test::More;

if (!$ENV{PG_TEST_EXTRA} || $ENV{PG_TEST_EXTRA} !~ /\bspill_bench\b/)
{
	plan skip_all => "test spill_bench not enabled in PG_TEST_EXTRA";
}

my $runs = $ENV{SPILL_BENCH_RUNS} // 5;

my $node = PostgreSQL::Test::Cluster->new('main');
$node->init(extra => ['--no-locale']);
$node->append_conf(
	'postgresql.conf', q{
shared_buffers = 256MB
shared_preload_libraries = 'pg_stat_statements'
pg_stat_statements.track_utility = on
max_parallel_workers_per_gather = 0
jit = off
autovacuum = off
});
$node->start;
$node->safe_psql(
	'postgres', q{
CREATE EXTENSION pg_stat_statements;
CREATE TABLE rw AS SELECT i, repeat(md5(i::text), 3) AS pad
  FROM generate_series(1, 200000) i;
SELECT setseed(0.5);
CREATE TABLE hg AS SELECT (random() * 2e6)::int AS k, md5(g::text) AS v
  FROM generate_series(1, 4000000) g;
CREATE TABLE mg AS SELECT i / 1000 AS k, repeat(md5(i::text), 3) AS pad
  FROM generate_series(1, 200000) i;
VACUUM ANALYZE rw, hg, mg;
});

sub win
{
	my ($tag, $expr, $n) = @_;
	return "SELECT /*$tag*/ sum(f) FROM (SELECT $expr AS f "
	  . "FROM generate_series(1, $n) g) s;";
}

sub winw
{
	my ($tag, $expr) = @_;
	return "SELECT /*$tag*/ sum(f)::text || ':' || max(length(pad)) FROM "
	  . "(SELECT pad, $expr AS f FROM rw) s;";
}

sub held
{
	my ($w, $n, $wm) = @_;
	return
		"SET work_mem = '$wm';\nBEGIN;\n"
	  . "DECLARE hc SCROLL CURSOR WITH HOLD FOR "
	  . "SELECT i, repeat('x', $w) AS p FROM generate_series(1, $n) i;\nCOMMIT;\n";
}

sub loop
{
	my ($tag, $dir) = @_;
	return
		"DO \$\$ /*$tag*/ DECLARE c refcursor := 'hc'; r record; n int := 0; "
	  . "BEGIN LOOP FETCH $dir FROM c INTO r; EXIT WHEN NOT FOUND; n := n + 1; "
	  . "END LOOP; RAISE NOTICE 'rows %', n; END \$\$;";
}

sub mat
{
	my ($tag, $reps, $n) = @_;
	return
		"WITH x AS MATERIALIZED (SELECT g, repeat(md5(g::text), $reps) AS v "
	  . "FROM generate_series(1, $n) g) SELECT /*$tag*/ count(*), sum(length(v)) FROM x;";
}

my $wm64 = "SET work_mem = '64kB';";
my $wm4 = "SET work_mem = '4MB';";
my $hagg = "$wm4 SET hash_mem_multiplier = 1; SET enable_sort = off;";
my $hj =
  "SET work_mem = '1MB'; SET enable_mergejoin = off; SET enable_nestloop = off;";
my $mj = "$wm64 SET enable_hashjoin = off; SET enable_nestloop = off;";

# Does this build have temp_file_extra_buffers?  H3 to H5 need it.
my $has_buffers = $node->safe_psql('postgres',
	"SELECT count(*) FROM pg_settings WHERE name = 'temp_file_extra_buffers'"
);

# One case: [setup, [[label or undef if untimed, sql, description], ...]]
sub one
{
	my ($setup, $label, $sql, $desc) = @_;
	return [ $setup, [ [ $label, $sql, $desc ] ] ];
}

sub lagleads
{
	my ($tag, $pairs, $step, $n, $pad) = @_;
	my $sum = join(' + ',
		map { my $k = $_ * $step; "lag(i, $k) OVER w + lead(i, $k) OVER w" }
		  (1 .. $pairs));
	my $out = $pad ? "sum(f)::text || ':' || max(length(pad))" : 'sum(f)';
	return "SELECT /*$tag*/ $out FROM (SELECT pad, $sum AS f FROM rw "
	  . "WHERE i <= $n WINDOW w AS (ORDER BY i)) s;";
}

# Cases are named by area: W window frames, L lag and lead, C held cursor
# moves, F FETCH loops, T large tuples, A hash aggregation, H hash join,
# R CTE read by a merge join, M merge join, S sorts and other controls.
my @cases = (
	one($wm64, 'W1',
		win('W1',
			'max(g) OVER (ORDER BY g ROWS BETWEEN 2000 PRECEDING AND CURRENT ROW)',
			4000),
		'window max, 2000 PRECEDING, 4k rows, 64kB'),
	one($wm64, 'W2',
		win('W2',
			'max(g) OVER (ORDER BY g ROWS BETWEEN CURRENT ROW AND 2000 FOLLOWING)',
			4000),
		'window max, 2000 FOLLOWING, 4k rows, 64kB'),
	one($wm64, 'W3',
		win('W3',
			'sum(g) OVER (ORDER BY g ROWS BETWEEN 8000 PRECEDING AND CURRENT ROW)',
			16000),
		'window sum, 8000 PRECEDING, 16k rows, 64kB'),
	one($wm64, 'W4',
		win('W4',
			'max(g) OVER (ORDER BY g ROWS BETWEEN 4000 PRECEDING AND CURRENT ROW)',
			40000),
		'window max, 4000 PRECEDING, 40k rows, 64kB'),
	one($wm64,
		'W5',
		'SELECT /*W5*/ sum(f) FROM (SELECT lag(i, abs(hashint4(i)) % 5000) '
		  . 'OVER (ORDER BY i) AS f FROM rw) s;',
		'lag by a random 0..4999, 200k rows, 64kB'),

	one($wm64,
		'L1',
		"SELECT /*L1*/ sum(f) FROM (SELECT lag(g, 1000) OVER w + lead(g, 1000) OVER w AS f FROM generate_series(1, 4000) g WINDOW w AS (ORDER BY g)) s;",
		'lag(1000) + lead(1000), 4k rows, 64kB'),
	one($wm64, 'L2',
		"SELECT /*L2*/ sum(f) FROM (SELECT "
		  . join(' + ',
			map { "lag(g, $_) OVER w + lead(g, $_) OVER w" }
			  (250, 500, 750, 1000, 1250, 1500, 1750, 2000))
		  . " AS f FROM generate_series(1, 20000) g WINDOW w AS (ORDER BY g)) s;",
		'8 lag/lead pairs, 250..2000 apart, 20k rows, 64kB'),
	one($wm64, 'L3',
		winw('L3', 'lead(i, 10000) OVER (ORDER BY i)'),
		'lead(10000), 200k x 100B, 64kB'),
	one($wm64, 'L4',
		winw('L4', 'lag(i, 10000) OVER (ORDER BY i)'),
		'lag(10000), 200k x 100B, 64kB'),
	one($wm64, 'L5',
		lagleads('L5', 100, 150, 60000, 0),
		'100 lag/lead pairs, 150..15000 apart, 60k rows, 64kB'),
	one($wm64, 'L6',
		lagleads('L6', 140, 150, 60000, 1),
		'140 lag/lead pairs, 150..21000 apart, 60k x 100B, 64kB'),
	one($wm64,
		'L7',
		"SELECT /*L7*/ sum(f)::text || ':' || max(length(pad)) FROM (SELECT pad, "
		  . 'lag(i, 500) OVER w + lead(i, 500) OVER w AS f FROM rw '
		  . 'WINDOW w AS (PARTITION BY i / 2000 ORDER BY i)) s;',
		'lag/lead(500), 100 partitions of 2000 x 100B, 64kB'),
	one($wm64,
		'L8',
		"SELECT /*L8*/ sum(f)::text || ':' || max(length(pad)) FROM (SELECT pad, "
		  . 'lead(i, 10000) OVER (ORDER BY i) AS f FROM rw LIMIT 20000) s;',
		'lead(10000) under LIMIT 20000, 200k x 100B, 64kB'),

	[
		held(60, 1000000, '4MB'),
		[
			[
				'C1',
				'FETCH ABSOLUTE 900000 FROM hc /*C1*/;',
				'held cursor 1M x 60B, FETCH ABSOLUTE 900000'
			],
			[
				'C2',
				'FETCH RELATIVE -200000 FROM hc /*C2*/;',
				'held cursor, FETCH RELATIVE -200000'
			],
			[
				'C3',
				'MOVE FORWARD ALL IN hc /*C3*/;',
				'held cursor, MOVE FORWARD ALL'
			],
			[
				'C4',
				'FETCH FIRST FROM hc /*C4*/;',
				'held cursor, FETCH FIRST'
			]
		]
	],
	one(held(100, 200000, '64kB'),
		'C5',
		"DO \$\$ /*C5*/ DECLARE c refcursor := 'hc'; r record; BEGIN "
		  . 'FOR p IN 1..2000 LOOP MOVE ABSOLUTE (p * 97) FROM c; '
		  . 'FOR j IN 1..50 LOOP FETCH PRIOR FROM c INTO r; FETCH NEXT FROM c INTO r; '
		  . 'END LOOP; END LOOP; END $$;',
		'held cursor 200k x 100B, 50 PRIOR/NEXT pairs at 2000 places, 64kB'),

	[
		held(100, 200000, '64kB'),
		[
			[ undef, 'MOVE ABSOLUTE 0 IN hc;' ],
			[
				'F1',
				loop('F1', 'NEXT'),
				'FETCH NEXT loop, 200k x 100B, 64kB (control)'
			]
		]
	],
	[
		held(100, 200000, '64kB'),
		[
			[ undef, 'MOVE LAST IN hc;' ],
			[
				'F2',
				loop('F2', 'PRIOR'),
				'FETCH PRIOR loop, 200k x 100B, 64kB'
			]
		]
	],
	[
		held(20000, 5000, '64kB'),
		[
			[ undef, 'MOVE ABSOLUTE 0 IN hc;' ],
			[ 'F3', loop('F3', 'NEXT'), 'FETCH NEXT loop, 5k x 20KB, 64kB' ]
		]
	],
	[
		held(20000, 5000, '64kB'),
		[
			[ undef, 'MOVE LAST IN hc;' ],
			[
				'F4', loop('F4', 'PRIOR'),
				'FETCH PRIOR loop, 5k x 20KB, 64kB'
			]
		]
	],

	one($wm4, 'T1',
		mat('T1', 160, 120000),
		'CTE of 5kB tuples, 120k rows, 4MB'),
	one($wm4, 'T2',
		mat('T2', 640, 30000), 'CTE of 20kB tuples, 30k rows, 4MB'),
	one($wm4, 'T3',
		mat('T3', 2048, 10000),
		'CTE of 64kB tuples, 10k rows, 4MB'),

	one($hagg,
		'A1',
		'SELECT /*A1*/ count(*) FROM (SELECT k, count(*) FROM hg GROUP BY k) s;',
		'hash aggregate spill, int key, 4M rows, 4MB'),
	one($hagg,
		'A2',
		'SELECT /*A2*/ count(*) FROM (SELECT v, max(k) FROM hg GROUP BY v) s;',
		'hash aggregate spill, text key, 4M rows, 4MB'),

	one($hj,
		'H1',
		'SELECT /*H1*/ count(*), sum(length(b.pad)) FROM rw a JOIN rw b USING (i);',
		'hash join 200k x 200k, 1MB (control)'),
	one($hj,
		'H2',
		'SELECT /*H2*/ count(*), sum(length(a.p) + length(b.p)) FROM '
		  . '(SELECT i, repeat(md5(i::text), 400) AS p FROM generate_series(1, 5000) i OFFSET 0) a '
		  . 'JOIN (SELECT i, repeat(md5(i::text), 400) AS p FROM generate_series(1, 5000) i OFFSET 0) b USING (i);',
		'hash join 5k x 5k of 12.8kB rows, 1MB'),
	(   $has_buffers
		? map {
			my ($tag, $n) = @$_;
			one("$hj SET temp_file_extra_buffers = $n;",
				$tag,
				"SELECT /*$tag*/ count(*), sum(length(b.pad)) FROM rw a JOIN rw b USING (i);",
				"hash join 200k x 200k, 1MB, temp_file_extra_buffers = $n")
		} ([ 'H3', 1 ], [ 'H4', 16 ], [ 'H5', 256 ])
		: ()),

	(   map {
			my ($tag, $n) = @$_;
			one($mj,
				$tag,
				"WITH x AS MATERIALIZED (SELECT i / $n AS k, pad FROM rw ORDER BY 1) "
				  . "SELECT /*$tag*/ count(*), sum(length(b.pad)) FROM x a JOIN x b USING (k);",
				"CTE self merge join, groups of $n, 200k x 100B, 64kB")
		} ([ 'R1', 20 ], [ 'R2', 200 ])),
	one($mj,
		'M1',
		'SELECT /*M1*/ count(*), sum(length(b.pad)) FROM mg a JOIN mg b USING (k) '
		  . 'WHERE a.k < 20;',
		'merge join, inner groups of 1000 x 100B spilled, 64kB'),

	one($wm64,
		'S1',
		'SELECT /*S1*/ count(*) FROM (SELECT pad FROM rw ORDER BY pad OFFSET 0) s;',
		'sort 200k x 100B, 64kB (control)'),
	one($wm4,
		'S2',
		'SELECT /*S2*/ count(*) FROM (SELECT * FROM hg ORDER BY v OFFSET 0) s;',
		'sort 4M rows, 4MB (control)'),
	one($wm64, 'S3',
		winw('S3', 'lead(i, 1) OVER (ORDER BY i)'),
		'lead(1), 200k x 100B, 64kB (control)'),
	one($wm64, 'S4',
		winw('S4', 'lead(i, 100) OVER (ORDER BY i)'),
		'lead(100), 200k x 100B, 64kB (control)'),
	one($wm64, 'S5',
		'SELECT /*S5*/ count(*) FROM generate_series(1, 10000000) g;',
		'function scan of 10M ints, one pointer, 64kB (control)'),
	one("SET work_mem = '256MB';",
		'S6',
		'WITH x AS MATERIALIZED (SELECT g FROM generate_series(1, 30000000) g) '
		  . 'SELECT /*S6*/ count(*) FROM x;',
		'CTE of 30M ints written once, 256MB'),);

sub median
{
	my @v = sort { $a <=> $b } @_;
	return $v[ int(@v / 2) ] if @v % 2;
	return ($v[ @v / 2 - 1 ] + $v[ @v / 2 ]) / 2;
}

my @rows;
foreach my $case (@cases)
{
	my ($setup, $steps) = @$case;
	my $script =
	  "$setup\nSELECT pg_stat_statements_reset() IS NOT NULL;\n\\timing on\n";
	for my $i (0 .. $runs)
	{
		foreach my $step (@$steps)
		{
			my ($label, $sql) = @$step;
			my $tag = defined $label && $i > 0 ? $label : '-';
			$script .= "\\echo \@\@$tag\n$sql\n";
		}
	}
	$script .=
		"\\timing off\n\\echo \@\@stats\n"
	  . "SELECT query || '|' || calls || '|' || temp_blks_read || '|' "
	  . "|| temp_blks_written FROM pg_stat_statements "
	  . "WHERE query LIKE '%/*%' AND query NOT LIKE '%pg_stat_statements%';\n"
	  . "CLOSE ALL;\n";

	my ($stdout, $stderr);
	$node->psql(
		'postgres', $script,
		stdout => \$stdout,
		stderr => \$stderr,
		on_error_die => 1);

	my (%times, %vals, %stats);
	my $cur = '';
	foreach my $ln (split /\n/, $stdout)
	{
		if ($ln =~ /^\@\@(.*)$/)
		{
			$cur = $1;
			next;
		}
		if ($ln =~ /^Time: ([0-9.]+) ms/)
		{
			push @{ $times{$cur} }, $1 if $cur ne '-' && $cur ne 'stats';
			next;
		}
		if ($cur eq 'stats' && $ln =~ /\/\*(\w+)\*\/.*\|(\d+)\|(\d+)\|(\d+)$/)
		{
			# averaged over all calls, the warm-up included
			$stats{$1} = [ int($3 / $2), int($4 / $2) ];
		}
		elsif ($cur ne '-' && $cur ne 'stats' && $cur ne '' && $ln =~ /\S/)
		{
			$vals{$cur}{$ln} = 1;
		}
	}
	my @notices =
	  sort keys %{ { map { $_ => 1 } ($stderr =~ /NOTICE:  (rows \d+)/g) } };

	foreach my $step (@$steps)
	{
		my ($label, $sql, $desc) = @$step;
		next unless defined $label;
		my @t = sort { $a <=> $b } @{ $times{$label} };
		my $st = $stats{$label} // [ '-', '-' ];
		my $digest = substr(
			md5_hex(
				join("\n", (sort keys %{ $vals{$label} // {} }), @notices)),
			0, 8);
		push @rows,
		  [
			$label,
			sprintf('%.1f', median(@t)),
			sprintf('%.1f', $t[0]),
			sprintf('%.1f', $t[-1]),
			$st->[0], $st->[1], $digest, $desc
		  ];
		ok(1, sprintf("%s %.1f ms", $label, median(@t)));
	}
}

my $file = SpillResult::write_table(
	'bench', $node,
	[
		'case', 'median_ms', 'min_ms', 'max_ms',
		'temp_read', 'temp_written', 'result', 'description'
	],
	\@rows,
	[ [ 'runs', $runs ] ]);
note("results in $file");

$node->stop;
done_testing();
