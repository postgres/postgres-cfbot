# Copyright (c) 2026, PostgreSQL Global Development Group
#
# Validate that VACUUM logs explain why dead tuples could not be removed.

use strict;
use warnings FATAL => 'all';

use PostgreSQL::Test::Cluster;
use PostgreSQL::Test::Utils;
use Test::More;

# Set up a cluster
my $node = PostgreSQL::Test::Cluster->new('main');
$node->init(allows_streaming => 'logical');
$node->append_conf('postgresql.conf', q[
max_prepared_transactions = 1
]);
$node->start;


#
# Active statement
#
my $active_table = 'blocker_active';
$node->safe_psql('postgres', qq[
CREATE TABLE $active_table(id int);
INSERT INTO $active_table VALUES (0);
]);

my $blocker = $node->background_psql('postgres');
my $blocker_pid = $blocker->query_safe('SELECT pg_backend_pid();');
chomp($blocker_pid);

$blocker->query_until(qr//, qq[
BEGIN;
SELECT * FROM $active_table, pg_sleep(60);
]);

$node->poll_query_until('postgres', qq[
SELECT backend_xmin IS NOT NULL
FROM pg_stat_activity
WHERE pid = $blocker_pid;
]);

$node->safe_psql('postgres', "DELETE FROM $active_table;");

my $stderr;
$node->psql('postgres', "VACUUM (VERBOSE) $active_table;", stderr => \$stderr);
like(
	$stderr,
	qr/removable cutoff was held back by: transaction holding snapshot \(pid = $blocker_pid\)/,
	'VACUUM VERBOSE reported the snapshot holder as oldest xmin blocker');

# Cleanup
$node->safe_psql('postgres', qq[
SELECT pg_terminate_backend($blocker_pid);
DROP TABLE $active_table;
]);
$blocker->{run}->finish;


#
# Prefer xid owner over xmin match
#
my $prefer_table = 'blocker_prefer_xid_owner';
$node->safe_psql('postgres', qq[
CREATE TABLE $prefer_table(id int);
INSERT INTO $prefer_table VALUES (0);
]);

my $xid_owner = $node->background_psql('postgres');
my $xid_owner_pid = $xid_owner->query_safe('SELECT pg_backend_pid();');
chomp($xid_owner_pid);

$xid_owner->query_safe(qq[
BEGIN;
SELECT pg_current_xact_id();
]);

my $owner_xid = $node->safe_psql('postgres', qq[
SELECT backend_xid
FROM pg_stat_activity
WHERE pid = $xid_owner_pid;
]);
chomp($owner_xid);

my $xmin_holder = $node->background_psql('postgres');
my $xmin_holder_pid = $xmin_holder->query_safe('SELECT pg_backend_pid();');
chomp($xmin_holder_pid);

# Start a long-running query that will take a snapshot after xid_owner begins
$xmin_holder->query_until(qr//, qq[
BEGIN;
SELECT * FROM $prefer_table, pg_sleep(60);
]);

# Ensure xmin_holder's xmin is held back by xid_owner
$node->poll_query_until('postgres', qq[
SELECT backend_xmin = '$owner_xid'::xid
FROM pg_stat_activity
WHERE pid = $xmin_holder_pid;
]);

$node->safe_psql('postgres', "DELETE FROM $prefer_table;");

$node->psql('postgres', "VACUUM (VERBOSE) $prefer_table;", stderr => \$stderr);
like(
	$stderr,
	qr/removable cutoff was held back by: transaction \(pid = $xid_owner_pid\)/,
	'VACUUM VERBOSE preferred xid owner over xmin match');

# Cleanup
$node->safe_psql('postgres', qq[
SELECT pg_terminate_backend($xmin_holder_pid);
SELECT pg_terminate_backend($xid_owner_pid);
DROP TABLE $prefer_table;
]);
$xmin_holder->{run}->finish;
$xid_owner->{run}->finish;


#
# Prepared transaction
#
my $prepared_table = 'blocker_prepared';
$node->safe_psql('postgres', qq[
CREATE TABLE $prepared_table(id int);
INSERT INTO $prepared_table VALUES (0);
BEGIN;
PREPARE TRANSACTION 'gx_vacuum_xmin';
]);

my $prepared_xid = $node->safe_psql('postgres', qq[
SELECT transaction FROM pg_prepared_xacts WHERE gid = 'gx_vacuum_xmin';
]);
chomp($prepared_xid);

# A snapshot whose xmin is the prepared transaction's xid.  The prepared
# transaction, not this snapshot, must be reported, whatever order the two
# are scanned in.
my $bystander = $node->background_psql('postgres');
my $bystander_pid = $bystander->query_safe('SELECT pg_backend_pid();');
chomp($bystander_pid);
$bystander->query_safe(qq[
BEGIN ISOLATION LEVEL REPEATABLE READ;
SELECT * FROM $prepared_table;
]);

$node->poll_query_until('postgres', qq[
SELECT backend_xmin = '$prepared_xid'::xid
FROM pg_stat_activity
WHERE pid = $bystander_pid;
]);

$node->safe_psql('postgres', "DELETE FROM $prepared_table;");

$node->psql('postgres', "VACUUM (VERBOSE) $prepared_table;", stderr => \$stderr);
like(
	$stderr,
	qr/removable cutoff was held back by: prepared transaction\n/,
	'VACUUM VERBOSE reported prepared transaction as oldest xmin blocker');

# Cleanup
$node->safe_psql('postgres', qq[
SELECT pg_terminate_backend($bystander_pid);
ROLLBACK PREPARED 'gx_vacuum_xmin';
DROP TABLE $prepared_table;
]);
$bystander->{run}->finish;


