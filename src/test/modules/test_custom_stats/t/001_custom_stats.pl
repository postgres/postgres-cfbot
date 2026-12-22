# Copyright (c) 2025-2026, PostgreSQL Global Development Group

# Test custom pgstats functionality
#
# This script includes tests for both variable and fixed-sized custom
# pgstats:
# - Creation, updates, and reporting.
# - Persistence across restarts.
# - Loss after crash recovery.
# - Resets for fixed-sized stats.
# - Custom hash tables for variable-sized stats

use strict;
use warnings FATAL => 'all';

use PostgreSQL::Test::Cluster;
use PostgreSQL::Test::Utils;
use Test::More;
use File::Copy;

my $result;
my $node = PostgreSQL::Test::Cluster->new('main');
$node->init;
$node->append_conf('postgresql.conf',
	"shared_preload_libraries = 'test_custom_var_stats, test_custom_fixed_stats'"
);
$node->start;

$node->safe_psql('postgres', q(CREATE EXTENSION test_custom_var_stats));
$node->safe_psql('postgres', q(CREATE EXTENSION test_custom_fixed_stats));

# Verify custom stats kinds appear in pg_stat_kind_info.
$result = $node->safe_psql(
	'postgres',
	q(SELECT id, name, builtin, fixed_amount, accessed_across_databases,
	         write_to_file, own_hash, flush_in_transaction
	    FROM pg_stat_kind_info
	    WHERE name LIKE 'test_custom%' ORDER BY id));
is( $result,
	qq{25|test_custom_var_stats|f|f|t|t|f|t
26|test_custom_fixed_stats|f|t|f|t|f|t},
	"custom stats kinds visible in pg_stat_kind_info");

my @var_stats_kinds = (
	{
		name => 'test_custom_var_stats_own_hash',
		own_hash => 't',
	},
	{
		name => 'test_custom_var_stats',
		own_hash => 'f',
	});

# Initialize, to adjust later.
$node->append_conf('postgresql.conf',
	"test_custom_var_stats.kind = 'test_custom_var_stats'");

