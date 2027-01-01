
# Copyright (c) 2021-2026, PostgreSQL Global Development Group

# Test replay of tablespace/database creation/drop

use strict;
use warnings FATAL => 'all';

use PostgreSQL::Test::Cluster;
use PostgreSQL::Test::Utils;
use Test::More;
use Time::HiRes qw(usleep);

sub test_tablespace
{
	my ($strategy) = @_;

	my $node_primary = PostgreSQL::Test::Cluster->new("primary1_$strategy");
	$node_primary->init(allows_streaming => 1);
	$node_primary->start;
	$node_primary->psql(
		'postgres',
		qq[
			SET allow_in_place_tablespaces=on;
			CREATE TABLESPACE dropme_ts1 LOCATION '';
			CREATE TABLESPACE dropme_ts2 LOCATION '';
			CREATE TABLESPACE source_ts  LOCATION '';
			CREATE TABLESPACE target_ts  LOCATION '';
			CREATE DATABASE template_db IS_TEMPLATE = true;
			CREATE DATABASE source_db;
			SELECT pg_create_physical_replication_slot('slot', true);
		]);
	$node_primary->safe_psql('template_db',
		'CREATE TABLE tt AS SELECT 1 AS a');
	$node_primary->safe_psql('source_db', 'CREATE TABLE tt AS SELECT 1 AS a');
	my $backup_name = 'my_backup';
	$node_primary->backup($backup_name);

	my $node_standby = PostgreSQL::Test::Cluster->new("standby2_$strategy");
	$node_standby->init_from_backup($node_primary, $backup_name,
		has_streaming => 1);
	$node_standby->append_conf('postgresql.conf',
		"allow_in_place_tablespaces = on");
	$node_standby->append_conf('postgresql.conf', "primary_slot_name = slot");
	$node_standby->start;

	# Make sure the connection is made
	$node_primary->wait_for_catchup($node_standby, 'write');

	# Do immediate shutdown just after a sequence of CREATE DATABASE / DROP
	# DATABASE / DROP TABLESPACE. This causes CREATE DATABASE WAL records
	# to be applied to already-removed directories.
	my $query = q[
		CREATE DATABASE dropme_db1 WITH TABLESPACE dropme_ts1 STRATEGY=<STRATEGY>;
		CREATE TABLE t (a int) TABLESPACE dropme_ts2;
		CREATE DATABASE dropme_db2 WITH TABLESPACE dropme_ts2 STRATEGY=<STRATEGY>;
		CREATE DATABASE moveme_db TABLESPACE source_ts STRATEGY=<STRATEGY>;
		ALTER DATABASE moveme_db SET TABLESPACE target_ts;
		CREATE DATABASE newdb TEMPLATE template_db STRATEGY=<STRATEGY>;
		CREATE DATABASE newdb2 TEMPLATE template_db STRATEGY=<STRATEGY>;
		CREATE DATABASE movetwice_db TEMPLATE template_db STRATEGY=<STRATEGY>;
		ALTER DATABASE movetwice_db SET TABLESPACE dropme_ts1;
		\c movetwice_db
		INSERT INTO tt VALUES (2);
		\c postgres
		ALTER DATABASE movetwice_db SET TABLESPACE target_ts;
		ALTER DATABASE template_db IS_TEMPLATE = false;
		DROP DATABASE dropme_db1;
		DROP TABLE t;
		DROP DATABASE dropme_db2; DROP TABLESPACE dropme_ts2;
		DROP TABLESPACE source_ts;
		DROP DATABASE template_db;
	];
	$query =~ s/<STRATEGY>/$strategy/g;

	$node_primary->safe_psql('postgres', $query);

	# Copy a database, and change the source afterwards.  Replay of the
	# second copy writes the change to disk in the standby.
	$node_primary->safe_psql('postgres',
		"CREATE DATABASE copy_db1 TEMPLATE source_db STRATEGY=$strategy");
	$node_primary->safe_psql('source_db', 'INSERT INTO tt VALUES (2)');
	$node_primary->safe_psql('postgres',
		"CREATE DATABASE copy_db2 TEMPLATE source_db STRATEGY=$strategy");
	$node_primary->wait_for_catchup($node_standby, 'replay');

	# show "create missing directory" log message
	$node_standby->safe_psql('postgres',
		"ALTER SYSTEM SET log_min_messages TO debug1;");
	$node_standby->stop('immediate');
	# Should restart ignoring directory creation error.
	is($node_standby->start(fail_ok => 1),
		1, "standby node started for $strategy");

	# The databases that were not dropped must have survived the replay.
	$node_standby->poll_query_until('postgres', 'SELECT 1', '1');
	is($node_standby->safe_psql('newdb', 'SELECT a FROM tt'),
		'1', "copied database is intact for $strategy");
	is($node_standby->safe_psql('moveme_db', 'SELECT 1'),
		'1', "moved database is intact for $strategy");
	is($node_standby->safe_psql('newdb2', 'SELECT a FROM tt'),
		'1', "second copy of a template is intact for $strategy");
	is($node_standby->safe_psql('movetwice_db', 'SELECT count(*) FROM tt'),
		'2', "database moved twice is intact for $strategy");
	is($node_standby->safe_psql('copy_db1', 'SELECT count(*) FROM tt'),
		'1', "copied database has no later changes for $strategy");
	$node_standby->stop('immediate');
}

test_tablespace("FILE_COPY");
test_tablespace("WAL_LOG");

