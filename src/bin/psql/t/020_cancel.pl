
# Copyright (c) 2021-2026, PostgreSQL Global Development Group

use strict;
use warnings FATAL => 'all';

use PostgreSQL::Test::Cluster;
use PostgreSQL::Test::Utils;
use Test::More;
use Time::HiRes qw(usleep);

# Test query canceling by sending SIGINT to a running psql
if ($windows_os)
{
	plan skip_all => 'sending SIGINT on Windows terminates the test itself';
}

my $node = PostgreSQL::Test::Cluster->new('main');
$node->init;
$node->start;

local %ENV = $node->_get_env();

my ($stdin, $stdout, $stderr);
my $h = IPC::Run::start(
	[
		'psql', '--no-psqlrc', '--set' => 'ON_ERROR_STOP=1',
	],
	'<' => \$stdin,
	'>' => \$stdout,
	'2>' => \$stderr);

# Send sleep command and wait until the server has registered it
$stdin = "select pg_sleep($PostgreSQL::Test::Utils::timeout_default);\n";
pump $h while length $stdin;
$node->poll_query_until('postgres',
	q{SELECT (SELECT count(*) FROM pg_stat_activity WHERE query ~ '^select pg_sleep') > 0;}
) or die "timed out";

# Send cancel request
$h->signal('INT');

my $result = finish $h;

ok(!$result, 'query failed as expected');
like(
	$stderr,
	qr/canceling statement due to user request/,
	'query was canceled');

# Cancel a query that is followed by more commands on the same line.  The
# rest of the line should not be executed.  (Without ON_ERROR_STOP, as
# that would stop at the error anyway.)
$node->safe_psql('postgres', 'CREATE TABLE cancel_log (t text)');
($stdin, $stdout, $stderr) = ('', '', '');
$h = IPC::Run::start(
	[ 'psql', '--no-psqlrc' ],
	'<' => \$stdin,
	'>' => \$stdout,
	'2>' => \$stderr);

$stdin =
  "select pg_sleep($PostgreSQL::Test::Utils::timeout_default); insert into cancel_log values ('same line');\n";
pump $h while length $stdin;
$node->poll_query_until('postgres',
	q{SELECT (SELECT count(*) FROM pg_stat_activity WHERE query ~ '^select pg_sleep') > 0;}
) or die "timed out";

$h->signal('INT');
finish $h;

like(
	$stderr,
	qr/canceling statement due to user request/,
	'query followed by more commands was canceled');
is($node->safe_psql('postgres', 'SELECT count(*) FROM cancel_log'),
	'0', 'rest of the line is not executed after cancel');

# Cancel a large object command, using a lock to make it block.
my $lo_file = PostgreSQL::Test::Utils::tempdir . '/lo_import.txt';
append_to_file($lo_file, 'some data');
my $locker = $node->background_psql('postgres');
$locker->query_safe(
	'BEGIN; LOCK pg_largeobject_metadata IN ACCESS EXCLUSIVE MODE;');

($stdin, $stdout, $stderr) = ('', '', '');
$h = IPC::Run::start(
	[ 'psql', '--no-psqlrc', '--command' => "\\lo_import '$lo_file'" ],
	'<' => \$stdin,
	'>' => \$stdout,
	'2>' => \$stderr);
$node->poll_query_until('postgres',
	q{SELECT count(*) > 0 FROM pg_locks WHERE relation = 'pg_largeobject_metadata'::regclass AND NOT granted;}
) or die "timed out";

$h->signal('INT');

# Wait for the cancel to be processed before releasing the lock, so that
# \lo_import cannot succeed because of that.
$node->poll_query_until('postgres',
	q{SELECT count(*) = 0 FROM pg_locks WHERE relation = 'pg_largeobject_metadata'::regclass AND NOT granted;}
) or die "timed out";
finish $h;
$locker->query_safe('ROLLBACK;');
$locker->quit;

like(
	$stderr,
	qr/canceling statement due to user request/,
	'\lo_import was canceled');

done_testing();
