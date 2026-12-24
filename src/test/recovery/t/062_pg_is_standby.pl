# Copyright (c) 2026, PostgreSQL Global Development Group

# Tests for pg_is_standby()
use strict;
use warnings FATAL => 'all';
use PostgreSQL::Test::Cluster;
use PostgreSQL::Test::Utils;
use Test::More;

my $backup_name = 'my_backup';

# A normal primary.  pg_is_standby() reports false, even while the WAL
# replayed after a crash would leave the server in recovery.
my $node_primary = PostgreSQL::Test::Cluster->new('primary');
$node_primary->init(has_archiving => 1, allows_streaming => 1);
$node_primary->start;
is( $node_primary->safe_psql(
		'postgres', 'SELECT pg_is_in_recovery(), pg_is_standby()'),
	'f|f',
	'pg_is_standby() is false on a normal primary');

is($node_primary->safe_psql('postgres', 'SELECT pg_get_recovery_flags()'),
	'{}', 'no recovery flags are reported on a normal primary');

$node_primary->backup($backup_name);

# A standby started with a standby signal file.
my $node_standby = PostgreSQL::Test::Cluster->new('standby');
$node_standby->init_from_backup(
	$node_primary, $backup_name,
	has_streaming => 1,
	has_restoring => 1);
$node_standby->append_conf('postgresql.conf',
	"wal_retrieve_retry_interval = '100ms'");
$node_standby->start;
$node_standby->poll_query_until('postgres', 'SELECT pg_is_in_recovery()')
  or die "standby never reached consistency";

is( $node_standby->safe_psql(
		'postgres', 'SELECT pg_is_in_recovery(), pg_is_standby()'),
	't|t',
	'pg_is_standby() is true on a standby');

is( $node_standby->safe_psql('postgres', 'SELECT pg_get_recovery_flags()'),
	'{STANDBY_MODE_REQUESTED}',
	'pg_get_recovery_flags() reports the standby flag on a standby');

# After promotion pg_is_in_recovery() becomes false, but the server was
# started as a standby, so pg_is_standby() keeps reporting true.
$node_standby->promote;
ok( $node_standby->poll_query_until(
		'postgres', 'SELECT pg_is_in_recovery()', 'f'),
	'standby promoted');

is( $node_standby->safe_psql(
		'postgres', 'SELECT pg_is_in_recovery(), pg_is_standby()'),
	'f|t',
	'pg_is_standby() stays true after promotion');

is( $node_standby->safe_psql('postgres', 'SELECT pg_get_recovery_flags()'),
	'{PROMOTE_IS_TRIGGERED,STANDBY_MODE_REQUESTED}',
	'both flags are reported after promotion');

$node_standby->stop;

# An instance performing archive recovery from a recovery signal file is
# still in recovery, but it is not a standby.
my $node_pitr = PostgreSQL::Test::Cluster->new('pitr');
$node_pitr->init_from_backup(
	$node_primary, $backup_name,
	has_restoring => 1,
	standby => 0);
my $target_lsn =
  $node_primary->safe_psql('postgres', 'SELECT pg_current_wal_lsn()');
$node_primary->safe_psql('postgres', 'SELECT pg_switch_wal()');
$node_pitr->append_conf('postgresql.conf',
	"recovery_target_lsn = '$target_lsn'");
$node_pitr->append_conf('postgresql.conf',
	"recovery_target_action = 'pause'");
$node_pitr->start;
ok($node_pitr->poll_query_until('postgres', 'SELECT pg_is_in_recovery()'),
	'archive recovery reached a queryable state');

is( $node_pitr->safe_psql(
		'postgres', 'SELECT pg_is_in_recovery(), pg_is_standby()'),
	't|f',
	'pg_is_standby() is false in archive recovery');

is($node_pitr->safe_psql('postgres', 'SELECT pg_get_recovery_flags()'),
	'{}', 'no flags are reported in archive recovery');

$node_pitr->stop;

done_testing();
