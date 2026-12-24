
# Copyright (c) 2021-2026, PostgreSQL Global Development Group

# This test checks behaviour of ALTER SUBSCRIPTION ... ADD/DROP PUBLICATION and
# ensures that creating a publication associated with a subscription at a later
# point of time does not break logical replication.
use strict;
use warnings FATAL => 'all';
use PostgreSQL::Test::Cluster;
use PostgreSQL::Test::Utils;
use Test::More;

# Initialize publisher node
my $node_publisher = PostgreSQL::Test::Cluster->new('publisher');
$node_publisher->init(allows_streaming => 'logical');
$node_publisher->start;

# Create subscriber node
my $node_subscriber = PostgreSQL::Test::Cluster->new('subscriber');
$node_subscriber->init;

# Constant cache resets would repeat the reports counted below.
$node_subscriber->append_conf('postgresql.conf', "debug_discard_caches = 0");
$node_subscriber->start;

# Create table on publisher
$node_publisher->safe_psql('postgres', "CREATE TABLE tab_1 (a int)");
$node_publisher->safe_psql('postgres',
	"INSERT INTO tab_1 SELECT generate_series(1,10)");

# Create table on subscriber
$node_subscriber->safe_psql('postgres', "CREATE TABLE tab_1 (a int)");

# Setup logical replication
my $publisher_connstr = $node_publisher->connstr . ' dbname=postgres';
$node_publisher->safe_psql('postgres',
	"CREATE PUBLICATION tap_pub_1 FOR TABLE tab_1");
$node_publisher->safe_psql('postgres', "CREATE PUBLICATION tap_pub_2");

$node_subscriber->safe_psql('postgres',
	"CREATE SUBSCRIPTION tap_sub CONNECTION '$publisher_connstr' PUBLICATION tap_pub_1, tap_pub_2"
);

# Wait for initial table sync to finish
$node_subscriber->wait_for_subscription_sync($node_publisher, 'tap_sub');

# Check the initial data of tab_1 is copied to subscriber
my $result = $node_subscriber->safe_psql('postgres',
	"SELECT count(*), min(a), max(a) FROM tab_1");
is($result, qq(10|1|10), 'check initial data is copied to subscriber');

# Create a new table on publisher
$node_publisher->safe_psql('postgres', "CREATE TABLE tab_2 (a int)");
$node_publisher->safe_psql('postgres',
	"INSERT INTO tab_2 SELECT generate_series(1,10)");

# Create a new table on subscriber
$node_subscriber->safe_psql('postgres', "CREATE TABLE tab_2 (a int)");

# Add the table to publication
$node_publisher->safe_psql('postgres',
	"ALTER PUBLICATION tap_pub_2 ADD TABLE tab_2");

# Dropping tap_pub_1 will refresh the entire publication list
$node_subscriber->safe_psql('postgres',
	"ALTER SUBSCRIPTION tap_sub DROP PUBLICATION tap_pub_1");

# Wait for initial table sync to finish
$node_subscriber->wait_for_subscription_sync($node_publisher, 'tap_sub');

# Check the initial data of tab_2 was copied to subscriber
$result = $node_subscriber->safe_psql('postgres',
	"SELECT count(*), min(a), max(a) FROM tab_2");
is($result, qq(10|1|10), 'check initial data is copied to subscriber');

# Re-adding tap_pub_1 will refresh the entire publication list
$node_subscriber->safe_psql('postgres',
	"ALTER SUBSCRIPTION tap_sub ADD PUBLICATION tap_pub_1");

# Wait for initial table sync to finish
$node_subscriber->wait_for_subscription_sync($node_publisher, 'tap_sub');

# Check the initial data of tab_1 was copied to subscriber again
$result = $node_subscriber->safe_psql('postgres',
	"SELECT count(*), min(a), max(a) FROM tab_1");
is($result, qq(20|1|10), 'check initial data is copied to subscriber');

# Ensure that setting a missing publication to the subscription does not
# disrupt existing logical replication. Instead, it should log a warning
# while allowing replication to continue. Additionally, verify that replication
# resumes after the missing publication is created for the publication table.

# Create table on publisher and subscriber
$node_publisher->safe_psql('postgres', "CREATE TABLE tab_3 (a int)");
$node_subscriber->safe_psql('postgres', "CREATE TABLE tab_3 (a int)");

my $oldpid = $node_publisher->safe_psql('postgres',
	"SELECT pid FROM pg_stat_replication WHERE application_name = 'tap_sub' AND state = 'streaming';"
);

# Set the subscription with a missing publication
$node_subscriber->safe_psql('postgres',
	"ALTER SUBSCRIPTION tap_sub SET PUBLICATION tap_pub_3");

