# Copyright (c) 2026, PostgreSQL Global Development Group

# Test that a REPEATABLE READ snapshot on a hot standby, taken before rows
# are deleted on the primary, is canceled when the primary then rewrites the
# table or builds an index on it, rather than reading the table with those
# rows missing.  Also test that standby snapshots that cannot see the removed
# rows are left alone.

use strict;
use warnings FATAL => 'all';
use PostgreSQL::Test::Cluster;
use PostgreSQL::Test::Utils;
use Test::More;

my $node_primary = PostgreSQL::Test::Cluster->new('primary');
$node_primary->init(allows_streaming => 1);
$node_primary->append_conf(
	'postgresql.conf', qq[
# The test must control when pruning WAL is generated.
autovacuum = off
max_standby_streaming_delay = 50ms
hot_standby_feedback = off
wal_receiver_status_interval = 1s
]);
$node_primary->start;

$node_primary->backup('my_backup');
my $node_standby = PostgreSQL::Test::Cluster->new('standby');
$node_standby->init_from_backup($node_primary, 'my_backup',
	has_streaming => 1);
$node_standby->start;

my $psql_standby =
  $node_standby->background_psql('postgres', on_error_stop => 0);
my $sect;

$node_primary->safe_psql('postgres', 'CREATE TABLE burn (x int)');

# Create table $t with $rows rows in key order and a primary key on n, then
# vacuum, so that dead catalog rows from the setup are gone before the
# standby snapshot is taken.
sub create_table
{
	my ($t, $rows) = @_;

	$node_primary->safe_psql(
		'postgres', qq[
		CREATE TABLE $t AS SELECT g AS n FROM generate_series(1, $rows) g;
		ALTER TABLE $t ADD PRIMARY KEY (n);
		]);
	$node_primary->safe_psql('postgres', 'VACUUM (ANALYZE)');
	$node_primary->wait_for_replay_catchup($node_standby);
}

sub confl_snapshot
{
	return $node_standby->safe_psql('postgres',
		"SELECT confl_snapshot FROM pg_stat_database_conflicts WHERE datname = 'postgres'"
	);
}

# Take a REPEATABLE READ snapshot on the standby without reading any user
# table.
sub begin_standby_snapshot
{
	$psql_standby->query_safe(
		'BEGIN ISOLATION LEVEL REPEATABLE READ; SELECT 1;');
}

# Run each statement on the primary in its own transaction, then wait for
# the standby to replay them.
sub on_primary
{
	$node_primary->safe_psql('postgres', $_) foreach @_;
	$node_primary->wait_for_replay_catchup($node_standby);
}

# The standby session must have been terminated by a snapshot conflict.
sub check_canceled
{
	my ($log_offset, $confl_before) = @_;

	$node_standby->wait_for_log(
		qr/User query might have needed to see row versions that must be removed/,
		$log_offset);
	ok( $node_standby->poll_query_until(
			'postgres',
			"SELECT confl_snapshot > $confl_before FROM pg_stat_database_conflicts WHERE datname = 'postgres'"
		),
		"$sect: standby snapshot canceled");
	$psql_standby->reconnect_and_clear();
}

# The standby session must still be there, read $expected from $query, and
# no snapshot conflict may have been counted.
sub check_not_canceled
{
	my ($query, $expected, $confl_before) = @_;

	is($psql_standby->query_safe($query),
		$expected, "$sect: standby snapshot reads all its rows");
	$psql_standby->query_safe('COMMIT');
	is(confl_snapshot(), $confl_before, "$sect: no snapshot conflict");
}


