# Copyright (c) 2026, PostgreSQL Global Development Group

# REFRESH TABLE must reject tables that cannot currently be copied before
# truncating any local data or resetting synchronization state.
use strict;
use warnings FATAL => 'all';
use PostgreSQL::Test::Cluster;
use PostgreSQL::Test::Utils;
use Test::More;

my $publisher = PostgreSQL::Test::Cluster->new('publisher');
$publisher->init(allows_streaming => 'logical');
$publisher->start;

my $subscriber = PostgreSQL::Test::Cluster->new('subscriber');
$subscriber->init;
$subscriber->start;

my $tables = qq(
	CREATE TABLE tab_valid (a int PRIMARY KEY);
	CREATE TABLE tab_stale (a int PRIMARY KEY);
	CREATE SCHEMA "schema'quoted";
	CREATE TABLE "schema'quoted"."table'quoted" (a int PRIMARY KEY);
);
$publisher->safe_psql(
	'postgres', $tables . qq(
	INSERT INTO tab_valid SELECT generate_series(1, 5);
	INSERT INTO tab_stale SELECT generate_series(1, 5);
	INSERT INTO "schema'quoted"."table'quoted" VALUES (1);
	CREATE PUBLICATION "pub'check" FOR TABLE tab_valid, tab_stale,
		"schema'quoted"."table'quoted";
	CREATE PUBLICATION pub_other;
));
$subscriber->safe_psql('postgres', $tables);

my $connstr = $publisher->connstr . ' dbname=postgres';
$subscriber->safe_psql(
	'postgres',
	qq(CREATE SUBSCRIPTION sub_check CONNECTION '$connstr'
		PUBLICATION "pub'check", pub_other));
$subscriber->wait_for_subscription_sync($publisher, 'sub_check');
$subscriber->safe_psql('postgres', 'ALTER SUBSCRIPTION sub_check DISABLE');
$subscriber->poll_query_until(
	'postgres',
	q(SELECT NOT EXISTS (SELECT FROM pg_stat_subscription
		WHERE subname = 'sub_check' AND pid IS NOT NULL))
) or die 'Timed out waiting for subscription workers to stop';

# A sequence change is not rolled back.  Detect even an attempted truncate
# whose effects would otherwise disappear when the transaction aborts.
$subscriber->safe_psql(
	'postgres', q(
	CREATE SEQUENCE truncate_calls;
	CREATE FUNCTION record_truncate() RETURNS trigger LANGUAGE plpgsql AS
	$$ BEGIN PERFORM nextval('truncate_calls'); RETURN NULL; END $$;
	CREATE TRIGGER record_truncate BEFORE TRUNCATE ON tab_valid
		FOR EACH STATEMENT EXECUTE FUNCTION record_truncate();
));

sub snapshot
{
	return $subscriber->safe_psql(
		'postgres', q(
		SELECT (SELECT string_agg(a::text, ',' ORDER BY a) FROM tab_valid),
			   (SELECT string_agg(a::text, ',' ORDER BY a) FROM tab_stale),
			   (SELECT string_agg(srrelid::text || ':' || srsubstate::text || ':' ||
								 COALESCE(srsublsn::text, ''), ',' ORDER BY srrelid)
				FROM pg_subscription_rel),
			   (SELECT is_called FROM truncate_calls);
	));
}

my $before = snapshot();

sub rejected
{
	my ($pattern, $description) = @_;
	my ($stdout, $stderr) = ('', '');
	my $ret = $subscriber->psql(
		'postgres',
		'ALTER SUBSCRIPTION sub_check REFRESH TABLE tab_valid, tab_stale',
		stdout => \$stdout,
		stderr => \$stderr);
	ok($ret != 0 && $stderr =~ $pattern, $description)
	  or diag("got ret=$ret stderr=$stderr");
	is(snapshot(), $before,
		"$description preserves rows and sync states without firing truncate triggers"
	);
}

$publisher->safe_psql('postgres',
	qq(ALTER PUBLICATION "pub'check" DROP TABLE tab_stale));
rejected(
	qr/cannot refresh table "public.tab_stale".*The table is not published/s,
	'unpublished table is rejected');

$publisher->safe_psql('postgres', 'DROP TABLE tab_stale');
rejected(
	qr/cannot refresh table "public.tab_stale".*The table was not found on the publisher/s,
	'missing publisher table is rejected');

# A name reused for an unpublishable object is not eligible either.
$publisher->safe_psql('postgres',
	'CREATE UNLOGGED TABLE tab_stale (a int PRIMARY KEY)');
rejected(
	qr/cannot refresh table "public.tab_stale".*The table is not published/s,
	'unlogged replacement table is rejected');
$publisher->safe_psql('postgres', 'DROP TABLE tab_stale');
$publisher->safe_psql('postgres',
	'CREATE TABLE tab_stale (a int PRIMARY KEY)');

my $unreachable = $publisher->connstr . ' dbname=regress_doesnotexist';
$subscriber->safe_psql('postgres',
	"ALTER SUBSCRIPTION sub_check CONNECTION '$unreachable'");
rejected(qr/could not connect to the publisher/,
	'unreachable publisher is rejected for ready tables');
