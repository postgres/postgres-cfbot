
# Copyright (c) 2021-2026, PostgreSQL Global Development Group

# Tests for ALTER SUBSCRIPTION ... REFRESH TABLE, which re-copies one or more
# already-subscribed tables on the subscriber without touching publication
# membership or other tables.  The first version requires the subscription
# to be disabled.
use strict;
use warnings FATAL => 'all';
use PostgreSQL::Test::Cluster;
use PostgreSQL::Test::Utils;
use Test::More;

# Initialize publisher and subscriber nodes
my $node_publisher = PostgreSQL::Test::Cluster->new('publisher');
$node_publisher->init(allows_streaming => 'logical');
$node_publisher->start;

my $node_subscriber = PostgreSQL::Test::Cluster->new('subscriber');
# Logical decoding on the subscriber too, so that the two-way case further
# down can publish back to the publisher.
$node_subscriber->init(allows_streaming => 'logical');
$node_subscriber->append_conf('postgresql.conf',
	"max_prepared_transactions = 10");
# Several subscriptions coexist below, each needing an apply worker plus table
# synchronization workers.
$node_subscriber->append_conf('postgresql.conf',
	"max_logical_replication_workers = 12");
$node_subscriber->start;

my $publisher_connstr = $node_publisher->connstr . ' dbname=postgres';

# Preexisting content on the publisher: two published tables.
$node_publisher->safe_psql(
	'postgres', qq(
	CREATE TABLE tab_res   (a int primary key, b text);
	CREATE TABLE tab_other (a int primary key, b text);
	INSERT INTO tab_res   SELECT g, 'p' || g FROM generate_series(1, 100) g;
	INSERT INTO tab_other SELECT g, 'q' || g FROM generate_series(1, 100) g;
	CREATE PUBLICATION tap_pub FOR TABLE tab_res, tab_other;
));

# Matching structure on the subscriber, plus objects used for error cases.
$node_subscriber->safe_psql(
	'postgres', qq(
	CREATE TABLE tab_res   (a int primary key, b text);
	CREATE TABLE tab_other (a int primary key, b text);
	CREATE TABLE tab_local (a int primary key);
	CREATE SEQUENCE seq_local;
));

$node_subscriber->safe_psql('postgres',
	"CREATE SUBSCRIPTION tap_sub CONNECTION '$publisher_connstr' PUBLICATION tap_pub"
);

# Wait for initial sync of both tables.
$node_subscriber->wait_for_subscription_sync($node_publisher, 'tap_sub');

is($node_subscriber->safe_psql('postgres', "SELECT count(*) FROM tab_res"),
	'100', 'initial sync of tab_res');
is( $node_subscriber->safe_psql('postgres', "SELECT count(*) FROM tab_other"),
	'100',
	'initial sync of tab_other');

# A small helper: run SQL expected to fail, and check the error message.
sub refresh_should_fail
{
	my ($sql, $pattern, $desc) = @_;
	my ($ret, $stdout, $stderr) = ('', '', '');
	$ret = $node_subscriber->psql(
		'postgres', $sql,
		stdout => \$stdout,
		stderr => \$stderr);
	ok($ret != 0 && $stderr =~ /$pattern/, $desc)
	  or diag("got ret=$ret stderr=$stderr");
}

# REFRESH TABLE is not allowed while the subscription is enabled.
refresh_should_fail(
	"ALTER SUBSCRIPTION tap_sub REFRESH TABLE tab_res",
	qr/not allowed for enabled subscriptions/,
	'REFRESH TABLE rejected while enabled');

# Disable the subscription and wait for its workers to stop.
$node_subscriber->safe_psql('postgres', "ALTER SUBSCRIPTION tap_sub DISABLE");
$node_subscriber->poll_query_until('postgres',
	"SELECT count(*) = 0 FROM pg_stat_subscription WHERE subname = 'tap_sub' AND pid IS NOT NULL"
) or die "Timed out waiting for subscription workers to stop";

# A table that is not part of the subscription is rejected.
refresh_should_fail(
	"ALTER SUBSCRIPTION tap_sub REFRESH TABLE tab_local",
	qr/The table is not part of subscription "tap_sub"/,
	'REFRESH TABLE rejected for table not in subscription');

# A sequence cannot be refreshed as a table.
refresh_should_fail(
	"ALTER SUBSCRIPTION tap_sub REFRESH TABLE seq_local",
	qr/cannot refresh sequence/,
	'REFRESH TABLE rejected for a sequence');

# The command cannot run inside a transaction block.
refresh_should_fail(
	"BEGIN; ALTER SUBSCRIPTION tap_sub REFRESH TABLE tab_res;",
	qr/cannot run inside a transaction block/,
	'REFRESH TABLE rejected inside a transaction block');

# All-or-nothing: a list containing one bad table aborts the whole command and
# leaves the valid table untouched.
refresh_should_fail(
	"ALTER SUBSCRIPTION tap_sub REFRESH TABLE tab_res, tab_local",
	qr/The table is not part of subscription "tap_sub"/,
	'REFRESH TABLE with a bad table in the list is rejected');
# A table that was not reset is READY, or SYNCDONE if the apply worker had
# not yet promoted it when the subscription was disabled; both are what
# wait_for_subscription_sync() waits for, and only 'i' means reset.
like(
	$node_subscriber->safe_psql(
		'postgres',
		"SELECT srsubstate FROM pg_subscription_rel r JOIN pg_class c ON c.oid = r.srrelid WHERE c.relname = 'tab_res'"
	),
	qr/^[rs]$/,
	'valid table not reset when another table in the list is invalid');

# Introduce drift on the subscriber, only in tab_res.
$node_subscriber->safe_psql(
	'postgres', qq(
	DELETE FROM tab_res WHERE a <= 40;
	UPDATE tab_res SET b = 'CORRUPT' WHERE a = 60;
));
is($node_subscriber->safe_psql('postgres', "SELECT count(*) FROM tab_res"),
	'60', 'drift introduced in tab_res');

# Record the pre-refresh state of the other table.
my $other_state_before = $node_subscriber->safe_psql('postgres',
	"SELECT srsubstate FROM pg_subscription_rel r JOIN pg_class c ON c.oid = r.srrelid WHERE c.relname = 'tab_other'"
);
like($other_state_before, qr/^[rs]$/, 'tab_other is synced before refresh');

# Resync just tab_res.
$node_subscriber->safe_psql('postgres',
	"ALTER SUBSCRIPTION tap_sub REFRESH TABLE tab_res");

# Only tab_res is reset to init; tab_other is untouched; local copy truncated.
is( $node_subscriber->safe_psql(
		'postgres',
		"SELECT srsubstate FROM pg_subscription_rel r JOIN pg_class c ON c.oid = r.srrelid WHERE c.relname = 'tab_res'"
	),
	'i',
	'tab_res reset to init state');
is( $node_subscriber->safe_psql(
		'postgres',
		"SELECT srsubstate FROM pg_subscription_rel r JOIN pg_class c ON c.oid = r.srrelid WHERE c.relname = 'tab_other'"
	),
	$other_state_before,
	'tab_other left untouched (state unchanged)');
is($node_subscriber->safe_psql('postgres', "SELECT count(*) FROM tab_res"),
	'0', 'tab_res truncated locally by REFRESH while disabled');

# Re-enable and wait for the single table to re-copy.
$node_subscriber->safe_psql('postgres', "ALTER SUBSCRIPTION tap_sub ENABLE");
$node_subscriber->wait_for_subscription_sync($node_publisher, 'tap_sub');

is($node_subscriber->safe_psql('postgres', "SELECT count(*) FROM tab_res"),
	'100', 'tab_res re-copied after enable');
is( $node_subscriber->safe_psql(
		'postgres', "SELECT b FROM tab_res WHERE a = 60"),
	'p60',
	'tab_res corruption repaired by resync');

# Full content matches the publisher.
my $pub_md5 = $node_publisher->safe_psql('postgres',
	"SELECT md5(string_agg(a || ':' || b, ',' ORDER BY a)) FROM tab_res");
my $sub_md5 = $node_subscriber->safe_psql('postgres',
	"SELECT md5(string_agg(a || ':' || b, ',' ORDER BY a)) FROM tab_res");
is($sub_md5, $pub_md5, 'tab_res matches publisher after resync');

# tab_other was never disturbed.
is( $node_subscriber->safe_psql('postgres', "SELECT count(*) FROM tab_other"),
	'100',
	'tab_other intact throughout');

# Ongoing replication still works for the resynced table.
$node_publisher->safe_psql('postgres',
	"INSERT INTO tab_res VALUES (101, 'p101')");
$node_publisher->wait_for_catchup('tap_sub');
is( $node_subscriber->safe_psql(
		'postgres', "SELECT count(*) FROM tab_res WHERE a = 101"),
	'1',
	'streaming resumes on resynced table');

# Multiple tables can be resynced in a single command.  Disable, drift both
# tables, and refresh them together.
$node_subscriber->safe_psql('postgres', "ALTER SUBSCRIPTION tap_sub DISABLE");
$node_subscriber->poll_query_until('postgres',
	"SELECT count(*) = 0 FROM pg_stat_subscription WHERE subname = 'tap_sub' AND pid IS NOT NULL"
) or die "Timed out waiting for subscription workers to stop";

$node_subscriber->safe_psql(
	'postgres', qq(
	DELETE FROM tab_res   WHERE a <= 20;
	DELETE FROM tab_other WHERE a <= 20;
));

$node_subscriber->safe_psql('postgres',
	"ALTER SUBSCRIPTION tap_sub REFRESH TABLE tab_res, tab_other");

