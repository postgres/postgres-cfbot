# Copyright (c) 2026, PostgreSQL Global Development Group

use strict;
use warnings FATAL => 'all';

use PostgreSQL::Test::Cluster;
use PostgreSQL::Test::Utils;
use Test::More;

# -----------------------------------------------------------------------
# 1. pg_prewarm NOT in shared_preload_libraries -> disabled,
#    extension 1.2 -> 1.3 upgrade, skipped status, and verification that
#    calling autoprewarm_startup_status() before the leader starts does
#    not suppress initial prewarming.
# -----------------------------------------------------------------------
my $node_nopreload = PostgreSQL::Test::Cluster->new('nopreload');
$node_nopreload->init;
$node_nopreload->append_conf('postgresql.conf',
	'pg_prewarm.autoprewarm_interval = 0');
$node_nopreload->start;

# Test extension upgrade path from 1.2 -> 1.3
$node_nopreload->safe_psql('postgres',
	"CREATE EXTENSION pg_prewarm VERSION '1.2';");
my ($ret, $stdout, $stderr) = $node_nopreload->psql('postgres',
	'SELECT * FROM autoprewarm_startup_status();');
isnt($ret, 0, 'autoprewarm_startup_status does not exist in version 1.2');

$node_nopreload->safe_psql('postgres',
	"ALTER EXTENSION pg_prewarm UPDATE TO '1.3';");

# Without shared_preload_libraries, status must be disabled
my $res = $node_nopreload->safe_psql('postgres',
	"SELECT status, prewarmed_blocks, total_blocks IS NULL FROM autoprewarm_startup_status();"
);
is($res, 'disabled|0|t',
	'not preloaded: autoprewarm_startup_status returns disabled');

# Populate a table and dump autoprewarm.blocks so we can test manual startup
$node_nopreload->safe_psql('postgres',
		"CREATE TABLE t1(c1 int);\n"
	  . "INSERT INTO t1 SELECT generate_series(1, 500);\n"
	  . "SELECT pg_prewarm('t1', 'buffer');");
my $dumped =
  $node_nopreload->safe_psql('postgres', 'SELECT autoprewarm_dump_now();');
like($dumped, qr/^[1-9][0-9]*$/,
	'not preloaded: autoprewarm_dump_now succeeded');

# Still disabled after dump_now if worker was never started
$res = $node_nopreload->safe_psql('postgres',
	"SELECT status, prewarmed_blocks, total_blocks IS NULL FROM autoprewarm_startup_status();"
);
is($res, 'disabled|0|t',
	'not preloaded: still disabled after autoprewarm_dump_now');

# Starting the worker manually after autoprewarm_dump_now() already overwrote
# autoprewarm.blocks should skip initial prewarming and report 'skipped'.
$node_nopreload->safe_psql('postgres', 'SELECT autoprewarm_start_worker();');
$node_nopreload->poll_query_until('postgres',
	"SELECT status = 'skipped' FROM autoprewarm_startup_status();")
  or die 'timed out waiting for skipped status after dump_now + start_worker';

$res = $node_nopreload->safe_psql('postgres',
	"SELECT status, prewarmed_blocks, total_blocks IS NULL FROM autoprewarm_startup_status();"
);
is($res, 'skipped|0|t',
	'dump_now before worker start: status is skipped|0|NULL');

# Restart without shared_preload_libraries so autoprewarm.blocks exists on disk
# and shared memory is fresh.
$node_nopreload->restart;

# Calling autoprewarm_startup_status() first creates the DSM segment before
# the leader starts; calling autoprewarm_start_worker() afterwards must still
# preload blocks instead of silently skipping.
$res = $node_nopreload->safe_psql('postgres',
	"SELECT status, prewarmed_blocks, total_blocks IS NULL FROM autoprewarm_startup_status();"
);
is($res, 'disabled|0|t',
	'not preloaded after restart: disabled before manual worker start');

my $log_offset = -s $node_nopreload->logfile;
$node_nopreload->safe_psql('postgres', 'SELECT autoprewarm_start_worker();');

$node_nopreload->poll_query_until('postgres',
	"SELECT status = 'done' FROM autoprewarm_startup_status();")
  or die 'timed out waiting for manually started autoprewarm to finish';

