
# Copyright (c) 2026, PostgreSQL Global Development Group

# A partition whose DETACH PARTITION ... CONCURRENTLY was interrupted is
# "pending detach": queries on the parent already ignore it.  Check that
# pg_dump does not attach it again.

use strict;
use warnings FATAL => 'all';

use PostgreSQL::Test::Cluster;
use PostgreSQL::Test::Utils;
use Test::More;

my $node = PostgreSQL::Test::Cluster->new('main');
$node->init;
$node->start;

$node->safe_psql('postgres', 'CREATE DATABASE src');
$node->safe_psql(
	'src', q{
CREATE TABLE ref (id int PRIMARY KEY);
INSERT INTO ref VALUES (1);
CREATE TABLE orders (id int, created date, amount numeric NOT NULL,
	r int REFERENCES ref, CHECK (amount >= 0), PRIMARY KEY (id, created))
	PARTITION BY RANGE (created);
CREATE INDEX ON orders (amount);
CREATE TABLE orders_2025 PARTITION OF orders
	FOR VALUES FROM ('2025-01-01') TO ('2026-01-01');
CREATE TABLE orders_2026 PARTITION OF orders
	FOR VALUES FROM ('2026-01-01') TO ('2027-01-01');
INSERT INTO orders
	SELECT g, date '2025-07-01' + (g % 2) * 365, g, 1
	FROM generate_series(1, 100) g;
});

# An open transaction that has read the parent makes the concurrent detach
# wait; statement_timeout then cancels it and leaves the partition pending.
my $blocker = $node->background_psql('src');
$blocker->query_safe('BEGIN');
$blocker->query_safe('SELECT count(*) FROM orders');

my ($ret, $stdout, $stderr) = $node->psql(
	'src', q{
SET statement_timeout = '500ms';
ALTER TABLE orders DETACH PARTITION orders_2025 CONCURRENTLY;
});
like($stderr, qr/canceling statement due to statement timeout/,
	'concurrent detach is canceled');
$blocker->query_safe('COMMIT');
$blocker->quit;

is( $node->safe_psql(
		'src',
		q{SELECT inhdetachpending FROM pg_inherits
		  WHERE inhrelid = 'orders_2025'::regclass}),
	't',
	'partition is pending detach');
is($node->safe_psql('src', 'SELECT count(*) FROM orders'),
	'50', 'parent ignores the partition pending detach');

# Plain dump and the dump that pg_upgrade uses
foreach my $mode ('plain', 'binary-upgrade')
{
	my @opts = $mode eq 'plain' ? () : ('--binary-upgrade');
	my $dump = "$PostgreSQL::Test::Utils::tmp_check/pending_$mode.sql";

	$node->command_ok(
		[ 'pg_dump', @opts, '--file' => $dump, $node->connstr('src') ],
		"pg_dump $mode");
	my $sql = slurp_file($dump);

	unlike(
		$sql,
		qr/ATTACH PARTITION public\.orders_2025/,
		"$mode dump does not attach the partition pending detach");
	like(
		$sql,
		qr/ATTACH PARTITION public\.orders_2026/,
		"$mode dump still attaches the other partition");
	like(
		$sql,
		qr/ALTER TABLE ONLY public\.orders_2025\s+ADD CONSTRAINT orders_r_fkey FOREIGN KEY/,
		"$mode dump keeps the foreign key of the detached table");
}

# Restore must give the same rows as the source
$node->safe_psql('postgres', 'CREATE DATABASE dst');
$node->command_ok(
	[
		'pg_dump',
		'--file' => "$PostgreSQL::Test::Utils::tmp_check/pending_plain.sql",
		$node->connstr('src')
	],
	'dump for restore');
$node->command_ok(
	[
		'psql', '--no-psqlrc', '--quiet',
		'--set' => 'ON_ERROR_STOP=1',
		'--file' => "$PostgreSQL::Test::Utils::tmp_check/pending_plain.sql",
		$node->connstr('dst')
	],
	'restore');
is($node->safe_psql('dst', 'SELECT count(*) FROM orders'),
	'50', 'restored parent has the same rows as the source');
is( $node->safe_psql(
		'dst',
		q{SELECT count(*) FROM pg_inherits WHERE inhrelid = 'orders_2025'::regclass}),
	'0',
	'restored table is not a partition');
is($node->safe_psql('dst', 'SELECT count(*) FROM orders_2025'),
	'50', 'restored table keeps its rows');

done_testing();