# Test variable-sized stats with both dshash configurations.
foreach my $stats_kind (@var_stats_kinds)
{
	my $kind_name = $stats_kind->{name};
	my $own_hash = $stats_kind->{own_hash};

	# Restart with the appropriate setting.
	$node->adjust_conf('postgresql.conf', 'test_custom_var_stats.kind',
		"'$kind_name'");
	$node->restart;

	$result = $node->safe_psql('postgres',
		"SELECT own_hash FROM pg_stat_kind_info WHERE name = '$kind_name'");
	is($result, $own_hash, "dedicated hash reported for $kind_name");

	# Create entries for variable-sized stats.
	$node->safe_psql('postgres',
		q(select test_custom_stats_var_create('entry1', 'Test entry 1')));
	$node->safe_psql('postgres',
		q(select test_custom_stats_var_create('entry2', 'Test entry 2')));
	$node->safe_psql('postgres',
		q(select test_custom_stats_var_create('entry3', 'Test entry 3')));
	$node->safe_psql('postgres',
		q(select test_custom_stats_var_create('entry4', 'Test entry 4')));

	# Update counters: entry1=2, entry2=3, entry3=2, entry4=3
	$node->safe_psql(
		'postgres',
		q(select test_custom_stats_var_update(name)
		  from (values ('entry1', 2), ('entry2', 3),
		               ('entry3', 2), ('entry4', 3)) as stats(name, n),
		       generate_series(1, n);
		  select pg_stat_force_next_flush()));

	# Test data reports.
	$result = $node->safe_psql('postgres',
		q(select * from test_custom_stats_var_report('entry1')));
	is( $result,
		"entry1|2|0|Test entry 1",
		"variable-sized stats of entry1 for $kind_name");

	$result = $node->safe_psql('postgres',
		q(select * from test_custom_stats_var_report('entry2')));
	is( $result,
		"entry2|3|0|Test entry 2",
		"variable-sized stats of entry2 for $kind_name");

	$result = $node->safe_psql('postgres',
		q(select * from test_custom_stats_var_report('entry3')));
	is( $result,
		"entry3|2|0|Test entry 3",
		"variable-sized stats of entry3 for $kind_name");

	$result = $node->safe_psql('postgres',
		q(select * from test_custom_stats_var_report('entry4')));
	is( $result,
		"entry4|3|0|Test entry 4",
		"variable-sized stats of entry4 for $kind_name");

	# Test drop of variable-sized stats via pgstat_drop_entry().
	$node->safe_psql('postgres',
		q(select * from test_custom_stats_var_drop('entry3')));
	$result = $node->safe_psql('postgres',
		q(select * from test_custom_stats_var_report('entry3')));
	is($result, "", "entry3 not found after drop for $kind_name");

	# In the shared hash case, keep a relation stats entry of a different kind
	# around to exercise filtering by kind before the callback is called.
	if ($own_hash eq 'f')
	{
		$node->safe_psql(
			'postgres',
			q(CREATE TABLE test_custom_stats_shared_hash_rel(a int);
			  INSERT INTO test_custom_stats_shared_hash_rel VALUES (1);
			  SELECT pg_stat_force_next_flush()));
		$result = $node->safe_psql(
			'postgres',
			q(SELECT n_tup_ins FROM pg_stat_user_tables
			  WHERE relname = 'test_custom_stats_shared_hash_rel'));
		is($result, "1",
			"relation stats entry exists in shared hash for $kind_name");
	}

	# Test drop of variable-sized stats via pgstat_drop_matching_entries().
	$node->safe_psql('postgres',
		q(select * from test_custom_stats_var_drop_matching('entry4')));
	$result = $node->safe_psql('postgres',
		q(select * from test_custom_stats_var_report('entry4')));
	is($result, "", "entry4 not found after drop for $kind_name");
	if ($own_hash eq 'f')
	{
		# The relation stats entry should survive the custom stats drop.
		$result = $node->safe_psql(
			'postgres',
			q(SELECT n_tup_ins FROM pg_stat_user_tables
			  WHERE relname = 'test_custom_stats_shared_hash_rel'));
		is($result, "1",
			"relation stats entry remains after custom stats drop for $kind_name"
		);
	}

	# Test persistence across clean restart.
	$node->stop();
	$node->start();

	$result = $node->safe_psql('postgres',
		q(select * from test_custom_stats_var_report('entry1')));
	is( $result,
		"entry1|2|0|Test entry 1",
		"variable-sized stats of entry1 persist after clean restart for $kind_name"
	);

	$result = $node->safe_psql('postgres',
		q(select * from test_custom_stats_var_report('entry2')));
	is( $result,
		"entry2|3|0|Test entry 2",
		"variable-sized stats of entry2 persist after clean restart for $kind_name"
	);

	# Test reset of variable-sized stats.
	$node->safe_psql('postgres', q(select test_custom_stats_var_reset()));
	$result = $node->safe_psql('postgres',
		q(select * from test_custom_stats_var_report('entry1')));
	is( $result,
		"entry1|0|0|Test entry 1",
		"variable-sized stats of entry1 reset for $kind_name");

	$result = $node->safe_psql('postgres',
		q(select * from test_custom_stats_var_report('entry2')));
	is( $result,
		"entry2|0|0|Test entry 2",
		"variable-sized stats of entry2 reset for $kind_name");

	# Test loss after crash recovery.
	$node->stop('immediate');
	$node->start;

	$result = $node->safe_psql('postgres',
		q(select * from test_custom_stats_var_report('entry1')));
	is($result, "",
		"variable-sized stats of entry1 lost after crash recovery for $kind_name"
	);
	$result = $node->safe_psql('postgres',
		q(select * from test_custom_stats_var_report('entry2')));
	is($result, "",
		"variable-sized stats of entry2 lost after crash recovery for $kind_name"
	);

	# Test drop of all variable-sized stats.  The entry is created in the
	# same session as the drop so that it is freed immediately.  The
	# relation stats are flushed before the drop so that they are visible
	# to the check done after it.
	$node->safe_psql(
		'postgres',
		q(create table if not exists test_drop_all (a int);
		  insert into test_drop_all values (1);
		  select pg_stat_force_next_flush();));
	$node->safe_psql(
		'postgres',
		q(select test_custom_stats_var_create('entry5', 'Test entry 5');
		  select test_custom_stats_var_drop_all();));
	$result = $node->safe_psql('postgres',
		qq(select entry_count from pg_stat_kind_info where name = '$kind_name')
	);
	is($result, "0", "no entries after drop for $kind_name");
	$result = $node->safe_psql(
		'postgres',
		q(select n_tup_ins from pg_stat_user_tables
		  where relname = 'test_drop_all'));
	is($result, "1", "relation stats remain after drop for $kind_name");
}

# Each flush within a transaction adds only what is pending since the
# previous one.
$node->safe_psql('postgres',
	q(select test_custom_stats_var_create('xact_entry', 'Test xact entry')));
$result = $node->safe_psql(
	'postgres', q(
	SET stats_fetch_consistency TO none;
	BEGIN;
	select from test_custom_stats_var_update('xact_entry');
	select from pg_stat_force_next_flush();
	select from test_custom_stats_var_update('xact_entry');
	select from pg_stat_force_next_flush();
	select calls from test_custom_stats_var_report('xact_entry');
	select from test_custom_stats_var_update('xact_entry');
	COMMIT;
	select calls from test_custom_stats_var_report('xact_entry');));
