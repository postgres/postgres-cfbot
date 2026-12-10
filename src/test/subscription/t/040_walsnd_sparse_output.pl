# Copyright (c) 2026, PostgreSQL Global Development Group

# A WAL record that takes long to decode while producing little output must
# still be sent to the subscriber while it is being decoded.  Holding the
# output back until the end of the record makes the subscriber, which
# disconnects after wal_receiver_timeout without data, restart and decode the
# same record again and again.
use strict;
use warnings FATAL => 'all';
use PostgreSQL::Test::Cluster;
use PostgreSQL::Test::Utils;
use Test::More;

my $node_publisher = PostgreSQL::Test::Cluster->new('publisher');
$node_publisher->init(allows_streaming => 'logical');
$node_publisher->append_conf('postgresql.conf',
	"wal_sender_timeout = '5min'");
$node_publisher->start;

my $node_subscriber = PostgreSQL::Test::Cluster->new('subscriber');
$node_subscriber->init;
$node_subscriber->append_conf('postgresql.conf',
	"wal_receiver_timeout = '3s'");
$node_subscriber->start;

my $nrows = 400;

# Only every second row passes the row filter.  Rejecting the others is made
# deliberately slow, so that the commit record of a transaction inserting
# $nrows rows takes seconds to decode while producing only a few kilobytes.
$node_publisher->safe_psql(
	'postgres', qq(
	CREATE TABLE test_tab (id int PRIMARY KEY, v int);
	CREATE PUBLICATION test_pub FOR TABLE test_tab
	  WHERE (CASE WHEN id % 2 = 0 THEN true
	              ELSE translate(repeat('x', 2000000 + id % 7),
	                            'x', 'y') IS NULL END);
));

$node_subscriber->safe_psql('postgres',
	'CREATE TABLE test_tab (id int PRIMARY KEY, v int);');

my $publisher_connstr = $node_publisher->connstr . ' dbname=postgres';
$node_subscriber->safe_psql(
	'postgres', qq(
	CREATE SUBSCRIPTION test_sub CONNECTION '$publisher_connstr'
	PUBLICATION test_pub WITH (copy_data = false, streaming = off);
));
$node_subscriber->wait_for_subscription_sync($node_publisher, 'test_sub');

# The publisher reads the subscriber's pings only once half of
# wal_sender_timeout has passed, which is longer than this record takes to
# decode.  The subscriber therefore stays connected only if the decoded rows
# reach it as they are produced.
my $log_offset = -s $node_subscriber->logfile;
$node_publisher->safe_psql('postgres',
	"INSERT INTO test_tab SELECT g, 1 FROM generate_series(1, $nrows) g;");

my $published = $nrows / 2;
ok( $node_subscriber->poll_query_until(
		'postgres', "SELECT count(*) = $published FROM test_tab"),
	'transaction that is slow to decode is replicated');
ok( !$node_subscriber->log_contains(
		qr/terminating logical replication worker due to timeout/,
		$log_offset),
	'apply worker did not time out');

$node_subscriber->stop('fast');
$node_publisher->stop('fast');

done_testing();