$res = $node_nopreload->safe_psql('postgres',
	'SELECT status, prewarmed_blocks, total_blocks FROM autoprewarm_startup_status();'
);
my ($status, $prewarmed, $total) = split(/\|/, $res);
is($status, 'done', 'manual start after early status probe reached done');
cmp_ok($prewarmed, '>', 0,
	'early status probe did not suppress initial prewarming');
cmp_ok($total, '>=', $prewarmed,
	'total_blocks >= prewarmed_blocks after manual start');

# Verify counts match server log
my $log = slurp_file($node_nopreload->logfile, $log_offset);
like(
	$log,
	qr/autoprewarm successfully prewarmed \Q$prewarmed\E of \Q$total\E previously-loaded blocks/,
	'manual start status counts match server log');

$node_nopreload->stop;

# -----------------------------------------------------------------------
# 2. Main preloaded node:
#    - fresh start without autoprewarm.blocks -> done|0|0
#    - permissions check (unprivileged vs pg_read_all_stats)
#    - normal dump + restart preload + log verification
#    - hot standby replica test
#    - corrupt autoprewarm.blocks -> failed
#    - pg_prewarm.autoprewarm = off -> disabled
# -----------------------------------------------------------------------
my $node = PostgreSQL::Test::Cluster->new('main');
$node->init(
	allows_streaming => 1,
	auth_extra =>
	  [ '--create-role', 'unpriv_user', '--create-role', 'stats_user', ]);
$node->append_conf(
	'postgresql.conf',
	qq{shared_preload_libraries = 'pg_prewarm'
pg_prewarm.autoprewarm = on
pg_prewarm.autoprewarm_interval = 0});
$node->start;

$node->safe_psql('postgres', 'CREATE EXTENSION pg_prewarm;');

# No autoprewarm.blocks file on fresh data dir -> done with 0 / 0
$node->poll_query_until('postgres',
	"SELECT status = 'done' FROM autoprewarm_startup_status();")
  or die 'timed out waiting for autoprewarm on fresh data dir';

$res = $node->safe_psql('postgres',
	'SELECT status, prewarmed_blocks, total_blocks FROM autoprewarm_startup_status();'
);
is($res, 'done|0|0', 'no autoprewarm.blocks: returns done|0|0');

# Permissions test: unprivileged role denied, pg_read_all_stats allowed
$node->safe_psql('postgres',
		"CREATE ROLE unpriv_user LOGIN;\n"
	  . "CREATE ROLE stats_user LOGIN IN ROLE pg_read_all_stats;");

($ret, $stdout, $stderr) = $node->psql(
	'postgres',
	'SELECT * FROM autoprewarm_startup_status();',
	extra_params => [ '--username' => 'unpriv_user' ]);
isnt($ret, 0, 'unprivileged user cannot call autoprewarm_startup_status');
like(
	$stderr,
	qr/permission denied for function autoprewarm_startup_status/,
	'unprivileged user gets permission denied');

$res = $node->safe_psql(
	'postgres',
	'SELECT status FROM autoprewarm_startup_status();',
	extra_params => [ '--username' => 'stats_user' ]);
is($res, 'done',
	'pg_read_all_stats member can call autoprewarm_startup_status');

# Populate data, dump buffers, and restart to test normal preload
$node->safe_psql('postgres',
		"CREATE TABLE t2(c1 int);\n"
	  . "INSERT INTO t2 SELECT generate_series(1, 500);\n"
	  . "SELECT pg_prewarm('t2', 'buffer');");
$dumped = $node->safe_psql('postgres', 'SELECT autoprewarm_dump_now();');
like($dumped, qr/^[1-9][0-9]*$/, 'main node: autoprewarm_dump_now succeeded');

$log_offset = -s $node->logfile;
$node->restart;

$node->poll_query_until('postgres',
	"SELECT status = 'done' FROM autoprewarm_startup_status();")
  or die 'timed out waiting for autoprewarm preload after restart';

$res = $node->safe_psql('postgres',
	'SELECT status, prewarmed_blocks, total_blocks FROM autoprewarm_startup_status();'
);
($status, $prewarmed, $total) = split(/\|/, $res);
is($status, 'done', 'normal restart preload reached done');
cmp_ok($prewarmed, '>', 0, 'normal restart prewarmed > 0 blocks');
cmp_ok($total, '>=', $prewarmed,
	'normal restart total_blocks >= prewarmed_blocks');

