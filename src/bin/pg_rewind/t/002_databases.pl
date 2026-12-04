
# Copyright (c) 2021-2026, PostgreSQL Global Development Group

use strict;
use warnings FATAL => 'all';
use PostgreSQL::Test::Utils;
use Test::More;

use FindBin;
use lib $FindBin::RealBin;

use RewindTest;

sub run_test
{
	my $test_mode = shift;

	RewindTest::setup_cluster($test_mode, ['-g']);
	RewindTest::start_primary();

	# Create a database in primary with a table.
	primary_psql('CREATE DATABASE inprimary');
	primary_psql('CREATE TABLE inprimary_tab (a int)', 'inprimary');

	# Databases for the file-copy operations below.
	primary_psql('CREATE DATABASE tmpl');
	primary_psql('CREATE TABLE tmpl_tab AS SELECT 1 AS a', 'tmpl');
	primary_psql('CREATE DATABASE moved');
	primary_psql('CREATE TABLE moved_tab AS SELECT 1 AS a', 'moved');
	primary_psql("CREATE TABLESPACE ts LOCATION ''");

	RewindTest::create_standby($test_mode);

	# Create another database with another table, the creation is
	# replicated to the standby.
	primary_psql('CREATE DATABASE beforepromotion');
	primary_psql('CREATE TABLE beforepromotion_tab (a int)',
		'beforepromotion');

	RewindTest::promote_standby();

	# Create databases in the old primary and the new promoted standby.
	primary_psql('CREATE DATABASE primary_afterpromotion');
	primary_psql('CREATE TABLE primary_promotion_tab (a int)',
		'primary_afterpromotion');
	standby_psql('CREATE DATABASE standby_afterpromotion');
	standby_psql('CREATE TABLE standby_promotion_tab (a int)',
		'standby_afterpromotion');

	# File-copy operations in the new primary.  Their source directories are
	# gone afterwards, so replay in the rewound node cannot repeat the copies.
	# The old primary has a different database with the same OID.
	primary_psql('UPDATE tmpl_tab SET a = 2', 'tmpl');
	primary_psql(
		'CREATE DATABASE cloned OID 99999 TEMPLATE tmpl STRATEGY file_copy');
	standby_psql(
		'CREATE DATABASE cloned OID 99999 TEMPLATE tmpl STRATEGY file_copy');
	standby_psql('DROP DATABASE tmpl');
	standby_psql('ALTER DATABASE moved SET TABLESPACE ts');

	# Change the source of a copy afterwards, the copy must not get the change.
	standby_psql(
		'CREATE DATABASE copied TEMPLATE inprimary STRATEGY file_copy');
	standby_psql('INSERT INTO inprimary_tab VALUES (1)', 'inprimary');
	standby_psql('CHECKPOINT');

	# The clusters are now diverged.

	RewindTest::run_pg_rewind($test_mode);

	# Check that the correct databases are present after pg_rewind.
	check_query(
		'SELECT datname FROM pg_database ORDER BY 1',
		qq(beforepromotion
cloned
copied
inprimary
moved
postgres
standby_afterpromotion
template0
template1
),
		'database names');

	is($node_primary->safe_psql('cloned', 'SELECT a FROM tmpl_tab'),
		'1', 'cloned database is intact');
	is($node_primary->safe_psql('moved', 'SELECT a FROM moved_tab'),
		'1', 'moved database is intact');
	is( $node_primary->safe_psql(
			'copied', 'SELECT count(*) FROM inprimary_tab'),
		'0',
		'copied database has no later changes');

	# Permissions on PGDATA should have group permissions
  SKIP:
	{
		skip "unix-style permissions not supported on Windows", 1
		  if ($windows_os || $Config::Config{osname} eq 'cygwin');

		ok(check_mode_recursive($node_primary->data_dir(), 0750, 0640),
			'check PGDATA permissions');
	}

	RewindTest::clean_rewind_test();
	return;
}

# Run the test in both modes.
run_test('local');
run_test('remote');

done_testing();
