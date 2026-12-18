
# Copyright (c) 2026, PostgreSQL Global Development Group

# Test that invalidating the logical replication relation map marks every
# entry for a renamed local table as invalid, not only the first one found.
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

# Swap the names of tables a and b on the subscriber only.
my $swap = q{
	BEGIN;
	ALTER TABLE a RENAME TO tmp;
	ALTER TABLE b RENAME TO a;
	ALTER TABLE tmp RENAME TO b;
	COMMIT;
};

# After the first swap, a change for just one table makes its relation map
# entry valid again, while the entry for the other table keeps the same,
# now stale, local OID.  Swapping back then invalidates that OID, and the
# invalidation callback must reach both entries.  Which entry is found first
# depends on hash table order, so change each table in turn, each in its own
# database.
foreach my $changed ('a', 'b')
{
	my $other = $changed eq 'a' ? 'b' : 'a';
	my $db = "db_$changed";
	my $subname = "sub_$changed";

	$node_publisher->safe_psql('postgres', "CREATE DATABASE $db");
	$node_subscriber->safe_psql('postgres', "CREATE DATABASE $db");
	foreach my $node ($node_publisher, $node_subscriber)
	{
		$node->safe_psql($db,
			"CREATE TABLE a (v text); CREATE TABLE b (v text)");
	}
	$node_publisher->safe_psql($db, "CREATE PUBLICATION pub FOR TABLE a, b");
	$node_subscriber->safe_psql($db,
			"CREATE SUBSCRIPTION $subname CONNECTION '"
		  . $node_publisher->connstr
		  . " dbname=$db' PUBLICATION pub");
	$node_subscriber->wait_for_subscription_sync($node_publisher, $subname,
		$db);

	# Make the apply worker cache both tables.
	$node_publisher->safe_psql($db,
		"INSERT INTO a VALUES ('init'); INSERT INTO b VALUES ('init')");
	$node_publisher->wait_for_catchup($subname);

	# Swap the names, and change only one table.
	$node_subscriber->safe_psql($db, $swap);
	$node_publisher->safe_psql($db,
		"INSERT INTO $changed VALUES ('swapped')");
	$node_publisher->wait_for_catchup($subname);

	# Swap them back, and change the same table again.
	$node_subscriber->safe_psql($db, $swap);
	$node_publisher->safe_psql($db, "INSERT INTO $changed VALUES ('final')");
	$node_publisher->wait_for_catchup($subname);

	is( $node_subscriber->safe_psql(
			$db, "SELECT count(*) FROM $changed WHERE v = 'final'"),
		'1',
		"change is applied to table $changed after renames");
	is( $node_subscriber->safe_psql(
			$db, "SELECT count(*) FROM $other WHERE v = 'final'"),
		'0',
		"change is not applied to table $other after renames");
}

$node_publisher->stop;
$node_subscriber->stop;

done_testing();