$log = slurp_file($node->logfile, $log_offset);
like(
	$log,
	qr/autoprewarm successfully prewarmed \Q$prewarmed\E of \Q$total\E previously-loaded blocks/,
	'normal restart status counts match server log');

# -----------------------------------------------------------------------
# 3. Hot standby replica test
# -----------------------------------------------------------------------
my $backup_name = 'my_backup';
$node->backup($backup_name);

my $standby = PostgreSQL::Test::Cluster->new('standby');
$standby->init_from_backup($node, $backup_name, has_streaming => 1);
$standby->append_conf(
	'postgresql.conf',
	qq{shared_preload_libraries = 'pg_prewarm'
pg_prewarm.autoprewarm = on
pg_prewarm.autoprewarm_interval = 0});
$standby->start;

is($standby->safe_psql('postgres', 'SELECT pg_is_in_recovery();'),
	't', 'standby is in recovery');

$standby->poll_query_until('postgres',
	"SELECT status = 'done' FROM autoprewarm_startup_status();")
  or die 'timed out waiting for standby initial autoprewarm';

# Ensure table blocks are loaded on standby and dump them
$standby->safe_psql('postgres', 'SELECT count(*) FROM t2;');
$dumped = $standby->safe_psql('postgres', 'SELECT autoprewarm_dump_now();');
like($dumped, qr/^[1-9][0-9]*$/, 'standby: autoprewarm_dump_now succeeded');

my $standby_log_offset = -s $standby->logfile;
$standby->restart;

is($standby->safe_psql('postgres', 'SELECT pg_is_in_recovery();'),
	't', 'standby is still in recovery after restart');

$standby->poll_query_until('postgres',
	"SELECT status = 'done' FROM autoprewarm_startup_status();")
  or die 'timed out waiting for standby autoprewarm after restart';

$res = $standby->safe_psql('postgres',
	'SELECT status, prewarmed_blocks, total_blocks FROM autoprewarm_startup_status();'
);
($status, $prewarmed, $total) = split(/\|/, $res);
is($status, 'done', 'standby restart preload reached done');
cmp_ok($prewarmed, '>', 0, 'standby prewarmed > 0 blocks');
cmp_ok($total, '>=', $prewarmed, 'standby total_blocks >= prewarmed_blocks');

my $standby_log = slurp_file($standby->logfile, $standby_log_offset);
like(
	$standby_log,
	qr/autoprewarm successfully prewarmed \Q$prewarmed\E of \Q$total\E previously-loaded blocks/,
	'standby status counts match server log');

$standby->stop;

# -----------------------------------------------------------------------
# 4. Corrupt autoprewarm.blocks must transition to 'failed' instead of
#    remaining stuck in 'loading'.
# -----------------------------------------------------------------------
$node->stop;

my $dumpfile = $node->data_dir . '/autoprewarm.blocks';
open(my $fh, '>', $dumpfile) or die "could not open $dumpfile: $!";
print $fh "<<5>>\ngarbage,line\n";
close($fh);

$node->start;

$node->poll_query_until('postgres',
	"SELECT status = 'failed' FROM autoprewarm_startup_status();")
  or die 'timed out waiting for corrupt autoprewarm.blocks to report failed';

$res = $node->safe_psql('postgres',
	"SELECT status, prewarmed_blocks, total_blocks IS NULL FROM autoprewarm_startup_status();"
);
is($res, 'failed|0|t', 'corrupt autoprewarm.blocks: returns failed|0|NULL');

# -----------------------------------------------------------------------
# 5. Preloaded with pg_prewarm.autoprewarm = off -> disabled
# -----------------------------------------------------------------------
$node->append_conf('postgresql.conf', 'pg_prewarm.autoprewarm = off');
$node->restart;

$res = $node->safe_psql('postgres',
	"SELECT status, prewarmed_blocks, total_blocks IS NULL FROM autoprewarm_startup_status();"
);
is($res, 'disabled|0|t',
	'autoprewarm = off: autoprewarm_startup_status returns disabled');

$node->stop;

done_testing();