# Both listed tables are reset to init and truncated locally.
is( $node_subscriber->safe_psql(
		'postgres',
		"SELECT string_agg(srsubstate, ',' ORDER BY c.relname) FROM pg_subscription_rel r JOIN pg_class c ON c.oid = r.srrelid WHERE c.relname IN ('tab_other', 'tab_res')"
	),
	'i,i',
	'both listed tables reset to init state');
is( $node_subscriber->safe_psql(
		'postgres',
		"SELECT (SELECT count(*) FROM tab_res) + (SELECT count(*) FROM tab_other)"
	),
	'0',
	'both listed tables truncated locally');

# Re-enable and wait for both tables to re-copy.
$node_subscriber->safe_psql('postgres', "ALTER SUBSCRIPTION tap_sub ENABLE");
$node_subscriber->wait_for_subscription_sync($node_publisher, 'tap_sub');

my $pub_res = $node_publisher->safe_psql('postgres',
	"SELECT md5(string_agg(a || ':' || b, ',' ORDER BY a)) FROM tab_res");
my $sub_res = $node_subscriber->safe_psql('postgres',
	"SELECT md5(string_agg(a || ':' || b, ',' ORDER BY a)) FROM tab_res");
is($sub_res, $pub_res, 'tab_res matches publisher after multi-table resync');

my $pub_oth = $node_publisher->safe_psql('postgres',
	"SELECT md5(string_agg(a || ':' || b, ',' ORDER BY a)) FROM tab_other");
my $sub_oth = $node_subscriber->safe_psql('postgres',
	"SELECT md5(string_agg(a || ':' || b, ',' ORDER BY a)) FROM tab_other");
is($sub_oth, $pub_oth,
	'tab_other matches publisher after multi-table resync');

# A partitioned table holds no data itself, so refreshing it has to truncate
# its partitions as well.
$node_publisher->safe_psql(
	'postgres', qq(
	CREATE TABLE tab_part (a int primary key, b text) PARTITION BY RANGE (a);
	CREATE TABLE tab_part_1 PARTITION OF tab_part FOR VALUES FROM (1) TO (51);
	CREATE TABLE tab_part_2 PARTITION OF tab_part FOR VALUES FROM (51) TO (101);
	INSERT INTO tab_part SELECT g, 'r' || g FROM generate_series(1, 100) g;
	CREATE PUBLICATION tap_pub_part FOR TABLE tab_part
		WITH (publish_via_partition_root = true);
));

$node_subscriber->safe_psql(
	'postgres', qq(
	CREATE TABLE tab_part (a int primary key, b text) PARTITION BY RANGE (a);
	CREATE TABLE tab_part_1 PARTITION OF tab_part FOR VALUES FROM (1) TO (51);
	CREATE TABLE tab_part_2 PARTITION OF tab_part FOR VALUES FROM (51) TO (101);
));

$node_subscriber->safe_psql('postgres',
	"CREATE SUBSCRIPTION tap_sub_part CONNECTION '$publisher_connstr' PUBLICATION tap_pub_part"
);
$node_subscriber->wait_for_subscription_sync($node_publisher, 'tap_sub_part');

is( $node_subscriber->safe_psql('postgres', "SELECT count(*) FROM tab_part"),
	'100',
	'initial sync of partitioned table');

# Publishing via the root means the subscription tracks the root, not the
# individual partitions.
is( $node_subscriber->safe_psql(
		'postgres',
		"SELECT string_agg(c.relname, ',' ORDER BY c.relname) FROM pg_subscription_rel r JOIN pg_class c ON c.oid = r.srrelid JOIN pg_subscription s ON s.oid = r.srsubid WHERE s.subname = 'tap_sub_part'"
	),
	'tab_part',
	'subscription tracks the partitioned root');

$node_subscriber->safe_psql('postgres',
	"ALTER SUBSCRIPTION tap_sub_part DISABLE");
$node_subscriber->poll_query_until('postgres',
	"SELECT count(*) = 0 FROM pg_stat_subscription WHERE subname = 'tap_sub_part' AND pid IS NOT NULL"
) or die "Timed out waiting for subscription workers to stop";

$node_subscriber->safe_psql('postgres', "DELETE FROM tab_part WHERE a <= 30");

$node_subscriber->safe_psql('postgres',
	"ALTER SUBSCRIPTION tap_sub_part REFRESH TABLE tab_part");

is( $node_subscriber->safe_psql(
		'postgres',
		"SELECT (SELECT count(*) FROM tab_part_1) + (SELECT count(*) FROM tab_part_2)"
	),
	'0',
	'partitions truncated by REFRESH TABLE on the partitioned root');

$node_subscriber->safe_psql('postgres',
	"ALTER SUBSCRIPTION tap_sub_part ENABLE");
$node_subscriber->wait_for_subscription_sync($node_publisher, 'tap_sub_part');

my $pub_part = $node_publisher->safe_psql('postgres',
	"SELECT md5(string_agg(a || ':' || b, ',' ORDER BY a)) FROM tab_part");
my $sub_part = $node_subscriber->safe_psql('postgres',
	"SELECT md5(string_agg(a || ':' || b, ',' ORDER BY a)) FROM tab_part");
is($sub_part, $pub_part, 'partitioned table matches publisher after resync');

# Without publish_via_partition_root it is the partitions that are tracked, not
# the root, so naming the root should point the user at them.
$node_publisher->safe_psql(
	'postgres', qq(
	CREATE TABLE tab_leaf (a int primary key, b text) PARTITION BY RANGE (a);
	CREATE TABLE tab_leaf_1 PARTITION OF tab_leaf FOR VALUES FROM (1) TO (51);
	CREATE TABLE tab_leaf_2 PARTITION OF tab_leaf FOR VALUES FROM (51) TO (101);
	INSERT INTO tab_leaf SELECT g, 's' || g FROM generate_series(1, 100) g;
	CREATE PUBLICATION tap_pub_leaf FOR TABLE tab_leaf;
));
$node_subscriber->safe_psql(
	'postgres', qq(
	CREATE TABLE tab_leaf (a int primary key, b text) PARTITION BY RANGE (a);
	CREATE TABLE tab_leaf_1 PARTITION OF tab_leaf FOR VALUES FROM (1) TO (51);
	CREATE TABLE tab_leaf_2 PARTITION OF tab_leaf FOR VALUES FROM (51) TO (101);
));
$node_subscriber->safe_psql('postgres',
	"CREATE SUBSCRIPTION tap_sub_leaf CONNECTION '$publisher_connstr' PUBLICATION tap_pub_leaf"
);
$node_subscriber->wait_for_subscription_sync($node_publisher, 'tap_sub_leaf');

is( $node_subscriber->safe_psql(
		'postgres',
		"SELECT string_agg(c.relname, ',' ORDER BY c.relname) FROM pg_subscription_rel r JOIN pg_class c ON c.oid = r.srrelid JOIN pg_subscription s ON s.oid = r.srsubid WHERE s.subname = 'tap_sub_leaf'"
	),
	'tab_leaf_1,tab_leaf_2',
	'without publish_via_partition_root the partitions are tracked');

$node_subscriber->safe_psql('postgres',
	"ALTER SUBSCRIPTION tap_sub_leaf DISABLE");
$node_subscriber->poll_query_until('postgres',
	"SELECT count(*) = 0 FROM pg_stat_subscription WHERE subname = 'tap_sub_leaf' AND pid IS NOT NULL"
) or die "Timed out waiting for subscription workers to stop";

my ($lret, $lout, $lerr) = ('', '', '');
$lret = $node_subscriber->psql(
	'postgres',
	"ALTER SUBSCRIPTION tap_sub_leaf REFRESH TABLE tab_leaf",
	stdout => \$lout,
	stderr => \$lerr);
ok( $lret != 0
	  && $lerr =~ /The table is not part of subscription/
	  && $lerr =~ /partitions individually/,
	'naming an untracked partitioned root points at its partitions'
) or diag("got ret=$lret stderr=$lerr");

# Refreshing one partition must leave the sibling partitions alone.
$node_subscriber->safe_psql('postgres',
	"ALTER SUBSCRIPTION tap_sub_leaf REFRESH TABLE tab_leaf_1");
is( $node_subscriber->safe_psql(
		'postgres',
		"SELECT (SELECT count(*) FROM tab_leaf_1) || '/' || (SELECT count(*) FROM tab_leaf_2)"
	),
	'0/50',
	'refreshing one partition leaves its siblings alone');

$node_subscriber->safe_psql('postgres',
	"ALTER SUBSCRIPTION tap_sub_leaf ENABLE");
$node_subscriber->wait_for_subscription_sync($node_publisher, 'tap_sub_leaf');
is( $node_subscriber->safe_psql('postgres', "SELECT count(*) FROM tab_leaf"),
	'100',
	'refreshed partition re-copied after enable');

# Refreshing an inheritance parent must not discard its children.  A child is an
# independent relation: it may be a subscription member in its own right, in
# which case truncating it here would leave rows that nothing copies back.
$node_publisher->safe_psql(
	'postgres', qq(
	CREATE TABLE tab_inh_p (a int, b text);
	CREATE TABLE tab_inh_c (a int, b text) INHERITS (tab_inh_p);
	INSERT INTO tab_inh_p VALUES (1, 'parent1'), (2, 'parent2');
	INSERT INTO tab_inh_c VALUES (101, 'child1'), (102, 'child2');
	CREATE PUBLICATION tap_pub_inh FOR TABLE tab_inh_p, tab_inh_c;
));
$node_subscriber->safe_psql(
	'postgres', qq(
	CREATE TABLE tab_inh_p (a int, b text);
	CREATE TABLE tab_inh_c (a int, b text) INHERITS (tab_inh_p);
));
$node_subscriber->safe_psql('postgres',
	"CREATE SUBSCRIPTION tap_sub_inh CONNECTION '$publisher_connstr' PUBLICATION tap_pub_inh"
);
$node_subscriber->wait_for_subscription_sync($node_publisher, 'tap_sub_inh');

