
# Copyright (c) 2021-2026, PostgreSQL Global Development Group

use strict;
use warnings FATAL => 'all';

use PostgreSQL::Test::Cluster;
use PostgreSQL::Test::Utils;
use Test::More;


my $node = PostgreSQL::Test::Cluster->new('main');

$node->init('auth_extra' => [ '--create-role', 'test_user' ]);
$node->append_conf(
	'postgresql.conf',
	qq{shared_preload_libraries = 'pg_prewarm'
    pg_prewarm.autoprewarm = true
    pg_prewarm.autoprewarm_interval = 0});
$node->start;

# setup
$node->safe_psql("postgres",
		"CREATE EXTENSION pg_prewarm;\n"
	  . "CREATE TABLE test(c1 int, c2 text);\n"
	  . "ALTER TABLE test ALTER COLUMN c2 SET STORAGE EXTERNAL;\n"
	  . "INSERT INTO test SELECT generate_series(1, 100), "
	  . "repeat('1234567890', 300);\n"
	  . "CREATE INDEX test_idx ON test(c1);\n"
	  . "VACUUM test;\n"
	  . "CREATE ROLE test_user LOGIN;");

# test read mode
my $result =
  $node->safe_psql("postgres", "SELECT pg_prewarm('test', 'read');");
like($result, qr/^[1-9][0-9]*$/, 'read mode succeeded');

# test buffer_mode
$result =
  $node->safe_psql("postgres", "SELECT pg_prewarm('test', 'buffer');");
like($result, qr/^[1-9][0-9]*$/, 'buffer mode succeeded');

# prefetch mode might or might not be available
my ($cmdret, $stdout, $stderr) =
  $node->psql("postgres", "SELECT pg_prewarm('test', 'prefetch');");
ok( (        $stdout =~ qr/^[1-9][0-9]*$/
		  or $stderr =~ qr/prefetch is not supported by this build/),
	'prefetch mode succeeded');

# test include_toast
my $without_toast = $node->safe_psql("postgres", "SELECT pg_prewarm('test');");
my $with_toast = $node->safe_psql("postgres",
        "SELECT pg_prewarm('test', include_toast => true);");
cmp_ok($with_toast, '>', $without_toast,
        'include_toast prewarms extra blocks');

# include_toast on a relation without a TOAST table is a no-op
$result = $node->safe_psql("postgres",
        "SELECT pg_prewarm('test_idx', include_toast => true);");
like($result, qr/^[1-9][0-9]*$/, 'include_toast on index succeeded');

# include_toast can only be used with the main fork
($cmdret, $stdout, $stderr) = $node->psql("postgres",
        "SELECT pg_prewarm('test', fork => 'vm', include_toast => true);");
ok($stderr =~ /include_toast can only be used with the "main" fork/,
        'include_toast with non-main fork failed as expected');

# include_toast cannot be used with a block range
($cmdret, $stdout, $stderr) = $node->psql("postgres",
        "SELECT pg_prewarm('test', first_block => 0, include_toast => true);");
ok($stderr =~ /include_toast cannot be used with first_block or last_block/,
        'include_toast with first_block failed as expected');
($cmdret, $stdout, $stderr) = $node->psql("postgres",
        "SELECT pg_prewarm('test', last_block => 0, include_toast => true);");
ok($stderr =~ /include_toast cannot be used with first_block or last_block/,
        'include_toast with last_block failed as expected');

my $toastoid = $node->safe_psql("postgres",
        "SELECT reltoastrelid FROM pg_class WHERE relname = 'test'");

# test_user should be unable to prewarm table/index/TOAST without privileges
($cmdret, $stdout, $stderr) = $node->psql(
	"postgres",
	"SELECT pg_prewarm('test');",
	extra_params => [ '--username' => 'test_user' ]);
ok($stderr =~ /permission denied for table test/,
	'pg_prewarm failed as expected');
($cmdret, $stdout, $stderr) = $node->psql(
	"postgres",
	"SELECT pg_prewarm('test_idx');",
	extra_params => [ '--username' => 'test_user' ]);
ok($stderr =~ /permission denied for index test_idx/,
	'pg_prewarm failed as expected');
($cmdret, $stdout, $stderr) =  $node->psql(
        "postgres", "SELECT pg_prewarm($toastoid);",
        extra_params => [ '--username' => 'test_user' ]);
ok($stderr =~ /permission denied for table pg_toast_\d+/,
        'pg_prewarm on toast failed as expected');

# test_user should be able to prewarm table/index/TOAST with privileges
$node->safe_psql("postgres", "GRANT SELECT ON test TO test_user;");
$result = $node->safe_psql(
	"postgres",
	"SELECT pg_prewarm('test');",
	extra_params => [ '--username' => 'test_user' ]);
like($result, qr/^[1-9][0-9]*$/, 'pg_prewarm succeeded as expected');
$result = $node->safe_psql(
	"postgres",
	"SELECT pg_prewarm('test_idx');",
	extra_params => [ '--username' => 'test_user' ]);
like($result, qr/^[1-9][0-9]*$/, 'pg_prewarm succeeded as expected');
$result = $node->safe_psql(
        "postgres", "SELECT pg_prewarm($toastoid);",
        extra_params => [ '--username' => 'test_user' ]);
like($result, qr/^[1-9][0-9]*$/, 'pg_prewarm on toast succeeded as expected');

# test autoprewarm_dump_now()
$result = $node->safe_psql("postgres", "SELECT autoprewarm_dump_now();");
like($result, qr/^[1-9][0-9]*$/, 'autoprewarm_dump_now succeeded');

# restart, to verify that auto prewarm actually works
$node->restart;

$node->wait_for_log(
	"autoprewarm successfully prewarmed [1-9][0-9]* of [0-9]+ previously-loaded blocks"
);

$node->stop;

# control file should indicate normal shut down
command_like(
	[ 'pg_controldata', $node->data_dir() ],
	qr/Database cluster state:\s*shut down/,
	'cluster shut down normally');

done_testing();
