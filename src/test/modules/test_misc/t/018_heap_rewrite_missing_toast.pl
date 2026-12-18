# Copyright (c) 2026, PostgreSQL Global Development Group
#
# Heap rewrites (CLUSTER, VACUUM FULL, REPACK) and index builds must cope
# with RECENTLY_DEAD tuples whose TOAST data has already been removed.
#
# A transaction in another database holds back the xmin of the rewriting
# backend, but not the removal horizon of this database.  The main table and
# its TOAST table are vacuumed separately, with a same-database snapshot that
# is released in between, so that the dead tuple survives the first VACUUM
# and its TOAST chunks are removed by the second.
#
# Holding a transaction open in another database requires a second
# connection to a different database, which isolation tests cannot do.

use strict;
use warnings FATAL => 'all';

use PostgreSQL::Test::Cluster;
use PostgreSQL::Test::Utils;
use Test::More;

my $node = PostgreSQL::Test::Cluster->new('main');
$node->init;
$node->append_conf('postgresql.conf', 'autovacuum = off');
$node->start;

$node->safe_psql('postgres', 'CREATE DATABASE other_db');

# Holds back the xmin of backends in "postgres", but not its removal horizon.
my $holder = $node->background_psql('other_db');

# Holds the removal horizon of "postgres" back temporarily, so that the first
# VACUUM keeps the dead tuple.
my $snapshot = $node->background_psql('postgres');

# Table with TOAST data in column "data", which is stored out of line.
my $create_table = q{
	DROP TABLE IF EXISTS t;
	CREATE TABLE t (id int PRIMARY KEY, data text)
		WITH (autovacuum_enabled = off, toast.autovacuum_enabled = off);
	ALTER TABLE t ALTER COLUMN data SET STORAGE EXTERNAL;
	INSERT INTO t VALUES (1, repeat('x', 2500)), (2, repeat('y', 2500));
};

# Same, but the only TOAST data is in a dropped column.
my $create_table_dropped = q{
	DROP TABLE IF EXISTS t;
	CREATE TABLE t (id int PRIMARY KEY, data text)
		WITH (autovacuum_enabled = off, toast.autovacuum_enabled = off);
	ALTER TABLE t ALTER COLUMN data SET STORAGE EXTERNAL;
	INSERT INTO t VALUES (1, repeat('x', 2500)), (2, repeat('y', 2500));
	ALTER TABLE t DROP COLUMN data;
	CREATE INDEX t_row_idx ON t ((t IS NOT NULL), id);
};

my $select_rows = q{SELECT id, length(data), left(data, 1) FROM t ORDER BY id};
my $select_ids = q{SELECT id FROM t ORDER BY id};

# Run $dml, leaving a RECENTLY_DEAD tuple of "t" without its TOAST data, run
# $op on it and check that the rows are intact.
sub run_scenario
{
	my ($name, $create, $dml, $op, $select, $expected) = @_;

	$node->safe_psql('postgres', $create);
	my $toastrel = $node->safe_psql('postgres',
		q{SELECT reltoastrelid::regclass FROM pg_class WHERE oid = 't'::regclass}
	);

	$holder->query_safe('BEGIN; SELECT pg_current_xact_id();');
	$snapshot->query_safe('BEGIN ISOLATION LEVEL REPEATABLE READ; SELECT 1;');

	$node->safe_psql('postgres', $dml);
	$node->safe_psql('postgres', 'VACUUM (PROCESS_TOAST false) t');
	$snapshot->query_safe('COMMIT;');
	$node->safe_psql('postgres', "VACUUM $toastrel");

	my ($ret, $stdout, $stderr) = $node->psql('postgres', $op);
	is($ret, 0, "$name: succeeds");
	unlike($stderr, qr/missing chunk number/, "$name: no missing chunk error");

	is($node->safe_psql('postgres', $select), $expected, "$name: rows");

	$holder->query_safe('COMMIT;');
}

# The operations are run while the dead tuples are being scanned, or sorted
# without an index, which fetches the TOAST data of RECENTLY_DEAD tuples when
# evaluating expressions.
my %ops = (
	cluster => 'CLUSTER t USING t_pkey',
	cluster_sort =>
	  'SET enable_indexscan = off; CLUSTER t USING t_pkey',
	vacuum_full => 'VACUUM FULL t',
	repack => 'REPACK t',
	create_index => 'CREATE INDEX t_data_idx ON t (data)',
	create_index_wholerow => 'CREATE INDEX t_row_idx ON t ((t IS NOT NULL))',);

# Deleted tuple.
foreach my $op (sort keys %ops)
{
	run_scenario("delete, $op", $create_table,
		'DELETE FROM t WHERE id = 1',
		$ops{$op}, $select_rows, '2|2500|y');
}

# Updated tuple: a live successor of a RECENTLY_DEAD tuple has to be kept
# even if the TOAST data of the old version is gone.
foreach my $op (qw(vacuum_full repack))
{
	run_scenario(
		"update, $op", $create_table,
		q{UPDATE t SET data = repeat('z', 2500) WHERE id = 1},
		$ops{$op}, $select_rows, "1|2500|z\n2|2500|y");
}

# Two updates: a chain of RECENTLY_DEAD tuples.
foreach my $op (qw(vacuum_full repack cluster_sort))
{
	run_scenario(
		"update twice, $op", $create_table,
		q{UPDATE t SET data = repeat('z', 2500) WHERE id = 1;
		  UPDATE t SET data = repeat('w', 2500) WHERE id = 1;},
		$ops{$op}, $select_rows, "1|2500|w\n2|2500|y");
}

# TOAST data only in a dropped column: sorting on a whole-row expression
# and indexing it must not fetch the data of the dropped column.
run_scenario(
	'dropped column, cluster_sort', $create_table_dropped,
	'DELETE FROM t WHERE id = 1',
	'SET enable_indexscan = off; CLUSTER t USING t_row_idx',
	$select_ids, '2');
run_scenario(
	'dropped column, create_index_wholerow', $create_table_dropped,
	'DELETE FROM t WHERE id = 1',
	'CREATE INDEX t_row2_idx ON t ((t IS NOT NULL))',
	$select_ids, '2');

$holder->quit;
$snapshot->quit;
$node->stop;

done_testing();