is( $node_subscriber->safe_psql(
		'postgres', "SELECT count(*) FROM ONLY tab_inh_p"),
	'2',
	'inheritance parent synced');
is( $node_subscriber->safe_psql('postgres', "SELECT count(*) FROM tab_inh_c"),
	'2',
	'inheritance child synced');

$node_subscriber->safe_psql('postgres',
	"ALTER SUBSCRIPTION tap_sub_inh DISABLE");
$node_subscriber->poll_query_until('postgres',
	"SELECT count(*) = 0 FROM pg_stat_subscription WHERE subname = 'tap_sub_inh' AND pid IS NOT NULL"
) or die "Timed out waiting for subscription workers to stop";

$node_subscriber->safe_psql('postgres',
	"ALTER SUBSCRIPTION tap_sub_inh REFRESH TABLE tab_inh_p");

# Only the parent's own rows are discarded, and only the parent is reset.
is( $node_subscriber->safe_psql(
		'postgres', "SELECT count(*) FROM ONLY tab_inh_p"),
	'0',
	'inheritance parent truncated by REFRESH TABLE');
is( $node_subscriber->safe_psql('postgres', "SELECT count(*) FROM tab_inh_c"),
	'2',
	'inheritance child left intact by REFRESH TABLE');
like(
	$node_subscriber->safe_psql(
		"postgres",
		"SELECT string_agg(c.relname || '=' || r.srsubstate::text, ',' ORDER BY c.relname) FROM pg_subscription_rel r JOIN pg_class c ON c.oid = r.srrelid JOIN pg_subscription s ON s.oid = r.srsubid WHERE s.subname = 'tap_sub_inh'"
	),
	qr/^tab_inh_c=[rs],tab_inh_p=i$/,
	'only the named inheritance parent is reset');

$node_subscriber->safe_psql('postgres',
	"ALTER SUBSCRIPTION tap_sub_inh ENABLE");
$node_subscriber->wait_for_subscription_sync($node_publisher, 'tap_sub_inh');

# The child must still hold its rows: nothing would have copied them back.
is( $node_subscriber->safe_psql(
		'postgres', "SELECT count(*) FROM ONLY tab_inh_p"),
	'2',
	'inheritance parent re-copied after enable');
is( $node_subscriber->safe_psql('postgres', "SELECT count(*) FROM tab_inh_c"),
	'2',
	'inheritance child not lost by refreshing the parent');

# Naming both refreshes both.
$node_subscriber->safe_psql('postgres',
	"ALTER SUBSCRIPTION tap_sub_inh DISABLE");
$node_subscriber->poll_query_until('postgres',
	"SELECT count(*) = 0 FROM pg_stat_subscription WHERE subname = 'tap_sub_inh' AND pid IS NOT NULL"
) or die "Timed out waiting for subscription workers to stop";
$node_subscriber->safe_psql('postgres',
	"ALTER SUBSCRIPTION tap_sub_inh REFRESH TABLE tab_inh_p, tab_inh_c");
is( $node_subscriber->safe_psql('postgres', "SELECT count(*) FROM tab_inh_p"),
	'0',
	'naming parent and child discards both');
$node_subscriber->safe_psql('postgres',
	"ALTER SUBSCRIPTION tap_sub_inh ENABLE");
$node_subscriber->wait_for_subscription_sync($node_publisher, 'tap_sub_inh');
is( $node_subscriber->safe_psql(
		'postgres', "SELECT count(*) FROM ONLY tab_inh_p"),
	'2',
	'parent re-copied after refreshing both');
is( $node_subscriber->safe_psql('postgres', "SELECT count(*) FROM tab_inh_c"),
	'2',
	'child re-copied after refreshing both');

# An inheritance parent does not route rows into its children, so another
# subscription tracking only the parent must not block refreshing the child.
# The ancestor test has to be restricted to partitions for this: pg_inherits
# records inheritance and partitioning alike, so walking it unconditionally
# would report the inheritance parent as a feeder of the child.
$node_publisher->safe_psql('postgres',
	"CREATE PUBLICATION tap_pub_inh_ponly FOR TABLE ONLY tab_inh_p");
$node_subscriber->safe_psql('postgres',
	"CREATE SUBSCRIPTION tap_sub_inh_ponly CONNECTION '$publisher_connstr' PUBLICATION tap_pub_inh_ponly WITH (copy_data = false, enabled = false, create_slot = false, slot_name = NONE)"
);
$node_subscriber->safe_psql('postgres',
	"ALTER SUBSCRIPTION tap_sub_inh DISABLE");
$node_subscriber->poll_query_until('postgres',
	"SELECT count(*) = 0 FROM pg_stat_subscription WHERE subname = 'tap_sub_inh' AND pid IS NOT NULL"
) or die "Timed out waiting for subscription workers to stop";

$node_subscriber->safe_psql('postgres',
	"ALTER SUBSCRIPTION tap_sub_inh REFRESH TABLE tab_inh_c");
is( $node_subscriber->safe_psql(
		'postgres',
		"SELECT r.srsubstate FROM pg_subscription_rel r JOIN pg_class c ON c.oid = r.srrelid JOIN pg_subscription s ON s.oid = r.srsubid WHERE s.subname = 'tap_sub_inh' AND c.relname = 'tab_inh_c'"
	),
	'i',
	'inheritance child can be refreshed when another subscription tracks only the parent'
);

$node_subscriber->safe_psql('postgres',
	"DROP SUBSCRIPTION tap_sub_inh_ponly");
$node_publisher->safe_psql('postgres', "DROP PUBLICATION tap_pub_inh_ponly");

# Done with the subscriptions above; free their workers before adding more.
$node_subscriber->safe_psql('postgres', "DROP SUBSCRIPTION tap_sub");
$node_subscriber->safe_psql('postgres', "DROP SUBSCRIPTION tap_sub_part");
$node_subscriber->safe_psql('postgres', "DROP SUBSCRIPTION tap_sub_leaf");
$node_subscriber->safe_psql('postgres', "DROP SUBSCRIPTION tap_sub_inh");

# A subscription with origin = none does not want rows that originated
# elsewhere, but a copy cannot tell where a row came from, so CREATE
# SUBSCRIPTION and REFRESH PUBLICATION warn when they copy under that setting.
# They skip the tables the subscription already has, because those are kept
# current through WAL, where origins are known.  This command is the exception
# to that, since it puts an already-subscribed table back through a copy, so
# it has to warn about the tables it re-seeds.
#
# The warning fires when the publisher is itself subscribed to the table, so
# the publisher subscribes back to the subscriber here, giving the two-way
# arrangement origin = none exists for.  tab_org2 is in the same publication
# but is not subscribed back, and is there to check that the warning follows
# the tables actually re-copied.
my $subscriber_connstr = $node_subscriber->connstr . ' dbname=postgres';

$node_publisher->safe_psql(
	'postgres', qq(
	CREATE TABLE tab_org  (id int primary key);
	CREATE TABLE tab_org2 (id int primary key);
	INSERT INTO tab_org  SELECT generate_series(1, 10);
	INSERT INTO tab_org2 SELECT generate_series(1, 10);
	CREATE PUBLICATION tap_pub_org FOR TABLE tab_org, tab_org2;
));
$node_subscriber->safe_psql(
	'postgres', qq(
	CREATE TABLE tab_org  (id int primary key);
	CREATE TABLE tab_org2 (id int primary key);
	CREATE PUBLICATION tap_pub_org_back FOR TABLE tab_org;
));

# The publisher's own subscription to tab_org is what makes the rows on it
# carry an origin as far as the subscriber is concerned.
$node_publisher->safe_psql(
	'postgres', qq(
	CREATE SUBSCRIPTION tap_sub_org_back
	CONNECTION '$subscriber_connstr'
	PUBLICATION tap_pub_org_back
	WITH (origin = none, copy_data = off, enabled = false,
	      create_slot = false, slot_name = NONE);
));

my ($ret, $stdout, $stderr) = $node_subscriber->psql(
	'postgres', qq(
	CREATE SUBSCRIPTION tap_sub_org
	CONNECTION '$publisher_connstr'
	PUBLICATION tap_pub_org
	WITH (origin = none);
));
like(
	$stderr,
	qr/WARNING: ( [A-Z0-9]+:)? subscription "tap_sub_org" requested copy_data with origin = NONE but might copy data that had a different origin/,
	'CREATE SUBSCRIPTION warns when copying under origin = none');

$node_subscriber->wait_for_subscription_sync($node_publisher, 'tap_sub_org');
$node_subscriber->safe_psql('postgres',
	"ALTER SUBSCRIPTION tap_sub_org DISABLE");
$node_subscriber->poll_query_until('postgres',
	"SELECT count(*) = 0 FROM pg_stat_subscription WHERE subname = 'tap_sub_org' AND pid IS NOT NULL"
) or die "Timed out waiting for subscription workers to stop";

($ret, $stdout, $stderr) = $node_subscriber->psql('postgres',
	"ALTER SUBSCRIPTION tap_sub_org REFRESH TABLE tab_org");
is($ret, 0, 'REFRESH TABLE succeeds under origin = none');
like(
	$stderr,
	qr/WARNING: ( [A-Z0-9]+:)? subscription "tap_sub_org" requested copy_data with origin = NONE but might copy data that had a different origin/,
	'REFRESH TABLE warns about re-copying a table that has another origin');

# tab_org2 is not written by any other subscription, so re-seeding it says
# nothing about origins.
($ret, $stdout, $stderr) = $node_subscriber->psql('postgres',
	"ALTER SUBSCRIPTION tap_sub_org REFRESH TABLE tab_org2");
