
# Copyright (c) 2026, PostgreSQL Global Development Group

# Test that the warning about the NOTIFY queue filling up names the process
# that keeps the queue from being cleaned up.

use strict;
use warnings FATAL => 'all';
use PostgreSQL::Test::Cluster;
use PostgreSQL::Test::Utils;
use Test::More;

my $node = PostgreSQL::Test::Cluster->new('main');
$node->init(allows_streaming => 1);
$node->append_conf('postgresql.conf', 'max_notify_queue_pages = 64');
$node->start;

$node->safe_psql('postgres', 'CREATE DATABASE other');
$node->safe_psql('postgres', 'CREATE TABLE tab (i int)');

# Send notifications of three quarters of a page each, so one per page, until
# the queue is more than half full.  They are unordered, so that they don't
# wait for a notifying transaction that is still committing.  Return the PID
# that the warning names.
sub fill_queue
{
	my $offset = -s $node->logfile;

	$node->safe_psql(
		'postgres', q{
		DO $$
		BEGIN
			FOR i IN 1..40 LOOP
				PERFORM pg_notify('ch_fill',
					repeat('x', current_setting('block_size')::int * 3 / 4),
					false);
				COMMIT;
			END LOOP;
		END
		$$;});

	my $log = slurp_file($node->logfile, $offset);
	like($log, qr/WARNING:  NOTIFY queue is \d+% full/, 'queue fill warning');
	return $log =~
	  /DETAIL:  The server process with PID (\d+) is among those with the oldest transactions/
	  ? $1
	  : 'none';
}

# A transaction that has queued a notification, but can't finish committing
# because there is no synchronous standby, holds the queue tail back.  The
# listeners don't: one is in another database, so it skips the notifications,
# and the other one has stopped at that transaction's notification.
$node->safe_psql(
	'postgres', q{
	ALTER SYSTEM SET synchronous_standby_names = 'missing_standby';
	ALTER SYSTEM SET synchronous_commit = off;
	SELECT pg_reload_conf();});

my $other_listener = $node->background_psql('other');
$other_listener->query_safe('LISTEN ch_other');
my $listener = $node->background_psql('postgres');
$listener->query_safe('LISTEN ch_other');

my $writer = $node->background_psql('postgres');
my $writer_pid = $writer->query_safe('SELECT pg_backend_pid()');
$writer->query_until(
	qr/start/, q{
	\echo start
	SET synchronous_commit = on;
	BEGIN;
	INSERT INTO tab VALUES (1);
	NOTIFY ch_writer;
	COMMIT;
});
$node->poll_query_until('postgres',
	"SELECT wait_event = 'SyncRep' FROM pg_stat_activity WHERE pid = $writer_pid"
) or die "timed out waiting for the writer to wait for the standby";

is(fill_queue(), $writer_pid, 'warning names the uncommitted writer');

# Let the writer finish.
$node->safe_psql(
	'postgres', q{
	ALTER SYSTEM RESET synchronous_standby_names;
	SELECT pg_reload_conf();});
$writer->quit;
$listener->quit;
$other_listener->quit;

# Restart, because the warning is given only once every few seconds.
$node->restart;

# A listener that stays in a transaction can't read its notifications, so now
# it is the one that holds the queue tail back.
$listener = $node->background_psql('postgres');
my $listener_pid = $listener->query_safe('SELECT pg_backend_pid()');
$listener->query_safe('LISTEN ch_fill');
$listener->query_safe('BEGIN');

is(fill_queue(), $listener_pid, 'warning names the listener that is behind');

$listener->quit;
$node->stop;

done_testing();
