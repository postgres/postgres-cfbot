# Copyright (c) 2026, PostgreSQL Global Development Group
#
# Test for replication slots invalidation due to XID age

use strict;
use warnings FATAL => 'all';

use PostgreSQL::Test::Utils;
use PostgreSQL::Test::Cluster;
use Test::More;

# Wait for the given slot to satisfy the given condition
sub wait_for_slot
{
	my ($node, $slot_name, $cond) = @_;
	$node->poll_query_until('postgres',
		"SELECT $cond FROM pg_replication_slots WHERE slot_name = '$slot_name'"
	) or die "Timed out waiting for slot $slot_name: $cond";
}

# Returns the invalidation reason of the given slot, empty if it is valid
sub invalidation_reason
{
	my ($node, $slot_name) = @_;
	return $node->safe_psql('postgres',
		"SELECT invalidation_reason FROM pg_replication_slots WHERE slot_name = '$slot_name'"
	);
}

# Use a small age, so that slots exceed it after consuming a few XIDs
my $slot_xid_age = 100;

# Procedure to consume XIDs, one per transaction
my $consume_xid_proc = qq{
	CREATE PROCEDURE consume_xid(cnt int)
	AS \$\$
	DECLARE
	    i int;
	BEGIN
	    FOR i IN 1..cnt LOOP
	        EXECUTE 'SELECT pg_current_xact_id()';
	        COMMIT;
	    END LOOP;
	END;
	\$\$ LANGUAGE plpgsql;
};

my $primary = PostgreSQL::Test::Cluster->new('primary');
$primary->init(allows_streaming => 'logical');

# Keep autovacuum, checkpoints and walsender keepalives from interfering with
# the testcases. log_checkpoints is needed to wait for a checkpoint to
# complete.
$primary->append_conf(
	'postgresql.conf', qq{
max_slot_xid_age = $slot_xid_age
autovacuum = off
checkpoint_timeout = 1h
wal_sender_timeout = 0
log_checkpoints = on
});
$primary->start;
$primary->safe_psql('postgres', $consume_xid_proc);

# Testcase 1: vacuum invalidates the inactive XID-aged slots, but not while
# an old transaction in any database holds the xid horizon back too
$primary->safe_psql(
	'postgres', qq{
	SELECT pg_create_logical_replication_slot('logical_slot', 'pgoutput');
	SELECT pg_create_logical_replication_slot('logical_slot2', 'pgoutput');
});

# Advance one slot, so that the two slots have different catalog_xmins
$primary->safe_psql(
	'postgres', qq{
	CALL consume_xid(10);
	CHECKPOINT;
	SELECT pg_replication_slot_advance('logical_slot2', pg_current_wal_lsn());
});

# A read-only transaction, which has only a snapshot
my $old_xact = $primary->background_psql('postgres');
$old_xact->query_safe(
	'BEGIN READ ONLY ISOLATION LEVEL REPEATABLE READ; SELECT 1;');
$primary->safe_psql('postgres', qq{CALL consume_xid(2 * $slot_xid_age)});

# A logical slot has only a catalog_xmin, so vacuum a catalog. Do it in
# another database, as the old transaction counts in whichever database it is.
$primary->safe_psql('template1', "VACUUM pg_class");
is(invalidation_reason($primary, 'logical_slot'),
	'', 'slot not invalidated while an old transaction is running');

$old_xact->query_safe('COMMIT;');
$old_xact->quit;
$primary->safe_psql('postgres', "VACUUM pg_class");
is(invalidation_reason($primary, 'logical_slot'),
	'xid_aged', 'inactive slot invalidated by vacuum');
is(invalidation_reason($primary, 'logical_slot2'),
	'xid_aged', 'newer slot invalidated by the same vacuum');
$primary->safe_psql(
	'postgres', qq{
	SELECT pg_drop_replication_slot('logical_slot');
	SELECT pg_drop_replication_slot('logical_slot2');
});

# Testcase 2: for a physical slot, vacuum advances the catalog_xmin that
# comes from a slot on the standby, and invalidates the slot for its xmin
my $backup_name = 'backup';
$primary->backup($backup_name);

my $standby = PostgreSQL::Test::Cluster->new('standby');
$standby->init_from_backup($primary, $backup_name, has_streaming => 1);