is($ret, 0, 'REFRESH TABLE succeeds for a table with no other origin');
unlike(
	$stderr,
	qr/requested copy_data with origin = NONE/,
	'REFRESH TABLE does not warn for a table no other subscription writes');

$node_subscriber->safe_psql('postgres',
	"ALTER SUBSCRIPTION tap_sub_org ENABLE");
$node_subscriber->wait_for_subscription_sync($node_publisher, 'tap_sub_org');
is($node_subscriber->safe_psql('postgres', "SELECT count(*) FROM tab_org"),
	'10', 'the re-seeded table is copied back under origin = none');

$node_publisher->safe_psql('postgres', "DROP SUBSCRIPTION tap_sub_org_back");
$node_subscriber->safe_psql('postgres', "DROP SUBSCRIPTION tap_sub_org");
$node_subscriber->safe_psql('postgres', "DROP PUBLICATION tap_pub_org_back");
$node_publisher->safe_psql('postgres', "DROP PUBLICATION tap_pub_org");

# The truncate this command performs is attributed to the subscription's own
# origin, the same one the apply worker would have used had the truncate
# arrived from the publisher.  A node subscribed to this one with
# origin = none therefore receives neither half of the resync, where before it
# received the discard but not the re-copy, which carries an origin of its own.
#
# tab_bidi is replicated both ways, the arrangement where this matters most:
# there, the node the truncate would reach is the very node the re-copy reads
# from, so letting it through empties both.
$node_publisher->safe_psql(
	'postgres', qq(
	CREATE TABLE tab_bidi (id int primary key);
	INSERT INTO tab_bidi SELECT generate_series(1, 10);
	CREATE PUBLICATION tap_pub_bidi FOR TABLE tab_bidi;
));
$node_subscriber->safe_psql(
	'postgres', qq(
	CREATE TABLE tab_bidi (id int primary key);
	CREATE PUBLICATION tap_pub_bidi_back FOR TABLE tab_bidi;
));
$node_subscriber->safe_psql(
	'postgres', qq(
	CREATE SUBSCRIPTION tap_sub_bidi CONNECTION '$publisher_connstr'
		PUBLICATION tap_pub_bidi WITH (origin = none);
));
$node_subscriber->wait_for_subscription_sync($node_publisher, 'tap_sub_bidi');
$node_publisher->safe_psql(
	'postgres', qq(
	CREATE SUBSCRIPTION tap_sub_bidi_back CONNECTION '$subscriber_connstr'
		PUBLICATION tap_pub_bidi_back WITH (origin = none, copy_data = false);
));
$node_publisher->wait_for_subscription_sync($node_subscriber,
	'tap_sub_bidi_back');

$node_subscriber->safe_psql('postgres',
	"ALTER SUBSCRIPTION tap_sub_bidi DISABLE");
$node_subscriber->poll_query_until('postgres',
	"SELECT count(*) = 0 FROM pg_stat_subscription WHERE subname = 'tap_sub_bidi' AND pid IS NOT NULL"
) or die "Timed out waiting for subscription workers to stop";

# The command and the checks that follow it share one session, because the
# origin is per-session state that must not outlive the statement that set it:
# every later write in the session would be attributed to the subscription,
# and silently dropped by any subscriber using origin = none.
my $bidi_psql =
  $node_subscriber->background_psql('postgres', on_error_stop => 0);
is($bidi_psql->query('SELECT pg_replication_origin_session_is_setup()'),
	'f', 'no origin is set before the command');
my ($bidi_out, $bidi_ret) =
  $bidi_psql->query("ALTER SUBSCRIPTION tap_sub_bidi REFRESH TABLE tab_bidi");
unlike($bidi_psql->{stderr}, qr/ERROR/,
	'REFRESH TABLE succeeds on a table replicated both ways');
$bidi_psql->{stderr} = '';
is($bidi_psql->query('SELECT pg_replication_origin_session_is_setup()'),
	'f', 'the origin set for the truncate does not outlive the command');

# Catching the other node up means a replicated truncate would have arrived.
$node_subscriber->wait_for_catchup('tap_sub_bidi_back');
is( $node_publisher->safe_psql('postgres', "SELECT count(*) FROM tab_bidi"),
	'10',
	'the truncate is not replicated to a subscriber using origin = none');

$node_subscriber->safe_psql('postgres',
	"ALTER SUBSCRIPTION tap_sub_bidi ENABLE");
$node_subscriber->wait_for_subscription_sync($node_publisher, 'tap_sub_bidi');
is( $node_subscriber->safe_psql('postgres', "SELECT count(*) FROM tab_bidi"),
	'10',
	'the re-copy finds the other node still holding the rows');

# The same has to hold when the command fails part way through, which a
# BEFORE TRUNCATE trigger that raises arranges from inside the truncate
# itself.
$node_subscriber->safe_psql('postgres',
	"ALTER SUBSCRIPTION tap_sub_bidi DISABLE");
$node_subscriber->poll_query_until('postgres',
	"SELECT count(*) = 0 FROM pg_stat_subscription WHERE subname = 'tap_sub_bidi' AND pid IS NOT NULL"
) or die "Timed out waiting for subscription workers to stop";
$node_subscriber->safe_psql(
	'postgres', qq(
	CREATE FUNCTION refuse_truncate() RETURNS trigger LANGUAGE plpgsql
		AS \$\$ BEGIN RAISE EXCEPTION 'truncate refused'; END \$\$;
	CREATE TRIGGER tab_bidi_refuse BEFORE TRUNCATE ON tab_bidi
		FOR EACH STATEMENT EXECUTE FUNCTION refuse_truncate();
));

($bidi_out, $bidi_ret) =
  $bidi_psql->query("ALTER SUBSCRIPTION tap_sub_bidi REFRESH TABLE tab_bidi");
like(
	$bidi_psql->{stderr},
	qr/truncate refused/,
	'the command fails inside the truncate');
$bidi_psql->{stderr} = '';
is($bidi_psql->query('SELECT pg_replication_origin_session_is_setup()'),
	'f', 'the origin is restored when the command fails');
is( $node_subscriber->safe_psql(
		'postgres', qq(
	SELECT srsubstate FROM pg_subscription_rel
	  WHERE srrelid = 'tab_bidi'::regclass
)),
	'r',
	'the failed command leaves the relation as it found it');

# Triggers fire on the truncate as they would on TRUNCATE, in the session
# that issued the command, and that session may have a replication origin of
# its own.  The command has to leave that origin alone, and must not be upset
# by whatever the triggers do with it, or by subtransactions they roll back.
$node_subscriber->safe_psql(
	'postgres', qq(
	DROP TRIGGER tab_bidi_refuse ON tab_bidi;
	SELECT pg_replication_origin_create('regress_refresh_origin');
));
my $bidi_pid = $bidi_psql->query('SELECT pg_backend_pid()');
$bidi_psql->query(
	"SELECT pg_replication_origin_session_setup('regress_refresh_origin')");
$bidi_psql->query("ALTER SUBSCRIPTION tap_sub_bidi REFRESH TABLE tab_bidi");
unlike($bidi_psql->{stderr}, qr/ERROR/,
	'REFRESH TABLE succeeds in a session with its own origin');
$bidi_psql->{stderr} = '';
is($bidi_psql->query('SELECT pg_replication_origin_session_is_setup()'),
	't', 'the session keeps its own origin');

$node_subscriber->safe_psql(
	'postgres', qq(
	CREATE FUNCTION reset_origin() RETURNS trigger LANGUAGE plpgsql
		AS \$\$ BEGIN PERFORM pg_replication_origin_session_reset(); RETURN NULL; END \$\$;
	CREATE TRIGGER tab_bidi_reset BEFORE TRUNCATE ON tab_bidi
		FOR EACH STATEMENT EXECUTE FUNCTION reset_origin();
));
$bidi_psql->query("ALTER SUBSCRIPTION tap_sub_bidi REFRESH TABLE tab_bidi");
unlike($bidi_psql->{stderr}, qr/ERROR/,
	'REFRESH TABLE succeeds when a trigger resets the session origin');
$bidi_psql->{stderr} = '';
is($bidi_psql->query('SELECT pg_backend_pid()'),
	$bidi_pid, 'the session survives a trigger resetting its origin');

$node_subscriber->safe_psql(
	'postgres', qq(
	DROP TRIGGER tab_bidi_reset ON tab_bidi;
	CREATE TABLE refresh_audit (tab text primary key);
	INSERT INTO refresh_audit VALUES ('tab_bidi');
	CREATE FUNCTION audit_truncate() RETURNS trigger LANGUAGE plpgsql
		AS \$\$ BEGIN
			INSERT INTO refresh_audit VALUES (TG_TABLE_NAME);
			RETURN NULL;
		EXCEPTION WHEN unique_violation THEN
			RETURN NULL;
		END \$\$;
	CREATE TRIGGER tab_bidi_audit AFTER TRUNCATE ON tab_bidi
		FOR EACH STATEMENT EXECUTE FUNCTION audit_truncate();
));
$bidi_psql->query("ALTER SUBSCRIPTION tap_sub_bidi REFRESH TABLE tab_bidi");
unlike($bidi_psql->{stderr}, qr/ERROR/,
	'REFRESH TABLE succeeds when a trigger rolls back a subtransaction');
$bidi_psql->{stderr} = '';
is($bidi_psql->query('SELECT pg_backend_pid()'),
	$bidi_pid,
	'the session survives a trigger rolling back a subtransaction');