is($result, "2\n3",
	"in-transaction flushes do not double-count pending stats");
$node->safe_psql('postgres',
	q(select * from test_custom_stats_var_drop('xact_entry')));

# Transactional counters stay deferred until the transaction boundary.
$node->safe_psql('postgres',
	q(select test_custom_stats_var_create('txn_entry', 'Test txn entry')));

my $txn_bg = $node->background_psql('postgres');
$txn_bg->query_safe('BEGIN');
$txn_bg->query_safe(q(select test_custom_stats_var_update('txn_entry')));
$txn_bg->query_safe(q(select test_custom_stats_var_update_txn('txn_entry')));
$txn_bg->query_safe(q(select pg_stat_force_next_flush()));

$result = $node->safe_psql('postgres',
	q(select calls, calls_txn
	  from test_custom_stats_var_report('txn_entry')));
is($result, "1|0",
	"transactional counter deferred at an in-transaction flush");

$txn_bg->query_safe('COMMIT');

# After commit the deferred counter is flushed too.  Check this while the
# session is still connected, as its exit would flush all pending stats.
$node->poll_query_until('postgres',
	q(select calls_txn = 1
	  from test_custom_stats_var_report('txn_entry')))
  or die "timed out waiting for transactional counter to be flushed";
$result = $node->safe_psql('postgres',
	q(select calls, calls_txn
	  from test_custom_stats_var_report('txn_entry')));
is($result, "1|1",
	"transactional counter flushed at the transaction boundary");
$txn_bg->quit;
$node->safe_psql('postgres',
	q(select test_custom_stats_var_drop('txn_entry')));

# fixed-sized stats are updated 3 times, so the report below should match.
$node->safe_psql('postgres', q(select test_custom_stats_fixed_update()));
$node->safe_psql('postgres', q(select test_custom_stats_fixed_update()));
$node->safe_psql('postgres', q(select test_custom_stats_fixed_update()));

$result = $node->safe_psql('postgres',
	q(select numcalls from test_custom_stats_fixed_report()));
is($result, "3", "report for fixed-sized stats");

# Test persistence of fixed-sized stats across clean restart.
$node->stop();
$node->start();

$result = $node->safe_psql('postgres',
	q(select numcalls from test_custom_stats_fixed_report()));
is($result, "3", "fixed-sized stats persist after clean restart");

# Test fixed-sized stats after crash recovery.
$node->stop('immediate');
$node->start;

# Crash recovery sets the reset timestamp.
$result = $node->safe_psql('postgres',
	q(select numcalls from test_custom_stats_fixed_report() where stats_reset is not null)
);
is($result, "0", "fixed-sized stats are reset after crash recovery");

# Test reset of fixed-sized stats.
$node->safe_psql('postgres', q(select test_custom_stats_fixed_update()));
$node->safe_psql('postgres', q(select test_custom_stats_fixed_update()));
$node->safe_psql('postgres', q(select test_custom_stats_fixed_update()));

$result = $node->safe_psql('postgres',
	q(select numcalls from test_custom_stats_fixed_report()));
is($result, "3", "report of fixed-sized before manual reset");

$node->safe_psql('postgres', q(select test_custom_stats_fixed_reset()));

$result = $node->safe_psql('postgres',
	q(select numcalls from test_custom_stats_fixed_report() where stats_reset is not null)
);
is($result, "0", "report of fixed-sized after manual reset");

# A FATAL error inside a flush callback within a transaction must not trip the
# exit callbacks, nor lead to that callback being called again.  For the
# variable-numbered kind, an exit callback updates the entry being flushed when
# the error is raised, and the possibly half-merged pending stats are
# discarded.
$node->safe_psql('postgres',
	q(select test_custom_stats_var_create('fatal_entry', 'Test fatal entry')));