# Ensure that a missing tablespace directory during create database
# replay immediately causes panic if the standby has already reached
# consistent state (archive recovery is in progress).  This is
# effective only for CREATE DATABASE WITH STRATEGY=FILE_COPY.

my $node_primary = PostgreSQL::Test::Cluster->new('primary2');
$node_primary->init(allows_streaming => 1);
$node_primary->start;

# Create tablespace
$node_primary->safe_psql(
	'postgres', q[
		SET allow_in_place_tablespaces=on;
		CREATE TABLESPACE ts1 LOCATION ''
			]);
$node_primary->safe_psql('postgres',
	"CREATE DATABASE db1 WITH TABLESPACE ts1 STRATEGY=FILE_COPY");

# Take backup
my $backup_name = 'my_backup';
$node_primary->backup($backup_name);
my $node_standby = PostgreSQL::Test::Cluster->new('standby3');
$node_standby->init_from_backup($node_primary, $backup_name,
	has_streaming => 1);
$node_standby->append_conf('postgresql.conf',
	"allow_in_place_tablespaces = on");

# A leftover of an interrupted database copy is removed at startup.
my $tmpdir = $node_standby->data_dir . '/base/pgsql_tmp_dbcopy_99999';
mkdir($tmpdir) or die "could not create directory $tmpdir: $!";
append_to_file("$tmpdir/1", '');
$node_standby->start;
ok(!-e $tmpdir, 'leftover of a database copy is removed');

# Make sure standby reached consistency and starts accepting connections
$node_standby->poll_query_until('postgres', 'SELECT 1', '1');

# Remove standby tablespace directory so it will be missing when
# replay resumes.
my $tspoid = $node_standby->safe_psql('postgres',
	"SELECT oid FROM pg_tablespace WHERE spcname = 'ts1';");
my $tspdir = $node_standby->data_dir . "/pg_tblspc/$tspoid";
File::Path::rmtree($tspdir);

my $logstart = -s $node_standby->logfile;

# Create a database in the tablespace and a table in default tablespace
$node_primary->safe_psql(
	'postgres',
	q[
		CREATE TABLE should_not_replay_insertion(a int);
		CREATE DATABASE db2 WITH TABLESPACE ts1 STRATEGY=FILE_COPY;
		INSERT INTO should_not_replay_insertion VALUES (1);
	]);

# Standby should fail and should not silently skip replaying the wal
# In this test, PANIC turns into WARNING by allow_in_place_tablespaces.
# Check the log messages instead of confirming standby failure.
my $max_attempts = $PostgreSQL::Test::Utils::timeout_default * 10;
while ($max_attempts-- >= 0)
{
	last
	  if (
		$node_standby->log_contains(
			qr!WARNING: ( [A-Z0-9]+:)? creating missing directory: pg_tblspc/!,
			$logstart));
	usleep(100_000);
}
ok($max_attempts > 0, "invalid directory creation is detected");

# Ensure that a standby can restart if it crashes between the replay of
# XLOG_TBLSPC_DROP and the commit record of DROP TABLESPACE.  This needs a
# tablespace outside the data directory, as the check for leftover
# directories in pg_tblspc is only a warning with in-place tablespaces.

my $tempdir = PostgreSQL::Test::Utils::tempdir_short;
mkdir("$tempdir/ts_primary");

$node_primary = PostgreSQL::Test::Cluster->new('primary3');
$node_primary->init(allows_streaming => 1);
$node_primary->start;
$node_primary->safe_psql('postgres',
	"CREATE TABLESPACE ts1 LOCATION '$tempdir/ts_primary'");
$tspoid = $node_primary->safe_psql('postgres',
	"SELECT oid FROM pg_tablespace WHERE spcname = 'ts1'");
$node_primary->backup($backup_name,
	backup_options =>
	  ["--tablespace-mapping=$tempdir/ts_primary=$tempdir/ts_backup"]);

$node_standby = PostgreSQL::Test::Cluster->new('standby4');
$node_standby->init_from_backup(
	$node_primary, $backup_name,
	has_streaming => 1,
	tablespace_map => { $tspoid => "$tempdir/ts_standby" });

# Find the record to stop at.
my $start_lsn = $node_primary->lsn('insert');
$node_primary->safe_psql(
	'postgres', q[
		CREATE DATABASE db1 WITH TABLESPACE ts1;
		DROP DATABASE db1;
		DROP TABLESPACE ts1;
	]);
my ($stdout, $stderr) = run_command(
	[
		'pg_waldump',
		'--path' => $node_primary->data_dir . '/pg_wal',
		'--rmgr' => 'Tablespace',
		'--start' => $start_lsn,
		'--end' => $node_primary->lsn('flush'),
	]);
$stdout =~ /lsn: ([0-9A-F]+\/[0-9A-F]+), .*desc: DROP /
  or die "could not find the XLOG_TBLSPC_DROP record";

# Replay up to this record, and crash.
$node_standby->append_conf(
	'postgresql.conf', qq[
recovery_target_lsn = '$1'
recovery_target_action = 'pause'
]);
$node_standby->start;
$node_standby->poll_query_until('postgres',
	"SELECT pg_get_wal_replay_pause_state() = 'paused'");
$node_standby->stop('immediate');

$node_standby->append_conf('postgresql.conf', "recovery_target_lsn = ''");
is($node_standby->start(fail_ok => 1),
	1, "standby node started after crash in DROP TABLESPACE");

done_testing();