# None of that changed what the truncate is attributed to.
$node_subscriber->wait_for_catchup('tap_sub_bidi_back');
is($node_publisher->safe_psql('postgres', "SELECT count(*) FROM tab_bidi"),
	'10', 'the truncate is still not replicated to origin = none');

# A session terminated while a trigger runs exits without its abort tripping
# over the origin.
$node_subscriber->safe_psql(
	'postgres', qq(
	DROP TRIGGER tab_bidi_audit ON tab_bidi;
	CREATE FUNCTION slow_truncate() RETURNS trigger LANGUAGE plpgsql
		AS \$\$ BEGIN PERFORM pg_sleep($PostgreSQL::Test::Utils::timeout_default); RETURN NULL; END \$\$;
	CREATE TRIGGER tab_bidi_slow BEFORE TRUNCATE ON tab_bidi
		FOR EACH STATEMENT EXECUTE FUNCTION slow_truncate();
));
my $bidi_log_offset = -s $node_subscriber->logfile;
$bidi_psql->query_until(qr/slow_fired/,
	"\\echo slow_fired\nALTER SUBSCRIPTION tap_sub_bidi REFRESH TABLE tab_bidi;\n"
);
# pg_sleep() is parallel safe, so under debug_parallel_query the trigger
# sleeps in a parallel worker while the session waits for that worker.  Look
# for the sleep in either.
$node_subscriber->poll_query_until('postgres',
	"SELECT count(*) > 0 FROM pg_stat_activity WHERE $bidi_pid IN (pid, leader_pid) AND wait_event = 'PgSleep'"
) or die "Timed out waiting for the truncate trigger to start";
$node_subscriber->safe_psql('postgres',
	"SELECT pg_terminate_backend($bidi_pid)");
$node_subscriber->poll_query_until('postgres',
	"SELECT count(*) = 0 FROM pg_stat_activity WHERE $bidi_pid IN (pid, leader_pid)"
) or die "Timed out waiting for the terminated session to exit";
ok( !$node_subscriber->log_contains(
		qr/was terminated by signal/,
		$bidi_log_offset),
	'a session terminated inside the truncate exits cleanly');
$bidi_psql->quit;

$node_publisher->safe_psql('postgres', "DROP SUBSCRIPTION tap_sub_bidi_back");
$node_subscriber->safe_psql('postgres', "DROP SUBSCRIPTION tap_sub_bidi");
$node_subscriber->safe_psql(
	'postgres', qq(
	DROP PUBLICATION tap_pub_bidi_back;
	DROP TRIGGER tab_bidi_slow ON tab_bidi;
	DROP FUNCTION refuse_truncate(), reset_origin(), audit_truncate(),
		slow_truncate();
	DROP TABLE refresh_audit;
	SELECT pg_replication_origin_drop('regress_refresh_origin');
));
$node_publisher->safe_psql('postgres', "DROP PUBLICATION tap_pub_bidi");

# A partitioned table and one of its partitions can both be members of the
# same subscription, when the publisher has them as independent tables and
# only the subscriber puts them in a hierarchy.  Naming the partition first
# then asks for the two to be locked in the opposite order to the one the rest
# of the system uses, which the command has to correct.
$node_publisher->safe_psql(
	'postgres', qq(
	CREATE TABLE tab_mix_p (id int);
	CREATE TABLE tab_mix_c (id int);
	INSERT INTO tab_mix_p SELECT generate_series(-90, -81);
	INSERT INTO tab_mix_c SELECT generate_series(-50, -41);
	CREATE PUBLICATION tap_pub_mix_p FOR TABLE tab_mix_p;
	CREATE PUBLICATION tap_pub_mix_c FOR TABLE tab_mix_c;
));
$node_subscriber->safe_psql(
	'postgres', qq(
	CREATE TABLE tab_mix_p (id int) PARTITION BY RANGE (id);
	CREATE TABLE tab_mix_c PARTITION OF tab_mix_p FOR VALUES FROM (-100) TO (0);
));
$node_subscriber->safe_psql('postgres',
	"CREATE SUBSCRIPTION tap_sub_mix CONNECTION '$publisher_connstr' PUBLICATION tap_pub_mix_p, tap_pub_mix_c"
);
$node_subscriber->wait_for_subscription_sync($node_publisher, 'tap_sub_mix');

is( $node_subscriber->safe_psql(
		'postgres',
		"SELECT string_agg(c.relname, ',' ORDER BY c.relname) FROM pg_subscription_rel r JOIN pg_class c ON c.oid = r.srrelid JOIN pg_subscription s ON s.oid = r.srsubid WHERE s.subname = 'tap_sub_mix'"
	),
	'tab_mix_c,tab_mix_p',
	'a partition and its root can both be subscription members');

$node_subscriber->safe_psql('postgres',
	"ALTER SUBSCRIPTION tap_sub_mix DISABLE");
$node_subscriber->poll_query_until('postgres',
	"SELECT count(*) = 0 FROM pg_stat_subscription WHERE subname = 'tap_sub_mix' AND pid IS NOT NULL"
) or die "Timed out waiting for subscription workers to stop";

# Naming only one of the two would truncate rows that the other member fed,
# without resetting that member to copy them again.
my ($mret, $mout, $merr) = ('', '', '');
$mret = $node_subscriber->psql(
	'postgres',
	"ALTER SUBSCRIPTION tap_sub_mix REFRESH TABLE tab_mix_p",
	stdout => \$mout,
	stderr => \$merr);
ok( $mret != 0
	  && $merr =~ /Subscription "tap_sub_mix" also replicates into the partition/
	  && $merr =~ /Refresh table "tab_mix_c" in the same command/,
	'refreshing a root without its separately tracked partition is rejected'
) or diag("got ret=$mret stderr=$merr");

$mret = $node_subscriber->psql(
	'postgres',
	"ALTER SUBSCRIPTION tap_sub_mix REFRESH TABLE tab_mix_c",
	stdout => \$mout,
	stderr => \$merr);
ok( $mret != 0
	  && $merr =~ /through ancestor "tab_mix_p"/
	  && $merr =~ /Refresh table "tab_mix_p" in the same command/,
	'refreshing a partition without its separately tracked root is rejected'
) or diag("got ret=$mret stderr=$merr");

is( $node_subscriber->safe_psql(
		'postgres',
		"SELECT string_agg(c.relname || '=' || r.srsubstate::text, ',' ORDER BY c.relname) || '/' || (SELECT count(*) FROM tab_mix_p) FROM pg_subscription_rel r JOIN pg_class c ON c.oid = r.srrelid JOIN pg_subscription s ON s.oid = r.srsubid WHERE s.subname = 'tap_sub_mix'"
	),
	'tab_mix_c=r,tab_mix_p=r/20',
	'rejected partial refreshes leave states and rows unchanged');

# The partition is named before its root on purpose.
$node_subscriber->safe_psql('postgres',
	"ALTER SUBSCRIPTION tap_sub_mix REFRESH TABLE tab_mix_c, tab_mix_p");

is( $node_subscriber->safe_psql(
		'postgres',
		"SELECT string_agg(c.relname || '=' || r.srsubstate::text, ',' ORDER BY c.relname) FROM pg_subscription_rel r JOIN pg_class c ON c.oid = r.srrelid JOIN pg_subscription s ON s.oid = r.srsubid WHERE s.subname = 'tap_sub_mix'"
	),
	'tab_mix_c=i,tab_mix_p=i',
	'both the partition and its root are reset when named in either order');
is( $node_subscriber->safe_psql('postgres', "SELECT count(*) FROM tab_mix_p"),
	'0',
	'the whole hierarchy is truncated');

$node_subscriber->safe_psql('postgres',
	"ALTER SUBSCRIPTION tap_sub_mix ENABLE");
$node_subscriber->wait_for_subscription_sync($node_publisher, 'tap_sub_mix');
is( $node_subscriber->safe_psql('postgres', "SELECT count(*) FROM tab_mix_p"),
	'20',
	'both members are re-copied');

$node_subscriber->safe_psql('postgres', "DROP SUBSCRIPTION tap_sub_mix");

# A table referenced by a foreign key can only be re-synchronized together with
# the referencing table, because the truncate is rejected on the existence of
# the constraint rather than on the referencing rows.  This is what naming
# several tables in one command is for.
$node_publisher->safe_psql(
	'postgres', qq(
	CREATE TABLE tab_fk_p (id int primary key);
	CREATE TABLE tab_fk_c (id int primary key, pid int references tab_fk_p(id));
	INSERT INTO tab_fk_p SELECT generate_series(1, 5);
	INSERT INTO tab_fk_c SELECT g, g FROM generate_series(1, 5) g;
	CREATE PUBLICATION tap_pub_fk FOR TABLE tab_fk_p, tab_fk_c;
));
$node_subscriber->safe_psql(
	'postgres', qq(
	CREATE TABLE tab_fk_p (id int primary key);
	CREATE TABLE tab_fk_c (id int primary key, pid int references tab_fk_p(id));
));
$node_subscriber->safe_psql('postgres',
	"CREATE SUBSCRIPTION tap_sub_fk CONNECTION '$publisher_connstr' PUBLICATION tap_pub_fk"
);
$node_subscriber->wait_for_subscription_sync($node_publisher, 'tap_sub_fk');
$node_subscriber->safe_psql('postgres',
	"ALTER SUBSCRIPTION tap_sub_fk DISABLE");
$node_subscriber->poll_query_until('postgres',
	"SELECT count(*) = 0 FROM pg_stat_subscription WHERE subname = 'tap_sub_fk' AND pid IS NOT NULL"
) or die "Timed out waiting for subscription workers to stop";

refresh_should_fail(
	"ALTER SUBSCRIPTION tap_sub_fk REFRESH TABLE tab_fk_p",
	qr/cannot truncate a table referenced in a foreign key constraint/,
	'REFRESH TABLE of a foreign key target alone is rejected');