foreach my $case (
	[
		'flush_pending_cb',
		q(select test_custom_stats_var_fatal_in_flush('fatal_entry'))
	],
	[ 'flush_static_cb', q(select test_custom_stats_fixed_fatal_in_flush()) ])
{
	my ($cb, $sql) = @$case;
	my ($pid, $stderr);
	my $log_offset = -s $node->logfile;

	# log_disconnections logs the exit only after the exit callbacks ran.
	$node->psql(
		'postgres',
		"BEGIN; select pg_backend_pid(); $sql; select pg_stat_force_next_flush();",
		connstr => $node->connstr('postgres')
		  . " options='-c log_disconnections=on'",
		stdout => \$pid,
		stderr => \$stderr);
	like($stderr, qr/simulated FATAL inside $cb/, "FATAL raised inside $cb");

	$pid = (split /\n/, $pid)[0];
	$node->wait_for_log(
		qr/\[$pid\] .*disconnection:|\(PID $pid\) was terminated by signal/,
		$log_offset);
	ok( !$node->log_contains(
			qr/TRAP:|terminated by signal|$cb called again after FATAL/,
			$log_offset),
		"no crash or repeated call after FATAL inside $cb");
}
$result = $node->safe_psql('postgres',
	q(select calls from test_custom_stats_var_report('fatal_entry')));
is($result, "0",
	"pending stats discarded after FATAL inside flush_pending_cb");

# Same for a FATAL error inside a flush started by an exit callback, before
# another exit callback updates the entry being flushed.
{
	my $pid;
	my $log_offset = -s $node->logfile;

	$node->psql(
		'postgres',
		"select pg_backend_pid(); "
		  . "select test_custom_stats_var_fatal_in_flush('fatal_exit_entry', true);",
		connstr => $node->connstr('postgres')
		  . " options='-c log_disconnections=on'",
		stdout => \$pid);
	$pid = (split /\n/, $pid)[0];
	$node->wait_for_log(
		qr/\[$pid\] .*disconnection:|\(PID $pid\) was terminated by signal/,
		$log_offset);
	ok( $node->log_contains(
			qr/simulated FATAL inside flush_pending_cb/, $log_offset),
		"FATAL raised inside a flush started at exit");
	ok( !$node->log_contains(
			qr/TRAP:|terminated by signal|flush_pending_cb called again after FATAL/,
			$log_offset),
		"no crash or repeated call after FATAL inside a flush started at exit");
}

# Same for a FATAL error inside a flush callback during the flush done at
# shutdown in single-user mode.  The first statement normally makes the flush
# after the second one wait, so that it happens at shutdown.
SKIP:
{
	skip 'single-user mode is not supported by this platform', 2
	  if $windows_os;

	$node->stop;
	my ($stdout, $stderr);
	my $queries = "SELECT count(*) FROM pg_class;\n"
	  . "SELECT test_custom_stats_fixed_fatal_in_flush();\n";
	IPC::Run::run(
		[ 'postgres', '--single', '-D' => $node->data_dir, 'postgres' ],
		'<' => \$queries,
		'>' => \$stdout,
		'2>' => \$stderr);
	like(
		$stderr,
		qr/simulated FATAL inside flush_static_cb/,
		"FATAL raised inside flush_static_cb in single-user mode");
	unlike(
		$stderr,
		qr/TRAP:|flush_static_cb called again after FATAL/,
		"no crash or repeated call after FATAL in single-user mode");
	$node->start;
}

# A kind that does not set flush_in_transaction keeps all its pending stats
# until the transaction boundary, even when a flush is forced within the
# transaction.
$node->adjust_conf('postgresql.conf', 'test_custom_var_stats.kind',
	"'test_custom_var_stats_xact_boundary'");
$node->restart;

$result = $node->safe_psql('postgres',
	q(select flush_in_transaction from pg_stat_kind_info
	  where name = 'test_custom_var_stats_xact_boundary'));
is($result, 'f', "flush_in_transaction reported as false");

$node->safe_psql('postgres',
	q(select test_custom_stats_var_create('boundary_entry', 'Test boundary entry')));

my $bg = $node->background_psql('postgres');
$bg->query_safe('BEGIN');
$bg->query_safe(q(select test_custom_stats_var_update('boundary_entry')));
$bg->query_safe(q(select pg_stat_force_next_flush()));
$bg->query_safe(q(select test_custom_stats_var_update('boundary_entry')));
$bg->query_safe(q(select pg_stat_force_next_flush()));

$result = $node->safe_psql('postgres',
	q(select calls, calls_txn
	  from test_custom_stats_var_report('boundary_entry')));
is($result, "0|0",
	"in-transaction flush skips a kind without flush_in_transaction");

$bg->query_safe('COMMIT');

# Check while the session is still connected, as its exit would flush all
# pending stats.
$node->poll_query_until('postgres',
	q(select calls = 2 from test_custom_stats_var_report('boundary_entry')))
  or die "timed out waiting for boundary-only stats to be flushed";
$result = $node->safe_psql('postgres',
	q(select calls, calls_txn
	  from test_custom_stats_var_report('boundary_entry')));
is($result, "2|0",
	"kind without flush_in_transaction is flushed once at the transaction boundary"
);
$bg->quit;

# Test completed successfully
done_testing();