$subscriber->safe_psql('postgres',
	"ALTER SUBSCRIPTION sub_check CONNECTION '$connstr'");

# Membership in any subscribed publication is sufficient.
$publisher->safe_psql('postgres',
	'ALTER PUBLICATION pub_other ADD TABLE tab_stale');
$subscriber->safe_psql('postgres',
	'ALTER SUBSCRIPTION sub_check REFRESH TABLE tab_valid, tab_stale');
is( $subscriber->safe_psql(
		'postgres',
		'SELECT (SELECT count(*) FROM tab_valid) + (SELECT count(*) FROM tab_stale)'
	),
	'0',
	'tables published by different subscribed publications can be refreshed');

# Schema, table, and publication names must be quoted as SQL literals.
$subscriber->safe_psql('postgres',
	qq(ALTER SUBSCRIPTION sub_check REFRESH TABLE "schema'quoted"."table'quoted")
);
is( $subscriber->safe_psql(
		'postgres', qq(SELECT count(*) FROM "schema'quoted"."table'quoted")),
	'0',
	'publisher validation handles quoted names');

# ALL TABLES and schema publications are handled by the publisher function,
# without enumerating and locking unrelated tables.
$publisher->safe_psql('postgres',
	'CREATE PUBLICATION pub_all FOR ALL TABLES');
$subscriber->safe_psql('postgres',
	'ALTER SUBSCRIPTION sub_check SET PUBLICATION pub_all WITH (refresh = false)'
);
my $lock = $publisher->background_psql('postgres');
$lock->query('BEGIN; LOCK TABLE tab_valid IN ACCESS EXCLUSIVE MODE');
$subscriber->safe_psql(
	'postgres',
	q(SET statement_timeout = '5s';
	  ALTER SUBSCRIPTION sub_check REFRESH TABLE "schema'quoted"."table'quoted")
);
pass('targeted ALL TABLES check does not wait for an unrelated table lock');
$lock->query('ROLLBACK');
$lock->quit;

$publisher->safe_psql('postgres',
	qq(CREATE PUBLICATION pub_schema FOR TABLES IN SCHEMA "schema'quoted"));
$subscriber->safe_psql('postgres',
	'ALTER SUBSCRIPTION sub_check SET PUBLICATION pub_schema WITH (refresh = false)'
);
$subscriber->safe_psql('postgres',
	qq(ALTER SUBSCRIPTION sub_check REFRESH TABLE "schema'quoted"."table'quoted")
);
pass('table published through its schema can be refreshed');

$subscriber->safe_psql('postgres', 'DROP SUBSCRIPTION sub_check');

# A change of partition publication identity must not truncate the old leaf.
$publisher->safe_psql(
	'postgres', q(
	CREATE TABLE tab_root (a int PRIMARY KEY) PARTITION BY RANGE (a);
	CREATE TABLE tab_leaf PARTITION OF tab_root FOR VALUES FROM (0) TO (10);
	INSERT INTO tab_root VALUES (1);
	CREATE PUBLICATION pub_part FOR TABLE tab_root;
));
$subscriber->safe_psql(
	'postgres', q(
	CREATE TABLE tab_root (a int PRIMARY KEY) PARTITION BY RANGE (a);
	CREATE TABLE tab_leaf PARTITION OF tab_root FOR VALUES FROM (0) TO (10);
));
$subscriber->safe_psql('postgres',
	"CREATE SUBSCRIPTION sub_part CONNECTION '$connstr' PUBLICATION pub_part"
);
$subscriber->wait_for_subscription_sync($publisher, 'sub_part');
$subscriber->safe_psql('postgres', 'ALTER SUBSCRIPTION sub_part DISABLE');
$subscriber->poll_query_until(
	'postgres',
	q(SELECT NOT EXISTS (SELECT FROM pg_stat_subscription
		WHERE subname = 'sub_part' AND pid IS NOT NULL))
) or die 'Timed out waiting for partition subscription workers to stop';
$publisher->safe_psql('postgres',
	'ALTER PUBLICATION pub_part SET (publish_via_partition_root = true)');
my $state_before = $subscriber->safe_psql('postgres',
	'SELECT srsubstate FROM pg_subscription_rel');
my ($stdout, $stderr) = ('', '');
my $ret = $subscriber->psql(
	'postgres', 'ALTER SUBSCRIPTION sub_part REFRESH TABLE tab_leaf',
	stdout => \$stdout,
	stderr => \$stderr);
ok( $ret != 0
	  && $stderr =~
	  /cannot refresh table "public.tab_leaf".*The table is not published/s,
	'old partition identity is rejected after publish_via_partition_root changes'
) or diag("got ret=$ret stderr=$stderr");
is($subscriber->safe_psql('postgres', 'SELECT count(*) FROM tab_leaf'),
	'1', 'partition data is preserved');
is( $subscriber->safe_psql(
		'postgres', 'SELECT srsubstate FROM pg_subscription_rel'),
	$state_before,
	'partition synchronization state is preserved');

$subscriber->safe_psql('postgres', 'DROP SUBSCRIPTION sub_part');
$subscriber->stop;
$publisher->stop;

done_testing();