is( $node_subscriber->safe_psql('postgres', "SELECT count(*) FROM tab_fk_p"),
	'5',
	'the foreign key target keeps its rows after the rejected command');
is( $node_subscriber->safe_psql(
		'postgres',
		"SELECT count(*) FILTER (WHERE srsubstate = 'i') FROM pg_subscription_rel r
		   JOIN pg_subscription s ON s.oid = r.srsubid WHERE s.subname = 'tap_sub_fk'"
	),
	'0',
	'no state was reset by the rejected command');

# Naming both succeeds, since they are truncated in one command.
$node_subscriber->safe_psql('postgres',
	"ALTER SUBSCRIPTION tap_sub_fk REFRESH TABLE tab_fk_p, tab_fk_c");
is( $node_subscriber->safe_psql('postgres', "SELECT count(*) FROM tab_fk_p"),
	'0',
	'foreign key target discarded when named with its referencing table');

$node_subscriber->safe_psql('postgres',
	"ALTER SUBSCRIPTION tap_sub_fk ENABLE");
$node_subscriber->wait_for_subscription_sync($node_publisher, 'tap_sub_fk');
is( $node_subscriber->safe_psql('postgres', "SELECT count(*) FROM tab_fk_p"),
	'5',
	'foreign key target re-copied');
is( $node_subscriber->safe_psql('postgres', "SELECT count(*) FROM tab_fk_c"),
	'5',
	'referencing table re-copied');

$node_subscriber->safe_psql('postgres', "DROP SUBSCRIPTION tap_sub_fk");

# A relation that a second subscription also populates cannot be
# re-synchronized: its rows would be discarded while that subscription's state
# stays untouched, so nothing would copy them back.  Refuse instead.
$node_publisher->safe_psql(
	'postgres', qq(
	CREATE TABLE tab_shared (a int primary key, b text);
	INSERT INTO tab_shared SELECT g, 'v' || g FROM generate_series(1, 20) g;
	CREATE PUBLICATION tap_pub_lo FOR TABLE tab_shared WHERE (a < 10);
	CREATE PUBLICATION tap_pub_hi FOR TABLE tab_shared WHERE (a >= 10);
));
$node_subscriber->safe_psql('postgres',
	"CREATE TABLE tab_shared (a int primary key, b text)");
$node_subscriber->safe_psql('postgres',
	"CREATE SUBSCRIPTION tap_sub_lo CONNECTION '$publisher_connstr' PUBLICATION tap_pub_lo"
);
$node_subscriber->safe_psql('postgres',
	"CREATE SUBSCRIPTION tap_sub_hi CONNECTION '$publisher_connstr' PUBLICATION tap_pub_hi"
);
$node_subscriber->wait_for_subscription_sync($node_publisher, 'tap_sub_lo');
$node_subscriber->wait_for_subscription_sync($node_publisher, 'tap_sub_hi');

is( $node_subscriber->safe_psql(
		'postgres', "SELECT count(*) FROM tab_shared"),
	'20',
	'both subscriptions populated the shared table');

$node_subscriber->safe_psql('postgres',
	"ALTER SUBSCRIPTION tap_sub_hi DISABLE");
$node_subscriber->poll_query_until('postgres',
	"SELECT count(*) = 0 FROM pg_stat_subscription WHERE subname = 'tap_sub_hi' AND pid IS NOT NULL"
) or die "Timed out waiting for subscription workers to stop";

refresh_should_fail(
	"ALTER SUBSCRIPTION tap_sub_hi REFRESH TABLE tab_shared",
	qr/Subscription "tap_sub_lo" also replicates into the table/,
	'REFRESH TABLE rejects a table another subscription also populates');

is( $node_subscriber->safe_psql(
		'postgres', "SELECT count(*) FROM tab_shared"),
	'20',
	'the shared table is left untouched by the rejected command');

$node_subscriber->safe_psql('postgres', "DROP SUBSCRIPTION tap_sub_lo");
$node_subscriber->safe_psql('postgres', "DROP SUBSCRIPTION tap_sub_hi");

# The same hazard reaches partitions through tuple routing: one subscription
# tracks the partitioned root, another tracks a partition directly.
$node_publisher->safe_psql(
	'postgres', qq(
	CREATE TABLE tab_cross (a int primary key, b text) PARTITION BY RANGE (a);
	CREATE TABLE tab_cross_1 PARTITION OF tab_cross FOR VALUES FROM (1) TO (51);
	CREATE TABLE tab_cross_2 PARTITION OF tab_cross FOR VALUES FROM (51) TO (101);
	INSERT INTO tab_cross SELECT g, 'w' || g FROM generate_series(1, 100) g;
	CREATE PUBLICATION tap_pub_croot FOR TABLE tab_cross
	    WITH (publish_via_partition_root = true);
	CREATE PUBLICATION tap_pub_cleaf FOR TABLE tab_cross_1;
));
$node_subscriber->safe_psql(
	'postgres', qq(
	CREATE TABLE tab_cross (a int primary key, b text) PARTITION BY RANGE (a);
	CREATE TABLE tab_cross_1 PARTITION OF tab_cross FOR VALUES FROM (1) TO (51);
	CREATE TABLE tab_cross_2 PARTITION OF tab_cross FOR VALUES FROM (51) TO (101);
));
$node_subscriber->safe_psql('postgres',
	"CREATE SUBSCRIPTION tap_sub_croot CONNECTION '$publisher_connstr' PUBLICATION tap_pub_croot"
);
$node_subscriber->wait_for_subscription_sync($node_publisher,
	'tap_sub_croot');
$node_subscriber->safe_psql('postgres',
	"CREATE SUBSCRIPTION tap_sub_cleaf CONNECTION '$publisher_connstr' PUBLICATION tap_pub_cleaf WITH (copy_data = false)"
);
$node_subscriber->wait_for_subscription_sync($node_publisher,
	'tap_sub_cleaf');

$node_subscriber->safe_psql('postgres',
	"ALTER SUBSCRIPTION tap_sub_croot DISABLE");
$node_subscriber->poll_query_until('postgres',
	"SELECT count(*) = 0 FROM pg_stat_subscription WHERE subname = 'tap_sub_croot' AND pid IS NOT NULL"
) or die "Timed out waiting for subscription workers to stop";

# Naming the root would truncate the partition owned by the other subscription.
refresh_should_fail(
	"ALTER SUBSCRIPTION tap_sub_croot REFRESH TABLE tab_cross",
	qr/Subscription "tap_sub_cleaf" also replicates into the partition/,
	'REFRESH TABLE rejects a root whose partition another subscription populates'
);

is( $node_subscriber->safe_psql('postgres', "SELECT count(*) FROM tab_cross"),
	'100',
	'the partitioned table is left untouched by the rejected command');

# And the reverse: naming the partition, whose ancestor the other subscription
# tracks and routes tuples into.
$node_subscriber->safe_psql('postgres',
	"ALTER SUBSCRIPTION tap_sub_cleaf DISABLE");
$node_subscriber->poll_query_until('postgres',
	"SELECT count(*) = 0 FROM pg_stat_subscription WHERE subname = 'tap_sub_cleaf' AND pid IS NOT NULL"
) or die "Timed out waiting for subscription workers to stop";

refresh_should_fail(
	"ALTER SUBSCRIPTION tap_sub_cleaf REFRESH TABLE tab_cross_1",
	qr/Subscription "tap_sub_croot" replicates into the partition through ancestor "tab_cross"/,
	'REFRESH TABLE rejects a partition whose ancestor another subscription tracks'
);

$node_subscriber->safe_psql('postgres', "DROP SUBSCRIPTION tap_sub_croot");
$node_subscriber->safe_psql('postgres', "DROP SUBSCRIPTION tap_sub_cleaf");

# Re-copying a table is not allowed once two_phase is enabled.
$node_publisher->safe_psql(
	'postgres', qq(
	CREATE TABLE tab_2pc (a int primary key);
	INSERT INTO tab_2pc SELECT generate_series(1, 10);
	CREATE PUBLICATION tap_pub_2pc FOR TABLE tab_2pc;
));
$node_subscriber->safe_psql('postgres',
	"CREATE TABLE tab_2pc (a int primary key)");
$node_subscriber->safe_psql('postgres',
	"CREATE SUBSCRIPTION tap_sub_2pc CONNECTION '$publisher_connstr' PUBLICATION tap_pub_2pc WITH (two_phase = on)"
);
$node_subscriber->wait_for_subscription_sync($node_publisher, 'tap_sub_2pc');

is( $node_subscriber->safe_psql(
		'postgres',
		"SELECT subtwophasestate FROM pg_subscription WHERE subname = 'tap_sub_2pc'"
	),
	'e',
	'two_phase is enabled on tap_sub_2pc');

$node_subscriber->safe_psql('postgres',
	"ALTER SUBSCRIPTION tap_sub_2pc DISABLE");
$node_subscriber->poll_query_until('postgres',
	"SELECT count(*) = 0 FROM pg_stat_subscription WHERE subname = 'tap_sub_2pc' AND pid IS NOT NULL"
) or die "Timed out waiting for subscription workers to stop";

refresh_should_fail(
	"ALTER SUBSCRIPTION tap_sub_2pc REFRESH TABLE tab_2pc",
	qr/not allowed when two_phase is enabled/,
	'REFRESH TABLE rejected when two_phase is enabled');

