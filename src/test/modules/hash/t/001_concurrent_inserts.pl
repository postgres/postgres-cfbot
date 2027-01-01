# Copyright (c) 2026, PostgreSQL Global Development Group

# Concurrent hash index inserts defer their tuple count when they find the
# metapage locked.  Check that such inserts replay correctly on a standby,
# that the index still splits as it grows, and that VACUUM can recount it.

use strict;
use warnings FATAL => 'all';

use PostgreSQL::Test::Utils;
use PostgreSQL::Test::Cluster;
use Test::More;

my $primary = PostgreSQL::Test::Cluster->new('primary');
$primary->init(allows_streaming => 1);
# A --connect client below can start its next backend before its last one
# has exited, so allow more than the 10 connections allows_streaming sets
$primary->append_conf(
	'postgresql.conf', q{
autovacuum = off
max_connections = 30
});
$primary->start;
$primary->safe_psql('postgres', 'CREATE EXTENSION pageinspect');

$primary->backup('bkp');
my $standby = PostgreSQL::Test::Cluster->new('standby');
$standby->init_from_backup($primary, 'bkp', has_streaming => 1);
$standby->start;

$primary->safe_psql(
	'postgres', q{
CREATE TABLE hash_conc (v int4);
CREATE INDEX hash_conc_idx ON hash_conc USING hash (v);
});

my $meta = q{SELECT ntuples, maxbucket
	FROM hash_metapage_info(get_raw_page('hash_conc_idx', 0))};
my (undef, $maxbucket0) = split /\|/, $primary->safe_psql('postgres', $meta);

# Long sessions, and short ones that exit with tuples pending
$primary->pgbench(
	'--no-vacuum --client=8 --jobs=8 --transactions=2000',
	0,
	[qr{actually processed}],
	[qr{^$}],
	'concurrent inserts',
	{
		'hash_conc_long' => q{
\set v random(1, 1000000000)
INSERT INTO hash_conc VALUES (:v);
INSERT INTO hash_conc VALUES (:v + 1);
}
	});
$primary->pgbench(
	'--no-vacuum --client=8 --jobs=8 --transactions=200 --connect',
	0,
	[qr{actually processed}],
	[qr{^$}],
	'concurrent short sessions',
	{
		'hash_conc_short' => q{
\set v random(1, 1000000000)
INSERT INTO hash_conc VALUES (:v);
}
	});

my $nrows = $primary->safe_psql('postgres', 'SELECT count(*) FROM hash_conc');
is($nrows, 8 * 2000 * 2 + 8 * 200, 'all rows inserted');

my ($ntuples, $maxbucket) =
  split /\|/, $primary->safe_psql('postgres', $meta);
cmp_ok($maxbucket, '>', $maxbucket0, 'index split');
cmp_ok($ntuples, '<=', $nrows, 'tuple count not too high');
# Relcache entries can disappear between statements, not just at exit,
# so the per-entry batch cap gives no lower bound for this workload.

$primary->wait_for_replay_catchup($standby);

is($standby->safe_psql('postgres', $meta),
	"$ntuples|$maxbucket", 'standby metapage matches primary');

my $probe = q{
SET enable_seqscan = off;
SET enable_bitmapscan = off;
SELECT count(*) FROM hash_conc h
  WHERE (SELECT count(*) FROM hash_conc i WHERE i.v = h.v) =
        (SELECT count(*) FROM hash_conc s WHERE s.v + 0 = h.v)
  AND h.v % 97 = 0};
my $expected = $primary->safe_psql('postgres',
	'SELECT count(*) FROM hash_conc WHERE v % 97 = 0');
is($primary->safe_psql('postgres', $probe),
	$expected, 'index probes match heap on primary');
is($standby->safe_psql('postgres', $probe),
	$expected, 'index probes match heap on standby');

# Keep the writer idle while a second session vacuums a dead index entry.
# The two pending entries are already visible to the bulk-delete scan.
$primary->safe_psql(
	'postgres', q{
CREATE EXTENSION injection_points;
CREATE TABLE hash_vac (v int);
CREATE INDEX hash_vac_idx ON hash_vac USING hash (v);
INSERT INTO hash_vac VALUES (0);
});
my $writer = $primary->background_psql('postgres');
$writer->query_safe(q{
SELECT injection_points_attach('hash-insert-defer-count', 'notice');
INSERT INTO hash_vac VALUES (1), (2);
SELECT injection_points_detach('hash-insert-defer-count');
});
my $vac_meta = q{SELECT ntuples
	FROM hash_metapage_info(get_raw_page('hash_vac_idx', 0))};
is($primary->safe_psql('postgres', $vac_meta), 1, 'writer left two tuples pending');
$primary->safe_psql('postgres', 'DELETE FROM hash_vac WHERE v = 0');
$primary->safe_psql('postgres', 'VACUUM hash_vac');
my $vac_counts = qq{$vac_meta;
	SELECT reltuples FROM pg_class WHERE oid = 'hash_vac_idx'::regclass};
is($primary->safe_psql('postgres', $vac_counts), "2\n2",
	'VACUUM counts the visible entries in the metapage and catalog');

$writer->query_safe('INSERT INTO hash_vac VALUES (3)');
$writer->quit;
my $flushed = $primary->safe_psql('postgres', $vac_meta);
cmp_ok($flushed, '>=', 3, 'count includes the new insert');
cmp_ok($flushed, '<=', 5, 'flush adds at most the two already recounted entries');
$primary->safe_psql('postgres', 'DELETE FROM hash_vac WHERE v IN (1, 2)');
$primary->safe_psql('postgres', 'VACUUM hash_vac');
is($primary->safe_psql('postgres', $vac_counts), "1\n1",
	'quiet bulk delete restores the count');
is($primary->safe_psql('postgres', q{
SET enable_seqscan = off;
SELECT (SELECT count(*) FROM hash_vac WHERE v = 2),
       (SELECT count(*) FROM hash_vac WHERE v = 3)}),
	'0|1', 'index probes agree with the deletion');

done_testing();
