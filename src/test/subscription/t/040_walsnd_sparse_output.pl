# Copyright (c) 2026, PostgreSQL Global Development Group

# A WAL record that takes long to decode while producing little output must
# still be sent to the subscriber while it is being decoded.  Holding the
# output back until the end of the record makes the subscriber, which
# disconnects after wal_receiver_timeout without data, restart and decode the
# same record again and again.
use strict;
use warnings FATAL => 'all';
use Time::HiRes qw(usleep);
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
	CREATE TABLE probe (k int, n int, delay_ms float8, PRIMARY KEY (k, n));
	CREATE PUBLICATION test_pub FOR TABLE test_tab
	  WHERE (CASE WHEN id % 2 = 0 THEN true
	              ELSE translate(repeat('x', 2000000 + id % 7),
	                            'x', 'y') IS NULL END),
	  TABLE probe WHERE (CASE WHEN n = 1 THEN true
	                          ELSE translate(repeat('x', 2000000 + n % 7),
	                                        'x', 'y') IS NULL END);
));

$node_subscriber->safe_psql(
	'postgres', qq(
	CREATE TABLE test_tab (id int PRIMARY KEY, v int);
	CREATE TABLE probe (k int, n int, delay_ms float8, PRIMARY KEY (k, n));
	CREATE FUNCTION probe_latency() RETURNS trigger LANGUAGE plpgsql AS \$\$
	BEGIN
		SELECT extract(epoch FROM (last_msg_receipt_time - last_msg_send_time)) * 1000
		  INTO NEW.delay_ms
		  FROM pg_stat_subscription
		 WHERE pid = pg_backend_pid();
		RETURN NEW;
	END
	\$\$;
	CREATE TRIGGER probe_latency_trig BEFORE INSERT ON probe
		FOR EACH ROW EXECUTE FUNCTION probe_latency();
	ALTER TABLE probe ENABLE REPLICA TRIGGER probe_latency_trig;
));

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

$node_subscriber->safe_psql('postgres',
	'ALTER SYSTEM SET wal_receiver_timeout = 0');
$node_subscriber->safe_psql('postgres', 'SELECT pg_reload_conf()');
usleep(200_000);

$node_publisher->safe_psql('postgres',
	"INSERT INTO probe SELECT 4, g, 0 FROM generate_series(1, 301) g;");
ok( $node_subscriber->poll_query_until('postgres',
		'SELECT count(*) = 1 FROM probe'),
	'slowly decoded transaction replicated');
my $delay_ms =
  $node_subscriber->safe_psql('postgres', 'SELECT delay_ms FROM probe');
ok($delay_ms ne '' && $delay_ms < 1000,
	"first row delivered promptly ($delay_ms ms)");

$node_subscriber->stop('fast');
$node_publisher->stop('fast');

done_testing();