# Wait for the walsender to restart after altering the subscription
$node_publisher->poll_query_until('postgres',
	"SELECT pid != $oldpid FROM pg_stat_replication WHERE application_name = 'tap_sub' AND state = 'streaming';"
  )
  or die
  "Timed out while waiting for apply worker to restart after altering the subscription";

my $offset = -s $node_publisher->logfile;

$node_publisher->safe_psql('postgres', "INSERT INTO tab_3 values(1)");

# Verify that a warning is logged.
$node_publisher->wait_for_log(
	qr/WARNING: ( [A-Z0-9]+:)? skipped loading publication "tap_pub_3"/,
	$offset);

$node_publisher->safe_psql('postgres',
	"CREATE PUBLICATION tap_pub_3 FOR TABLE tab_3");

$node_subscriber->safe_psql('postgres',
	"ALTER SUBSCRIPTION tap_sub REFRESH  PUBLICATION");

$node_subscriber->wait_for_subscription_sync($node_publisher, 'tap_sub');

$node_publisher->safe_psql('postgres', "INSERT INTO tab_3 values(2)");

$node_publisher->wait_for_catchup('tap_sub');

# Verify that the insert operation gets replicated to subscriber after
# publication is created.
$result = $node_subscriber->safe_psql('postgres', "SELECT * FROM tab_3");
is( $result, qq(1
2),
	'check that the incremental data is replicated after the publication is created'
);

# Verify that the apply worker reports changes it does not apply because the
# relation is not part of the subscription.  Such changes are discarded and
# still acknowledged to the publisher as applied, so the report is the only
# indication that they were received at all.
#
# A relation is reported once per sync state, however many changes arrive.
$node_publisher->safe_psql('postgres', "CREATE TABLE tab_4 (a int)");
$node_subscriber->safe_psql('postgres', "CREATE TABLE tab_4 (a int)");

# Add the table to the publication, but do not refresh the subscription, so
# the subscriber has no pg_subscription_rel entry for it.
$node_publisher->safe_psql('postgres',
	"ALTER PUBLICATION tap_pub_3 ADD TABLE tab_4");

$offset = -s $node_subscriber->logfile;

$node_publisher->safe_psql('postgres', "INSERT INTO tab_4 VALUES (1)");
# The relation not in the subscription is reported with its name.
$node_subscriber->wait_for_log(
	qr/LOG: ( [A-Z0-9]+:)? skipping changes for relation "public\.tab_4".*\n.*DETAIL: ( [A-Z0-9]+:)? The published relation is not included in subscription "tap_sub"\./,
	$offset);

# DDL makes the publisher send the relation again.  The sync state has not
# changed, so this must not cause a second report.
$node_publisher->safe_psql('postgres',
	"CREATE INDEX tab_4_a_idx ON tab_4 (a)");
$node_publisher->safe_psql('postgres', "INSERT INTO tab_4 VALUES (2)");
$node_publisher->wait_for_catchup('tap_sub');

my $log =
  PostgreSQL::Test::Utils::slurp_file($node_subscriber->logfile, $offset);
my $count = () = $log =~ /skipping changes for relation "public\.tab_4"/g;
is($count, 1, 'relation is reported once, not again after DDL');

$result =
  $node_subscriber->safe_psql('postgres', "SELECT count(*) FROM tab_4");
is($result, qq(0),
	'changes for a relation not in the subscription are discarded');

# Once the relation is part of the subscription its changes are applied, and
# the initial copy brings across the rows that were discarded earlier.
$node_subscriber->safe_psql('postgres',
	"ALTER SUBSCRIPTION tap_sub REFRESH PUBLICATION");
$node_subscriber->wait_for_subscription_sync($node_publisher, 'tap_sub');
$node_publisher->safe_psql('postgres', "INSERT INTO tab_4 VALUES (3)");
$node_publisher->wait_for_catchup('tap_sub');

$result =
  $node_subscriber->safe_psql('postgres', "SELECT count(*) FROM tab_4");
is($result, qq(3),
	'changes are applied once the relation is part of the subscription');

# Remove the relation from the subscription but keep it published.
# Subsequent changes will be skipped again, so must be reported again.
$node_publisher->safe_psql('postgres',
	"ALTER PUBLICATION tap_pub_3 DROP TABLE tab_4");
$node_subscriber->safe_psql('postgres',
	"ALTER SUBSCRIPTION tap_sub REFRESH PUBLICATION");
$node_publisher->safe_psql('postgres',
	"ALTER PUBLICATION tap_pub_3 ADD TABLE tab_4");

$offset = -s $node_subscriber->logfile;

$node_publisher->safe_psql('postgres', "INSERT INTO tab_4 VALUES (4)");
$node_subscriber->wait_for_log(
	qr/LOG: ( [A-Z0-9]+:)? skipping changes for relation "public\.tab_4"/,
	$offset);