# The local copy is discarded, so the caller needs TRUNCATE on the table.
#
# Ownership is transferred while the role is still a superuser, because
# handing a subscription to a non-superuser requires a password in the
# connection string.  The privilege being tested is only checked afterwards.
#
$node_subscriber->safe_psql(
	'postgres', qq(
	CREATE ROLE regress_refresh_user LOGIN SUPERUSER;
	GRANT pg_create_subscription TO regress_refresh_user;
	GRANT CREATE ON DATABASE postgres TO regress_refresh_user;
	GRANT ALL ON TABLE tab_2pc TO regress_refresh_user;
	REVOKE TRUNCATE ON TABLE tab_2pc FROM regress_refresh_user;
));
$node_subscriber->safe_psql('postgres',
	"ALTER SUBSCRIPTION tap_sub_2pc SET (two_phase = false)");
$node_subscriber->safe_psql('postgres',
	"ALTER SUBSCRIPTION tap_sub_2pc OWNER TO regress_refresh_user");
$node_subscriber->safe_psql('postgres',
	"ALTER ROLE regress_refresh_user NOSUPERUSER");

my ($acl_ret, $acl_out, $acl_err) = ('', '', '');
$acl_ret = $node_subscriber->psql(
	'postgres',
	"ALTER SUBSCRIPTION tap_sub_2pc REFRESH TABLE tab_2pc",
	extra_params => [ '-U', 'regress_refresh_user' ],
	stdout => \$acl_out,
	stderr => \$acl_err);
ok( $acl_ret != 0 && $acl_err =~ /permission denied/,
	'REFRESH TABLE requires TRUNCATE privilege on the table'
) or diag("got ret=$acl_ret stderr=$acl_err");

$node_subscriber->safe_psql('postgres',
	"GRANT TRUNCATE ON TABLE tab_2pc TO regress_refresh_user");
$acl_ret = $node_subscriber->psql(
	'postgres',
	"ALTER SUBSCRIPTION tap_sub_2pc REFRESH TABLE tab_2pc",
	extra_params => [ '-U', 'regress_refresh_user' ],
	stdout => \$acl_out,
	stderr => \$acl_err);
ok($acl_ret != 0 && $acl_err =~ /password is required/,
	'REFRESH TABLE enforces password_required for a non-superuser owner')
  or diag("got ret=$acl_ret stderr=$acl_err");
is($node_subscriber->safe_psql('postgres', "SELECT count(*) FROM tab_2pc"),
	'10', 'connection authentication failure preserves the local rows');

# Give the subscription a connection that authenticates with a password, as
# a non-superuser owner requires.  The publisher otherwise trusts local
# connections, so put a password rule for this role ahead of the others.
$node_publisher->safe_psql('postgres',
	"CREATE ROLE regress_refresh_pub LOGIN REPLICATION PASSWORD 'refresh_pw'"
);
my $pub_hba = $node_publisher->data_dir . '/pg_hba.conf';
my $pub_hba_orig = slurp_file($pub_hba);
open(my $hba_fh, '>', $pub_hba) or die "could not open $pub_hba: $!";
print $hba_fh "local all regress_refresh_pub scram-sha-256\n"
  . "local replication regress_refresh_pub scram-sha-256\n"
  . $pub_hba_orig;
close($hba_fh);
$node_publisher->reload;
$node_subscriber->safe_psql('postgres',
	"ALTER SUBSCRIPTION tap_sub_2pc CONNECTION '$publisher_connstr user=regress_refresh_pub password=refresh_pw'"
);
$node_subscriber->safe_psql(
	'postgres',
	"ALTER SUBSCRIPTION tap_sub_2pc REFRESH TABLE tab_2pc",
	extra_params => [ '-U', 'regress_refresh_user' ]);
is($node_subscriber->safe_psql('postgres', "SELECT count(*) FROM tab_2pc"),
	'0', 'REFRESH TABLE accepted once TRUNCATE privilege is granted');

# Dropping tap_sub_2pc has to reach the publisher to remove its slot, which
# its now passwordless non-superuser owner cannot do.
$node_subscriber->safe_psql('postgres',
	"ALTER ROLE regress_refresh_user SUPERUSER");
$node_subscriber->safe_psql('postgres', "DROP SUBSCRIPTION tap_sub_2pc");
$node_subscriber->safe_psql('postgres', "DROP OWNED BY regress_refresh_user");
$node_subscriber->safe_psql('postgres', "DROP ROLE regress_refresh_user");

# The command must not hold pg_subscription_rel while it waits for a lock on
# a user relation.  ALTER SUBSCRIPTION ... REFRESH PUBLICATION takes the two
# the other way round, AccessShareLock on each relation of the publication
# first and then AccessExclusiveLock on pg_subscription_rel to remove the rows
# of the ones that are gone, so holding the catalogue across such a wait would
# close a deadlock cycle with it.
$node_publisher->safe_psql(
	'postgres', qq(
	CREATE TABLE tab_lk1 (a int primary key);
	CREATE TABLE tab_lk2 (a int primary key);
	CREATE TABLE tab_lk_gone (a int primary key);
	INSERT INTO tab_lk1 SELECT generate_series(1, 10);
	INSERT INTO tab_lk2 SELECT generate_series(1, 10);
	CREATE PUBLICATION tap_pub_lk  FOR TABLE tab_lk1, tab_lk2;
	CREATE PUBLICATION tap_pub_lk2 FOR TABLE tab_lk_gone;
));
$node_subscriber->safe_psql(
	'postgres', qq(
	CREATE TABLE tab_lk1 (a int primary key);
	CREATE TABLE tab_lk2 (a int primary key);
	CREATE TABLE tab_lk_gone (a int primary key);
));
$node_subscriber->safe_psql('postgres',
	"CREATE SUBSCRIPTION tap_sub_lk CONNECTION '$publisher_connstr' PUBLICATION tap_pub_lk"
);
$node_subscriber->safe_psql('postgres',
	"CREATE SUBSCRIPTION tap_sub_lk2 CONNECTION '$publisher_connstr' PUBLICATION tap_pub_lk2"
);
$node_subscriber->wait_for_subscription_sync($node_publisher, 'tap_sub_lk');
$node_subscriber->wait_for_subscription_sync($node_publisher, 'tap_sub_lk2');

$node_subscriber->safe_psql('postgres',
	"ALTER SUBSCRIPTION tap_sub_lk DISABLE");
$node_subscriber->poll_query_until('postgres',
	"SELECT count(*) = 0 FROM pg_stat_subscription WHERE subname = 'tap_sub_lk' AND pid IS NOT NULL"
) or die "Timed out waiting for subscription workers to stop";

# Point the other subscription's publication at tab_lk1, so that its refresh
# takes AccessShareLock on tab_lk1 and then opens pg_subscription_rel at
# AccessExclusiveLock to remove tab_lk_gone.
$node_publisher->safe_psql('postgres',
	"ALTER PUBLICATION tap_pub_lk2 SET TABLE tab_lk1");

# Park tab_lk2, so the command below stops in its first pass: tab_lk1 resolved,
# none of the locks it truncates under taken yet.
$node_subscriber->safe_psql('postgres',
	"BEGIN; LOCK TABLE tab_lk2 IN ACCESS EXCLUSIVE MODE; PREPARE TRANSACTION 'refresh_lk';"
);

my $bg_lk = $node_subscriber->background_psql('postgres', on_error_stop => 0);
my $bg_lk_pid = $bg_lk->query('SELECT pg_backend_pid()');
$bg_lk->query_until(qr/refresh_fired/,
	"\\echo refresh_fired\nALTER SUBSCRIPTION tap_sub_lk REFRESH TABLE tab_lk1, tab_lk2;\n"
);
$node_subscriber->poll_query_until('postgres',
	"SELECT count(*) = 1 FROM pg_locks WHERE pid = $bg_lk_pid AND NOT granted"
) or die "Timed out waiting for REFRESH TABLE to block on a relation lock";

is( $node_subscriber->safe_psql(
		'postgres',
		"SELECT count(*) FROM pg_locks WHERE pid = $bg_lk_pid AND relation = 'pg_subscription_rel'::regclass"
	),
	'0',
	'REFRESH TABLE holds no lock on pg_subscription_rel while waiting for a relation lock'
);

# The other subscription's refresh now takes AccessShareLock on tab_lk1 and
# asks for pg_subscription_rel.  It runs in the background as well: were the
# catalogue held above, it would stop here, and the cycle would close only
# once the parked lock is released below.
my $bg_pub =
  $node_subscriber->background_psql('postgres', on_error_stop => 0);
my $bg_pub_pid = $bg_pub->query('SELECT pg_backend_pid()');
$bg_pub->query_until(qr/pubrefresh_fired/,
	"\\echo pubrefresh_fired\nALTER SUBSCRIPTION tap_sub_lk2 REFRESH PUBLICATION WITH (copy_data = false);\n"
);

# It has to be over before the parked lock is released, or the command
# waiting there could get ahead of it and find tab_lk1 still free.  Stop
# waiting as well if that command is what blocks it, which is the failure
# tested for here, so that it is reported rather than waited out.  Ask
# pg_stat_activity, not pg_subscription_rel: in that failure, a query on the
# catalogue would queue behind the lock the blocked refresh is waiting for.
my $pub_refresh_done =
  "SELECT state = 'idle' AND query ~ 'REFRESH PUBLICATION' FROM pg_stat_activity WHERE pid = $bg_pub_pid";
$node_subscriber->poll_query_until('postgres',
	"SELECT ($pub_refresh_done) OR $bg_lk_pid = ANY (pg_blocking_pids($bg_pub_pid))"
) or die "Timed out waiting for REFRESH PUBLICATION";
is($node_subscriber->safe_psql('postgres', $pub_refresh_done),
	't', 'REFRESH PUBLICATION completes while REFRESH TABLE waits');

$node_subscriber->safe_psql('postgres', "COMMIT PREPARED 'refresh_lk'");
$bg_pub->query('SELECT 1');
$bg_lk->query('SELECT 1');