## Rewrites and index builds that leave out rows a standby snapshot needs,
## or freeze rows it must not see.  Most tables hold 1000 rows in key order:
## rows 1 to 10 are on the first page, rows 991 to 1000 on the last.
## CLUSTER reads the old heap through the primary key unless
## enable_indexscan is off, which makes it sort.
my @cases = (
	[ 't1', 1000, 'DELETE FROM t1 WHERE n <= 10', 'VACUUM FULL t1' ],
	[ 't2', 1000, 'DELETE FROM t2 WHERE n <= 10', 'REPACK t2' ],
	[ 't3', 1000, 'DELETE FROM t3 WHERE n <= 10', 'CLUSTER t3 USING t3_pkey' ],
	[ 't4', 1000, 'DELETE FROM t4 WHERE n > 990', 'CLUSTER t4 USING t4_pkey' ],
	[
		't5', 1000, 'DELETE FROM t5 WHERE n <= 10',
		'SET enable_indexscan = off; CLUSTER t5 USING t5_pkey'
	],
	[ 't6', 1000, 'DELETE FROM t6 WHERE n <= 10', 'CREATE INDEX t6_n ON t6 (n)' ],
	[ 't7', 1000, 'DELETE FROM t7 WHERE n <= 10', 'REINDEX TABLE t7' ],
	# An index scan marks the index entries of the deleted rows killed, and
	# CLUSTER's own index scan must not skip them.  The single heap page has
	# enough free space that neither scan prunes it.
	[
		't8', 100,
		'DELETE FROM t8 WHERE n <= 10',
		'SET enable_seqscan = off; SET enable_bitmapscan = off; SELECT count(*) FROM t8 WHERE n <= 10',
		'SET enable_sort = off; CLUSTER t8 USING t8_pkey'
	],
	# Rows inserted after the standby snapshot are frozen by the rewrite.
	[
		't9', 1000,
		'INSERT INTO t9 SELECT g FROM generate_series(1001, 1010) g',
		'VACUUM FULL t9'
	],);

foreach my $case (@cases)
{
	my ($t, $rows, @stmts) = @$case;

	$sect = "$t: " . join('; ', @stmts);
	create_table($t, $rows);
	my $confl_before = confl_snapshot();
	my $log_offset = -s $node_standby->logfile;

	begin_standby_snapshot();
	on_primary(@stmts);
	check_canceled($log_offset, $confl_before);
}


## Standby snapshots that must not be canceled.

# Taken after the rewrite was replayed.
$sect = 'snapshot taken after VACUUM FULL';
create_table('n1', 1000);
on_primary('DELETE FROM n1 WHERE n <= 10', 'VACUUM FULL n1');
my $confl_before = confl_snapshot();
begin_standby_snapshot();
check_not_canceled('SELECT count(*) FROM n1', '990', $confl_before);

# An index build that leaves nothing out logs no conflict, even when
# transactions committed after the standby snapshot was taken.
$sect = 'CREATE INDEX without dead rows';
create_table('n2', 1000);
$confl_before = confl_snapshot();
begin_standby_snapshot();
on_primary('INSERT INTO burn VALUES (1)', 'INSERT INTO burn VALUES (2)',
	'CREATE INDEX n2_n ON n2 (n)');
check_not_canceled(
	'SET enable_seqscan = off; SET enable_bitmapscan = off; SELECT count(*) FROM n2 WHERE n > 0',
	'1000',
	$confl_before);
$psql_standby->query_safe('RESET ALL');

# Rewrites only conflict with snapshots that could see a removed row or not
# yet see a frozen one, even when transactions committed after the standby
# snapshot was taken.  Here the rows were deleted before it.
foreach my $cmd ('VACUUM FULL n3', 'CLUSTER n4 USING n4_pkey')
{
	my ($t) = $cmd =~ /(n\d)/;

	$sect = "$cmd of rows deleted before the snapshot";
	create_table($t, 1000);
	on_primary("DELETE FROM $t WHERE n <= 10");
	$confl_before = confl_snapshot();
	begin_standby_snapshot();
	on_primary('INSERT INTO burn VALUES (1)', 'INSERT INTO burn VALUES (2)',
		$cmd);
	check_not_canceled("SELECT count(*) FROM $t", '990', $confl_before);
}

# With hot_standby_feedback on, the primary keeps the rows the standby
# snapshot needs, so a rewrite leaves none of them out.
$sect = 'VACUUM FULL with hot_standby_feedback';
create_table('n5', 1000);
$node_standby->append_conf('postgresql.conf', 'hot_standby_feedback = on');
$node_standby->reload;
$confl_before = confl_snapshot();
begin_standby_snapshot();
$node_primary->poll_query_until('postgres',
	'SELECT backend_xmin IS NOT NULL FROM pg_stat_replication')
  or die "timed out waiting for the standby's xmin";
on_primary('DELETE FROM n5 WHERE n <= 10', 'VACUUM FULL n5');
check_not_canceled('SELECT count(*) FROM n5', '1000', $confl_before);
$node_standby->append_conf('postgresql.conf', 'hot_standby_feedback = off');
$node_standby->reload;

$psql_standby->quit;
done_testing();