$result =
  $node_subscriber->safe_psql('postgres', "SELECT count(*) FROM tab_4");
is($result, qq(3),
	'changes are discarded again once the relation is removed from the subscription'
);

# Rename the relation on both nodes.  The last report has the old name, so
# subsequent changes must be reported under the new name.
$node_subscriber->safe_psql('postgres', "ALTER TABLE tab_4 RENAME TO tab_5");
$node_publisher->safe_psql('postgres', "ALTER TABLE tab_4 RENAME TO tab_5");

$offset = -s $node_subscriber->logfile;

$node_publisher->safe_psql('postgres', "INSERT INTO tab_5 VALUES (5)");
$node_subscriber->wait_for_log(
	qr/LOG: ( [A-Z0-9]+:)? skipping changes for relation "public\.tab_5"/,
	$offset);

# Add the relation to the subscription and remove it again, without applying
# any change in between.  Subsequent changes must still be reported again.
$node_subscriber->safe_psql('postgres',
	"ALTER SUBSCRIPTION tap_sub REFRESH PUBLICATION");
$node_subscriber->wait_for_subscription_sync($node_publisher, 'tap_sub');
$node_publisher->safe_psql('postgres',
	"ALTER PUBLICATION tap_pub_3 DROP TABLE tab_5");
$node_subscriber->safe_psql('postgres',
	"ALTER SUBSCRIPTION tap_sub REFRESH PUBLICATION");
$node_publisher->safe_psql('postgres',
	"ALTER PUBLICATION tap_pub_3 ADD TABLE tab_5");

$offset = -s $node_subscriber->logfile;

$node_publisher->safe_psql('postgres', "INSERT INTO tab_5 VALUES (6)");
$node_subscriber->wait_for_log(
	qr/LOG: ( [A-Z0-9]+:)? skipping changes for relation "public\.tab_5"/,
	$offset);

# Recreate the relation on the subscriber.  Changes are now discarded for a
# different local table, so they must be reported again.
$node_subscriber->safe_psql('postgres',
	"DROP TABLE tab_5; CREATE TABLE tab_5 (a int)");

$offset = -s $node_subscriber->logfile;

$node_publisher->safe_psql('postgres', "INSERT INTO tab_5 VALUES (7)");
$node_subscriber->wait_for_log(
	qr/LOG: ( [A-Z0-9]+:)? skipping changes for relation "public\.tab_5"/,
	$offset);

# Swap the relation on the subscriber with one that is in the subscription,
# apply a change, and swap them back.  No pg_subscription_rel row changes, but
# a change was applied in between, so the next skip must be reported again.
$node_publisher->safe_psql('postgres', "CREATE TABLE tab_6 (a int)");
$node_subscriber->safe_psql('postgres', "CREATE TABLE tab_6 (a int)");
$node_publisher->safe_psql('postgres',
	"ALTER PUBLICATION tap_pub_3 DROP TABLE tab_5");
$node_publisher->safe_psql('postgres',
	"ALTER PUBLICATION tap_pub_3 ADD TABLE tab_6");
$node_subscriber->safe_psql('postgres',
	"ALTER SUBSCRIPTION tap_sub REFRESH PUBLICATION");
$node_subscriber->wait_for_subscription_sync($node_publisher, 'tap_sub');
$node_publisher->safe_psql('postgres',
	"ALTER PUBLICATION tap_pub_3 ADD TABLE tab_5");

my $swap_tables = qq(
	BEGIN;
	ALTER TABLE tab_5 RENAME TO tab_tmp;
	ALTER TABLE tab_6 RENAME TO tab_5;
	ALTER TABLE tab_tmp RENAME TO tab_6;
	COMMIT;
);

$node_subscriber->safe_psql('postgres', $swap_tables);
$node_publisher->safe_psql('postgres', "INSERT INTO tab_5 VALUES (8)");
$node_publisher->wait_for_catchup('tap_sub');

$result = $node_subscriber->safe_psql('postgres', "SELECT a FROM tab_5");
is($result, qq(8),
	'changes are applied while the name maps to a relation in the subscription'
);

# The apply worker looks up the sync state of a ready relation again only when
# the publisher sends the relation again, so run some DDL there.
$node_subscriber->safe_psql('postgres', $swap_tables);
$node_publisher->safe_psql('postgres',
	"CREATE INDEX tab_5_a_idx ON tab_5 (a)");

$offset = -s $node_subscriber->logfile;

$node_publisher->safe_psql('postgres', "INSERT INTO tab_5 VALUES (9)");
$node_subscriber->wait_for_log(
	qr/LOG: ( [A-Z0-9]+:)? skipping changes for relation "public\.tab_5"/,
	$offset);

# shutdown
$node_subscriber->stop('fast');
$node_publisher->stop('fast');

done_testing();
