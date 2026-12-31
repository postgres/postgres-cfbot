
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

# Cancel a concurrent detach, leaving the partition pending detach.  An open
# transaction that has read the parent makes the detach wait, and
# statement_timeout then cancels it.
sub cancel_detach
{
	my ($db, $parent, $partition) = @_;

	my $blocker = $node->background_psql($db);
	$blocker->query_safe('BEGIN');
	$blocker->query_safe("SELECT count(*) FROM $parent");

	my ($ret, $stdout, $stderr) = $node->psql(
		$db, qq{
SET statement_timeout = '500ms';
ALTER TABLE $parent DETACH PARTITION $partition CONCURRENTLY;
});
	like(
		$stderr,
		qr/canceling statement due to statement timeout/,
		"concurrent detach of $partition is canceled");
	$blocker->query_safe('COMMIT');
	$blocker->quit;

	is( $node->safe_psql(
			$db,
			qq{SELECT inhdetachpending FROM pg_inherits
			  WHERE inhrelid = '$partition'::regclass}),
		't',
		"$partition is pending detach");
}

cancel_detach('src', 'orders', 'orders_2025');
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

# Triggers cloned from the parent are dropped by DETACH PARTITION ... FINALIZE,
# so they are not dumped for a partition pending detach, even when their
# tgenabled flag differs from the parent's.  Triggers created on the
# partition itself are kept, with their state.  Test a pending partition that
# has a cloned trigger, and one whose own partition has it.
my %trigger_cases = (
	flat => {
		setup => q{
CREATE TABLE tp (a int) PARTITION BY RANGE (a);
CREATE TABLE tp_1 PARTITION OF tp FOR VALUES FROM (0) TO (10);
CREATE TABLE tp_2 PARTITION OF tp FOR VALUES FROM (10) TO (20);
CREATE TRIGGER t BEFORE INSERT ON tp FOR EACH ROW EXECUTE FUNCTION f();
CREATE TRIGGER own AFTER INSERT ON tp_1 FOR EACH ROW EXECUTE FUNCTION f();
ALTER TABLE tp_1 DISABLE TRIGGER t;
ALTER TABLE tp_1 ENABLE ALWAYS TRIGGER own;
ALTER TABLE tp_2 ENABLE REPLICA TRIGGER t;
},
		parent => 'tp',
		partition => 'tp_1',
		expected => 'tp|t|O,tp_1|own|A,tp_2|t|R',
	},
	sub => {
		setup => q{
CREATE TABLE tq (a int) PARTITION BY RANGE (a);
CREATE TABLE tq_1 PARTITION OF tq FOR VALUES FROM (0) TO (10)
	PARTITION BY RANGE (a);
CREATE TABLE tq_1a PARTITION OF tq_1 FOR VALUES FROM (0) TO (5);
CREATE TABLE tq_1b PARTITION OF tq_1 FOR VALUES FROM (5) TO (10);
CREATE TRIGGER t BEFORE INSERT ON tq FOR EACH ROW EXECUTE FUNCTION f();
CREATE TRIGGER own AFTER INSERT ON tq_1a FOR EACH ROW EXECUTE FUNCTION f();
ALTER TABLE tq_1a DISABLE TRIGGER t;
ALTER TABLE tq_1a ENABLE REPLICA TRIGGER own;
},
		parent => 'tq',
		partition => 'tq_1',
		expected => 'tq|t|O,tq_1a|own|R',
	},
);

foreach my $name (sort keys %trigger_cases)
{
	my $case = $trigger_cases{$name};
	my ($src, $dst) = ("trg_${name}_src", "trg_${name}_dst");
	my $dump = "$PostgreSQL::Test::Utils::tmp_check/trg_$name.sql";

	$node->safe_psql('postgres', "CREATE DATABASE $src");
	$node->safe_psql('postgres', "CREATE DATABASE $dst");
	$node->safe_psql(
		$src, q{
CREATE FUNCTION f() RETURNS trigger LANGUAGE plpgsql
	AS $$BEGIN RETURN NEW; END$$;
});
	$node->safe_psql($src, $case->{setup});
	cancel_detach($src, $case->{parent}, $case->{partition});

	$node->command_ok(
		[
			'pg_dump', '--binary-upgrade',
			'--file' => "$dump.bu",
			$node->connstr($src)
		],
		"pg_dump --binary-upgrade, trigger case $name");
	$node->command_ok([ 'pg_dump', '--file' => $dump, $node->connstr($src) ],
		"pg_dump, trigger case $name");
	$node->command_ok(
		[
			'psql', '--no-psqlrc', '--quiet',
			'--set' => 'ON_ERROR_STOP=1',
			'--file' => $dump,
			$node->connstr($dst)
		],
		"restore, trigger case $name");
	is( $node->safe_psql(
			$dst,
			q{SELECT string_agg(tgrelid::regclass::text || '|' || tgname || '|' ||
					tgenabled::text, ',' ORDER BY tgrelid::regclass::text, tgname)
			  FROM pg_trigger WHERE NOT tgisinternal}),
		$case->{expected},
		"restored triggers match those left by FINALIZE, trigger case $name");
}

done_testing();