$primary->safe_psql('postgres',
	"SELECT pg_create_physical_replication_slot('phys_slot', true)");
$standby->append_conf(
	'postgresql.conf', q{
primary_slot_name = 'phys_slot'
hot_standby_feedback = on
wal_receiver_status_interval = 1
});
$standby->start;

# The catalog_xmin of this slot reaches the primary via hot standby feedback
$standby->create_logical_slot_on_standby($primary, 'standby_slot',
	'postgres');

# For an active slot, the walsender advances the catalog_xmin
$primary->safe_psql('postgres', qq{CALL consume_xid(2 * $slot_xid_age)});
ok( $primary->poll_query_until(
		'postgres',
		"SELECT age(catalog_xmin) <= $slot_xid_age FROM pg_replication_slots WHERE slot_name = 'phys_slot'"
	),
	'catalog_xmin of active physical slot advanced');

# Wait for a recent xmin from the standby, and stop the standby to make the
# physical slot inactive
wait_for_slot($primary, 'phys_slot', "age(xmin) < $slot_xid_age / 2");
$standby->stop;
wait_for_slot($primary, 'phys_slot', 'NOT active');

# Only the catalog_xmin exceeds the limit
$primary->safe_psql('postgres', qq{CALL consume_xid($slot_xid_age / 2)});
$primary->safe_psql('postgres', "VACUUM pg_class");
is(invalidation_reason($primary, 'phys_slot'),
	'', 'inactive physical slot not invalidated for its catalog_xmin');

# Now the xmin exceeds the limit too
$primary->safe_psql('postgres', qq{CALL consume_xid($slot_xid_age)});
$primary->safe_psql('postgres', "VACUUM pg_class");
is(invalidation_reason($primary, 'phys_slot'),
	'xid_aged', 'inactive physical slot invalidated for its xmin');
$primary->safe_psql('postgres',
	"SELECT pg_drop_replication_slot('phys_slot')");

# Testcase 3: vacuum skips an active slot, a checkpoint invalidates it
$primary->safe_psql('postgres',
	"SELECT pg_create_logical_replication_slot('active_slot', 'test_decoding')"
);

# No status messages, so the slot's catalog_xmin stays put. wal_sender_timeout
# is off for the same reason, as a keepalive draws a status message.
my ($stdout, $stderr);
my $recvlogical = IPC::Run::start(
	[
		'pg_recvlogical',
		'--dbname' => $primary->connstr('postgres'),
		'--slot' => 'active_slot',
		'--status-interval' => 0,
		'--file' => '-',
		'--no-loop',
		'--start',
	],
	'>' => \$stdout,
	'2>' => \$stderr,
	IPC::Run::timeout($PostgreSQL::Test::Utils::timeout_default));
wait_for_slot($primary, 'active_slot', 'active');
$primary->safe_psql('postgres', qq{CALL consume_xid(2 * $slot_xid_age)});

$primary->safe_psql('postgres', "VACUUM pg_class");
is(invalidation_reason($primary, 'active_slot'),
	'', 'active slot skipped by vacuum');

$primary->safe_psql('postgres', "CHECKPOINT");
is(invalidation_reason($primary, 'active_slot'),
	'xid_aged', 'active slot invalidated by checkpoint');
$recvlogical->finish;
$primary->safe_psql('postgres',
	"SELECT pg_drop_replication_slot('active_slot')");

# Testcase 4: a restartpoint invalidates an XID-aged synced slot on a standby

# Disable the limit on the primary, so that the failover slot stays valid
$primary->adjust_conf('postgresql.conf', 'max_slot_xid_age', '0');
$primary->reload;

$primary->safe_psql(
	'postgres', qq{
	SELECT pg_create_physical_replication_slot('phys_slot', true);
	SELECT pg_create_logical_replication_slot('failover_slot', 'pgoutput', false, false, true);
});

my $connstr = $primary->connstr;
$standby->adjust_conf('postgresql.conf', 'primary_conninfo',
	"'$connstr dbname=postgres'");
$standby->start;
$standby->safe_psql('postgres',
	"SELECT pg_drop_replication_slot('standby_slot')");

# Sync the slot only once, so that its catalog_xmin doesn't advance later
$primary->wait_for_replay_catchup($standby);
$standby->safe_psql('postgres', "SELECT pg_sync_replication_slots()");
$primary->safe_psql('postgres', qq{CALL consume_xid(2 * $slot_xid_age)});

