
# Copyright (c) 2026, PostgreSQL Global Development Group

use strict;
use warnings FATAL => 'all';

use PostgreSQL::Test::Cluster;
use PostgreSQL::Test::Utils;
use Test::More;
use Time::HiRes qw(usleep);

my $node = PostgreSQL::Test::Cluster->new('main');
$node->init;
$node->start;

# libpq only requests the goaway protocol extension when it is allowed to use
# protocol version 3.2 or higher, which it is not by default.
my $psql = $node->background_psql('postgres',
	connstr => $node->connstr('postgres') . " max_protocol_version=latest");

# A session that did not request the extension should never get a GoAway.
my $psql_no_goaway = $node->background_psql('postgres',
	connstr => $node->connstr('postgres') . " max_protocol_version=3.0");

# Confirm connection works
my $result = $psql->query_safe("SELECT 'before_goaway'");
like($result, qr/before_goaway/, 'connection works before smart shutdown');
$psql_no_goaway->query_safe("SELECT 'before_goaway'");

# Initiate smart shutdown without waiting for it to complete
$node->command_ok(
	[ 'pg_ctl', 'stop', '-D', $node->data_dir, '-m', 'smart', '--no-wait' ],
	'pg_ctl smart shutdown');

# The backend sends GoAway once it processes the smart shutdown signal.
# Poll with queries until psql reports it.
my $saw_goaway = 0;
my $deadline = time() + $PostgreSQL::Test::Utils::timeout_default;
while (time() < $deadline)
{
	my $out = $psql->query("SELECT 'after_goaway'");
	if ($psql->{stderr} =~ /Server requested graceful disconnect when convenient \(GoAway\)/)
	{
		$saw_goaway = 1;
		# The query should still have succeeded
		like($out, qr/after_goaway/, 'query still works after GoAway');
		last;
	}
	usleep(50_000);
}
ok($saw_goaway, 'psql reported GoAway notice during smart shutdown');

# The backend of the other session was told about the smart shutdown at the
# same time, so if it wrongly sent a GoAway it has done so by now.  psql
# would report it after the next query.  Run two queries, so that a GoAway
# that arrives just after the first one is noticed too.
my $no_goaway_stderr = '';
for (my $i = 0; $i < 2; $i++)
{
	$psql_no_goaway->query("SELECT 'after_goaway'");
	$no_goaway_stderr .= $psql_no_goaway->{stderr};
}
unlike($no_goaway_stderr, qr/GoAway/,
	'no GoAway for a session that did not request the extension');

$psql->quit;
$psql_no_goaway->quit;

# Now that all sessions are gone the smart shutdown can complete.
my $pidfile = $node->data_dir . '/postmaster.pid';
$deadline = time() + $PostgreSQL::Test::Utils::timeout_default;
usleep(50_000) while (-e $pidfile && time() < $deadline);
ok(!-e $pidfile, 'smart shutdown completed after the sessions disconnected');

done_testing();