#
# Logical replication slot
#
my $slot_table = 'blocker_slot';
$node->safe_psql('postgres', qq[
CREATE TABLE $slot_table(id int);
SELECT pg_create_logical_replication_slot('logical_slot', 'test_decoding');
DROP TABLE $slot_table;
]);

$node->psql('postgres', 'VACUUM (VERBOSE) pg_class;', stderr => \$stderr);
like(
	$stderr,
	qr/removable cutoff was held back by: replication slot\n/,
	'VACUUM VERBOSE reported logical replication slot as oldest xmin blocker');

# Cleanup
$node->safe_psql('postgres', qq[
SELECT pg_drop_replication_slot('logical_slot');
]);


#
# Hot standby feedback
#
my $hs_table = 'blocker_hotstandby';
$node->safe_psql('postgres', qq[
CREATE TABLE $hs_table(id int);
INSERT INTO $hs_table VALUES (0);
]);

$node->backup('hs_bkp');
my $standby = PostgreSQL::Test::Cluster->new('oldestxmin_standby');
$standby->init_from_backup($node, 'hs_bkp', has_streaming => 1);
$standby->append_conf('postgresql.conf', q[
hot_standby_feedback = on
wal_receiver_status_interval = 1s
]);
$standby->start;
$node->wait_for_replay_catchup($standby);

my $standby_reader = $standby->background_psql('postgres');
my $standby_reader_pid = $standby_reader->query_safe('SELECT pg_backend_pid();');
chomp($standby_reader_pid);

$standby_reader->query_until(qr//, qq[
BEGIN;
SELECT * FROM $hs_table, pg_sleep(60);
]);

$standby->poll_query_until('postgres', qq[
SELECT backend_xmin IS NOT NULL
FROM pg_stat_activity
WHERE pid = $standby_reader_pid;
]);
my $reader_xmin = $standby->safe_psql('postgres', qq[
SELECT backend_xmin FROM pg_stat_activity WHERE pid = $standby_reader_pid;
]);

# Wait for the reader's xmin, not an older one, to reach the primary through
# the feedback, so that the tuple deleted below stays recently dead.
$node->poll_query_until('postgres', qq[
SELECT backend_xmin = '$reader_xmin'::xid
FROM pg_stat_replication
WHERE application_name = 'oldestxmin_standby';
]);

$node->safe_psql('postgres', "DELETE FROM $hs_table;");

$node->psql('postgres', "VACUUM (VERBOSE) $hs_table;", stderr => \$stderr);
like(
	$stderr,
	qr/removable cutoff was held back by: hot standby feedback\n/,
	'VACUUM VERBOSE reported hot standby feedback as oldest xmin blocker');

# Cleanup
$standby->safe_psql('postgres', "SELECT pg_terminate_backend($standby_reader_pid);");
$standby_reader->{run}->finish;
$node->safe_psql('postgres', "DROP TABLE $hs_table;");
$standby->stop;


#
# Physical replication slot
#
# When a standby streams through a physical slot, its feedback xmin is held
# by the slot rather than by the walsender.
#
my $slot_hs_table = 'blocker_slot_hotstandby';
$node->safe_psql('postgres', qq[
CREATE TABLE $slot_hs_table(id int);
INSERT INTO $slot_hs_table VALUES (0);
SELECT pg_create_physical_replication_slot('physical_slot');
]);

$node->backup('slot_bkp');
my $slot_standby = PostgreSQL::Test::Cluster->new('oldestxmin_slot_standby');
$slot_standby->init_from_backup($node, 'slot_bkp', has_streaming => 1);
$slot_standby->append_conf('postgresql.conf', q[
primary_slot_name = 'physical_slot'
hot_standby_feedback = on
wal_receiver_status_interval = 1s
]);
$slot_standby->start;
$node->wait_for_replay_catchup($slot_standby);

my $slot_reader = $slot_standby->background_psql('postgres');
my $slot_reader_pid = $slot_reader->query_safe('SELECT pg_backend_pid();');
chomp($slot_reader_pid);

$slot_reader->query_until(qr//, qq[
BEGIN;
SELECT * FROM $slot_hs_table, pg_sleep(60);
]);

$slot_standby->poll_query_until('postgres', qq[
SELECT backend_xmin IS NOT NULL
FROM pg_stat_activity
WHERE pid = $slot_reader_pid;
]);
my $slot_reader_xmin = $slot_standby->safe_psql('postgres', qq[
SELECT backend_xmin FROM pg_stat_activity WHERE pid = $slot_reader_pid;
]);

# As above, but the feedback xmin is on the slot
$node->poll_query_until('postgres', qq[
SELECT xmin = '$slot_reader_xmin'::xid
FROM pg_replication_slots
WHERE slot_name = 'physical_slot';
]);

# Stop the standby, so that the slot alone holds the xmin
$slot_standby->safe_psql('postgres',
	"SELECT pg_terminate_backend($slot_reader_pid);");
$slot_reader->{run}->finish;
$slot_standby->stop;

$node->poll_query_until('postgres', q[
SELECT NOT active FROM pg_replication_slots WHERE slot_name = 'physical_slot';
]);

$node->safe_psql('postgres', "DELETE FROM $slot_hs_table;");

$node->psql('postgres', "VACUUM (VERBOSE) $slot_hs_table;", stderr => \$stderr);
like(
	$stderr,
	qr/removable cutoff was held back by: replication slot\n/,
	'VACUUM VERBOSE reported the slot of a disconnected standby');

# Cleanup
$node->safe_psql('postgres', qq[
DROP TABLE $slot_hs_table;
SELECT pg_drop_replication_slot('physical_slot');
]);


$node->stop;
done_testing();