# A restartpoint needs a checkpoint record from the primary
$primary->safe_psql('postgres', "CHECKPOINT");
$primary->wait_for_replay_catchup($standby);
$standby->safe_psql('postgres', "CHECKPOINT");
is(invalidation_reason($standby, 'failover_slot'),
	'xid_aged', 'synced slot invalidated by restartpoint on the standby');

# Testcase 5: the checkpoint requested by promotion doesn't invalidate an
# XID-aged slot, the next checkpoint does
$standby->create_logical_slot_on_standby($primary, 'promoted_slot',
	'postgres');
$primary->safe_psql('postgres', qq{CALL consume_xid(2 * $slot_xid_age)});
wait_for_slot($standby, 'promoted_slot', "age(catalog_xmin) > $slot_xid_age");

my $log_offset = -s $standby->logfile;
$standby->promote;
$standby->wait_for_log(qr/checkpoint complete: force/, $log_offset);
is(invalidation_reason($standby, 'promoted_slot'),
	'', 'slot not invalidated by the checkpoint requested by promotion');

$standby->safe_psql('postgres', "CHECKPOINT");
is(invalidation_reason($standby, 'promoted_slot'),
	'xid_aged', 'slot invalidated by the next checkpoint after promotion');

$standby->stop;
$primary->safe_psql(
	'postgres', qq{
	SELECT pg_drop_replication_slot('phys_slot');
	SELECT pg_drop_replication_slot('failover_slot');
});

# Testcase 6: an apply worker that has not caught up within the limit stops
# retaining the conflict information, and resumes once it has caught up

# Enable the limit on the primary again
$primary->adjust_conf('postgresql.conf', 'max_slot_xid_age', "$slot_xid_age");
$primary->reload;

$primary->safe_psql(
	'postgres', qq{
	CREATE TABLE retain_tab (a int);
	CREATE PUBLICATION retain_pub FOR TABLE retain_tab;
	SELECT pg_create_logical_replication_slot('retain_sub', 'pgoutput');
});

# Table synchronization waits on this lock, so the apply worker cannot catch
# up.
my $lock_xact = $primary->background_psql('postgres');
$lock_xact->query_safe('BEGIN; LOCK TABLE retain_tab IN EXCLUSIVE MODE;');

# The subscription connects to the same server, so use the slot created
# above.
$primary->safe_psql('postgres',
	"CREATE SUBSCRIPTION retain_sub CONNECTION '$connstr dbname=postgres' PUBLICATION retain_pub WITH (create_slot = false, retain_dead_tuples = true)"
);

# Keep consuming XIDs until the apply worker stops retaining
ok( $primary->poll_query_until(
		'postgres', qq{
		CALL consume_xid(10);
		SELECT NOT subretentionactive FROM pg_subscription WHERE subname = 'retain_sub';
	}, "CALL\nt"),
	'apply worker stops retaining when it has not caught up within the limit'
);

$lock_xact->query_safe('COMMIT;');
$lock_xact->quit;
ok( $primary->poll_query_until(
		'postgres',
		"SELECT subretentionactive FROM pg_subscription WHERE subname = 'retain_sub'"
	),
	'apply worker resumes retaining once it has caught up');

# Testcase 7: the launcher advances the conflict detection slot's xmin for a
# disabled subscription
$primary->safe_psql('postgres', "ALTER SUBSCRIPTION retain_sub DISABLE");

# Wait for the apply worker to exit, so that it doesn't stop retention by
# itself.
$primary->poll_query_until('postgres',
	"SELECT count(*) = 0 FROM pg_stat_activity WHERE backend_type = 'logical replication apply worker'"
);
$primary->safe_psql('postgres', qq{CALL consume_xid(2 * $slot_xid_age)});

# A reload wakes up the launcher
ok( $primary->poll_query_until(
		'postgres', qq{
		SELECT pg_reload_conf();
		SELECT age(xmin) <= $slot_xid_age FROM pg_replication_slots WHERE slot_name = 'pg_conflict_detection';
	}, "t\nt"),
	'conflict detection slot xmin advanced for a disabled subscription');

# XXX: Add a test for an apply worker that starts from the moved xmin, once
# its subscription is enabled, and advances from there.

$primary->stop;

done_testing();
