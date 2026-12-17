# Copyright (c) 2026, PostgreSQL Global Development Group

# Check that a stalled subscriber does not hang the logical walsender or lose
# changes.  This is a no-loss/backpressure regression test for batching output
# in the walsender, not a syscall-count assertion.
use strict;
use warnings FATAL => 'all';
use PostgreSQL::Test::Cluster;
use PostgreSQL::Test::Utils;
use Test::More;

my $node_publisher = PostgreSQL::Test::Cluster->new('publisher');
$node_publisher->init(allows_streaming => 'logical');
$node_publisher->append_conf('postgresql.conf',
	"wal_sender_timeout = '10min'");
$node_publisher->start;

my $node_subscriber = PostgreSQL::Test::Cluster->new('subscriber');
$node_subscriber->init;
$node_subscriber->start;

$node_publisher->safe_psql(
	'postgres', qq(
	CREATE TABLE test_tab (id int PRIMARY KEY, payload text);
	CREATE PUBLICATION test_pub FOR TABLE test_tab;
));

$node_subscriber->safe_psql('postgres',
	'CREATE TABLE test_tab (id int PRIMARY KEY, payload text);');

my $publisher_connstr = $node_publisher->connstr . ' dbname=postgres';
$node_subscriber->safe_psql(
	'postgres', qq(
	CREATE SUBSCRIPTION test_sub CONNECTION '$publisher_connstr'
	PUBLICATION test_pub WITH (copy_data = false, streaming = off);
));
$node_subscriber->wait_for_subscription_sync($node_publisher, 'test_sub');

my $nrows = 100_000;

# Block the apply worker on a lock, then generate far more output than the
# socket buffers can absorb in one transaction, so that the walsender has to
# apply backpressure rather than hang or lose changes.  Streaming is off so
# the apply worker applies the changes as it receives them and stops reading
# when it hits the lock.
my $sub_session = $node_subscriber->background_psql('postgres');
$sub_session->query_safe('BEGIN; LOCK TABLE test_tab IN EXCLUSIVE MODE;');

$node_publisher->safe_psql(
	'postgres',
	"INSERT INTO test_tab
	 SELECT g, repeat('x', 100) FROM generate_series(1, $nrows) g;");

# The walsender must be blocked on the socket, not waiting for WAL.
$node_publisher->wait_for_event('walsender', 'WalSenderWriteData');

$sub_session->query_safe('ABORT;');
$sub_session->quit;

ok( $node_subscriber->poll_query_until(
		'postgres', "SELECT count(*) = $nrows FROM test_tab"),
	'all rows replicated exactly once');

$node_subscriber->stop('fast');
$node_publisher->stop('fast');

done_testing();
