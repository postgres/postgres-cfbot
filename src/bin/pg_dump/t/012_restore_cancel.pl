# Copyright (c) 2026, PostgreSQL Global Development Group

# Test that SIGINT makes pg_restore cancel its running command, without
# sending any further commands to the server.

use strict;
use warnings FATAL => 'all';

use PostgreSQL::Test::Cluster;
use PostgreSQL::Test::Utils;
use Test::More;

if ($windows_os)
{
	plan skip_all => 'sending SIGINT on Windows terminates the test itself';
}

my $node = PostgreSQL::Test::Cluster->new('main');
$node->init;
$node->start;

# Refreshing these is only slow outside the postgres database, so dumping is
# fast but restoring is not.  Sleep longer than poll_query_until waits, so
# that a leftover REFRESH reliably fails the final check.
my $sleep = 3 * $PostgreSQL::Test::Utils::timeout_default;
$node->safe_psql('postgres',
	join('',
		map {
			"CREATE MATERIALIZED VIEW mv$_ AS SELECT 1 FROM pg_sleep(CASE WHEN current_database() = 'postgres' THEN 0 ELSE $sleep END);"
		} 1 .. 3));

my $dumpfile = PostgreSQL::Test::Utils::tempdir . '/dump.custom';
$node->command_ok(
	[ 'pg_dump', '--format' => 'custom', '--file' => $dumpfile, 'postgres' ],
	'pg_dump');

foreach my $jobs (1, 2)
{
	my $dbname = "restored_j$jobs";
	$node->safe_psql('postgres', "CREATE DATABASE $dbname");

	my $stderr;
	my $h = IPC::Run::start(
		[
			'pg_restore', '--jobs' => $jobs,
			'--dbname' => $node->connstr($dbname), $dumpfile,
		],
		'2>' => \$stderr,
		IPC::Run::timeout($PostgreSQL::Test::Utils::timeout_default));

	# Wait until every worker is refreshing, so that no command is in flight
	# when the signal arrives.
	$node->poll_query_until('postgres',
		"SELECT count(*) >= $jobs FROM pg_stat_activity WHERE datname = '$dbname' AND query ~ '^REFRESH'"
	) or die "timed out waiting for pg_restore to start refreshing";

	$h->signal('INT');
	$h->finish;

	is($? >> 8, 1, "pg_restore --jobs=$jobs exited because of the cancel");
	like(
		$stderr,
		qr/terminated by user/,
		"pg_restore --jobs=$jobs reported the cancel");
	unlike($stderr, qr/could not execute query/,
		"pg_restore --jobs=$jobs did not report the cancelled query");
	ok( $node->poll_query_until(
			'postgres',
			"SELECT count(*) = 0 FROM pg_stat_activity WHERE datname = '$dbname'"
		),
		"no queries left running after pg_restore --jobs=$jobs exited");
}

done_testing();
