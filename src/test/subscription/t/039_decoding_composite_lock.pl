
# Copyright (c) 2026, PostgreSQL Global Development Group

# Test that decoding a row containing a composite type does not lock the
# type's relation.  With synchronous replication, the committing transaction
# still holds its locks while it waits for the walsender, so if the walsender
# waited for a lock on the type's relation that the transaction holds
# AccessExclusiveLock on, the two would deadlock without the deadlock
# detector noticing.
use strict;
use warnings FATAL => 'all';
use PostgreSQL::Test::Cluster;
use PostgreSQL::Test::Utils;
use Test::More;

my $node_publisher = PostgreSQL::Test::Cluster->new('publisher');
$node_publisher->init(allows_streaming => 'logical');
$node_publisher->start;

my $node_subscriber = PostgreSQL::Test::Cluster->new('subscriber');
$node_subscriber->init;
$node_subscriber->start;

my $publisher_connstr = $node_publisher->connstr . ' dbname=postgres';

# tab_rt is used as the row type of tab_comp.v.
my $ddl = qq(
	CREATE TABLE tab_rt (a int, b text);
	CREATE TABLE tab_comp (id int PRIMARY KEY, v tab_rt););
$node_publisher->safe_psql('postgres', $ddl);
$node_subscriber->safe_psql('postgres', $ddl);

# The publisher creates these inside the tested transaction; the subscriber
# needs them beforehand, or applying the transaction would fail and the
# synchronous commit would wait for it forever.
$node_subscriber->safe_psql(
	'postgres', qq(
	CREATE TYPE comp_new AS (a int, b text);
	CREATE TABLE tab_new (id int PRIMARY KEY, v comp_new);));

$node_publisher->safe_psql('postgres',
	"CREATE PUBLICATION tap_pub FOR ALL TABLES");
$node_subscriber->safe_psql('postgres',
	"CREATE SUBSCRIPTION tap_sub CONNECTION '$publisher_connstr application_name=tap_sub' PUBLICATION tap_pub WITH (streaming = off)"
);
$node_subscriber->wait_for_subscription_sync($node_publisher, 'tap_sub');

# Make commits on the publisher wait for the subscriber.
$node_publisher->append_conf('postgresql.conf',
	"synchronous_standby_names = 'tap_sub'");
$node_publisher->reload;
$node_publisher->poll_query_until('postgres',
	"SELECT sync_state = 'sync' FROM pg_stat_replication WHERE application_name = 'tap_sub'"
) or die "timed out waiting for tap_sub to become a synchronous standby";

my ($ret, $stdout, $stderr, $timed_out);

# The transaction takes AccessExclusiveLock on the row type's relation, then
# writes a row of that type.
$ret = $node_publisher->psql(
	'postgres', qq(
	BEGIN;
	ALTER TABLE tab_rt ALTER COLUMN b SET DEFAULT 'y';
	INSERT INTO tab_comp VALUES (1, ROW(1, 'x'));
	COMMIT;),
	stdout => \$stdout,
	stderr => \$stderr,
	timeout => $PostgreSQL::Test::Utils::timeout_default,
	timed_out => \$timed_out);
ok(!$timed_out && $ret == 0,
	'commit writing a row type whose relation it locked does not deadlock');

$node_publisher->wait_for_catchup('tap_sub');
is( $node_subscriber->safe_psql('postgres', "SELECT * FROM tab_comp"),
	'1|(1,x)',
	'row of the locked row type replicated');

# The same with a composite type created in the transaction.
$ret = $node_publisher->psql(
	'postgres', qq(
	BEGIN;
	CREATE TYPE comp_new AS (a int, b text);
	CREATE TABLE tab_new (id int PRIMARY KEY, v comp_new);
	INSERT INTO tab_new VALUES (1, ROW(1, 'x'));
	COMMIT;),
	stdout => \$stdout,
	stderr => \$stderr,
	timeout => $PostgreSQL::Test::Utils::timeout_default,
	timed_out => \$timed_out);
ok(!$timed_out && $ret == 0,
	'commit writing a composite type it created does not deadlock');

$node_subscriber->stop('fast');
$node_publisher->stop('fast');

done_testing();