is( $node_subscriber->safe_psql(
		'postgres',
		"SELECT count(*) FROM pg_subscription_rel sr JOIN pg_subscription s ON s.oid = sr.srsubid WHERE s.subname = 'tap_sub_lk2' AND sr.srrelid = 'tab_lk1'::regclass"
	),
	'1',
	'REFRESH PUBLICATION adds tab_lk1 to its subscription');
unlike(
	$bg_pub->{stderr},
	qr/deadlock detected/,
	'REFRESH PUBLICATION is not deadlocked by REFRESH TABLE');
$bg_pub->{stderr} = '';
$bg_pub->quit;

# That refresh has just made tab_lk1 part of two subscriptions, so the command
# that was waiting is refused once it resumes.  The point is that it is given
# an answer at all: before the catalogue was moved out of the way, the two
# commands deadlocked here.
like(
	$bg_lk->{stderr},
	qr/Subscription "tap_sub_lk2" also replicates into the table/,
	'the waiting REFRESH TABLE is answered rather than deadlocked');
unlike(
	$bg_lk->{stderr},
	qr/deadlock detected/,
	'no deadlock between REFRESH TABLE and REFRESH PUBLICATION');
$bg_lk->{stderr} = '';
$bg_lk->quit;

$node_subscriber->safe_psql('postgres', "DROP SUBSCRIPTION tap_sub_lk");
$node_subscriber->safe_psql('postgres', "DROP SUBSCRIPTION tap_sub_lk2");

# The tablesync slots and origins of relations caught mid-sync are dropped
# last, and neither can be rolled back, so a publisher that cannot be reached
# has to fail the command before them: dropping a tablesync origin discards
# its in-memory progress, which a rollback does not bring back.
#
# Park a relation at FINISHEDCOPY, where it has both.  Its copy is held back
# by a trigger until a row has been inserted on the publisher, so that the
# row comes in the catch-up that follows the copy, where it collides with
# one planted on the subscriber.  Catch-up keeps failing on it from then on.
$node_publisher->safe_psql(
	'postgres', qq(
	CREATE TABLE tab_down (a int primary key);
	INSERT INTO tab_down SELECT generate_series(1, 10);
	CREATE PUBLICATION tap_pub_down FOR TABLE tab_down;
));
$node_subscriber->safe_psql(
	'postgres', qq(
	CREATE TABLE tab_down (a int primary key);
	INSERT INTO tab_down VALUES (11);
	CREATE FUNCTION hold_copy() RETURNS trigger LANGUAGE plpgsql
		AS \$\$ BEGIN PERFORM pg_advisory_xact_lock_shared(4711); RETURN NEW; END \$\$;
	CREATE TRIGGER tab_down_hold BEFORE INSERT ON tab_down
		FOR EACH ROW EXECUTE FUNCTION hold_copy();
	ALTER TABLE tab_down ENABLE ALWAYS TRIGGER tab_down_hold;
));
my $hold_psql = $node_subscriber->background_psql('postgres');
$hold_psql->query('SELECT pg_advisory_lock(4711)');
$node_subscriber->safe_psql('postgres',
	"CREATE SUBSCRIPTION tap_sub_down CONNECTION '$publisher_connstr' PUBLICATION tap_pub_down"
);
$node_subscriber->poll_query_until('postgres',
	"SELECT count(*) = 1 FROM pg_locks WHERE locktype = 'advisory' AND objid = 4711 AND NOT granted"
) or die "Timed out waiting for the copy of tab_down to start";
$node_publisher->safe_psql('postgres', "INSERT INTO tab_down VALUES (11)");
$hold_psql->query('SELECT pg_advisory_unlock(4711)');
$hold_psql->quit;
$node_subscriber->poll_query_until('postgres',
	"SELECT srsubstate = 'f' FROM pg_subscription_rel WHERE srrelid = 'tab_down'::regclass"
) or die "Timed out waiting for tab_down to stop at FINISHEDCOPY";

$node_subscriber->safe_psql('postgres',
	"ALTER SUBSCRIPTION tap_sub_down DISABLE");
$node_subscriber->poll_query_until('postgres',
	"SELECT count(*) = 0 FROM pg_stat_subscription WHERE subname = 'tap_sub_down' AND pid IS NOT NULL"
) or die "Timed out waiting for subscription workers to stop";

my $down_origin = $node_subscriber->safe_psql('postgres',
	"SELECT 'pg_' || srsubid || '_' || srrelid FROM pg_subscription_rel WHERE srrelid = 'tab_down'::regclass"
);
my $down_progress_sql =
  "SELECT remote_lsn FROM pg_replication_origin_status WHERE external_id = '$down_origin'";
my $down_progress =
  $node_subscriber->safe_psql('postgres', $down_progress_sql);
isnt($down_progress, '', 'the tablesync origin of tab_down has progress');

my $unreachable_connstr =
  $node_publisher->connstr . ' dbname=regress_doesnotexist';
$node_subscriber->safe_psql('postgres',
	"ALTER SUBSCRIPTION tap_sub_down CONNECTION '$unreachable_connstr'");
refresh_should_fail(
	"ALTER SUBSCRIPTION tap_sub_down REFRESH TABLE tab_down",
	qr/could not connect to the publisher/,
	'REFRESH TABLE fails when the publisher cannot be reached');
is( $node_subscriber->safe_psql('postgres', $down_progress_sql),
	$down_progress,
	'the tablesync origin keeps its progress when the publisher cannot be reached'
);

$node_subscriber->safe_psql('postgres',
	"ALTER SUBSCRIPTION tap_sub_down CONNECTION '$publisher_connstr'");

# The publisher can still fail the command once it has been reached, in the
# middle of dropping the slots, so the origins are dropped after them.  Keep
# the tablesync slot of tab_down busy, which makes its drop wait, and cancel
# the drop while it waits.
my $down_slot = $node_subscriber->safe_psql('postgres',
	"SELECT 'pg_' || srsubid || '_sync_' || srrelid || '_' || system_identifier FROM pg_subscription_rel, pg_control_system() WHERE srrelid = 'tab_down'::regclass"
);
my $down_slot_free =
  "SELECT NOT active FROM pg_replication_slots WHERE slot_name = '$down_slot'";
$node_publisher->poll_query_until('postgres', $down_slot_free)
  or die "Timed out waiting for the tablesync slot to be released";

my ($recv_stdout, $recv_stderr) = ('', '');
my $recv_timeout =
  IPC::Run::timeout($PostgreSQL::Test::Utils::timeout_default);
my $recv = IPC::Run::start(
	[
		'pg_recvlogical',
		'--dbname' => $node_publisher->connstr('postgres'),
		'--slot' => $down_slot,
		'--option' => 'proto_version=1',
		'--option' => 'publication_names=tap_pub_down',
		'--file' => '-',
		'--verbose',
		'--no-loop',
		'--start',
	],
	'>' => \$recv_stdout,
	'2>' => \$recv_stderr,
	$recv_timeout);
pump_until($recv, $recv_timeout, \$recv_stderr, qr/streaming initiated/)
  or die "pg_recvlogical did not start streaming from the tablesync slot";

my $slot_drop_waiting =
  "FROM pg_stat_activity WHERE application_name = 'tap_sub_down' AND wait_event = 'ReplicationSlotDrop'";
my $bg_down =
  $node_subscriber->background_psql('postgres', on_error_stop => 0);
$bg_down->query_until(qr/drop_fired/,
	"\\echo drop_fired\nALTER SUBSCRIPTION tap_sub_down REFRESH TABLE tab_down;\n"
);
$node_publisher->poll_query_until('postgres',
	"SELECT count(*) = 1 $slot_drop_waiting")
  or die "Timed out waiting for REFRESH TABLE to wait for the tablesync slot";
$node_publisher->safe_psql('postgres',
	"SELECT pg_cancel_backend(pid) $slot_drop_waiting");
$bg_down->query('SELECT 1');
like(
	$bg_down->{stderr},
	qr/could not drop replication slot "\Q$down_slot\E" on publisher/,
	'REFRESH TABLE fails when a tablesync slot cannot be dropped');
$bg_down->{stderr} = '';
$bg_down->quit;
is( $node_subscriber->safe_psql('postgres', $down_progress_sql),
	$down_progress,
	'the tablesync origin keeps its progress when its slot cannot be dropped'
);

$recv->kill_kill;
$node_publisher->poll_query_until('postgres', $down_slot_free)
  or die "Timed out waiting for pg_recvlogical to release the tablesync slot";

# Running the command again completes it, and the table is copied afresh.
$node_subscriber->safe_psql('postgres',
	"ALTER SUBSCRIPTION tap_sub_down REFRESH TABLE tab_down");
is( $node_publisher->safe_psql(
		'postgres',
		"SELECT count(*) FROM pg_replication_slots WHERE slot_name = '$down_slot'"
	),
	'0',
	'the tablesync slot is dropped once the command completes');
is( $node_subscriber->safe_psql(
		'postgres',
		"SELECT count(*) FROM pg_replication_origin WHERE roname = '$down_origin'"
	),
	'0',
	'the tablesync origin is dropped once the command completes');

$node_subscriber->safe_psql('postgres',
	"ALTER SUBSCRIPTION tap_sub_down ENABLE");
$node_subscriber->wait_for_subscription_sync($node_publisher, 'tap_sub_down');
is( $node_subscriber->safe_psql('postgres', "SELECT count(*) FROM tab_down"),
	'11',
	'tab_down is copied afresh once the command completes');

$node_subscriber->safe_psql('postgres', "DROP SUBSCRIPTION tap_sub_down");

$node_subscriber->stop('fast');
$node_publisher->stop('fast');

done_testing();
