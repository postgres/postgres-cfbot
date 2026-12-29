# Copyright (c) 2026, PostgreSQL Global Development Group
#
# Tests for asynchronous background relation segment reclamation
# (defer_relation_unlink and B_REL_RECLAIMER).

use strict;
use warnings FATAL => 'all';
use File::Basename;
use File::Path qw(make_path);
use PostgreSQL::Test::Cluster;
use PostgreSQL::Test::Utils;
use Test::More;

sub poll_reclaim_empty
{
	my ($node, $spc_oid) = @_;
	my $fn = defined($spc_oid) ? "pg_ls_tmpdir($spc_oid)" : 'pg_ls_tmpdir()';

	$node->poll_query_until('postgres',
		qq{SELECT count(*) = 0 FROM $fn WHERE name LIKE 'pgsql\\_tmpdrop.%'})
	  or die "timed out waiting for $fn to drain on " . $node->name;
}

sub poll_worker_state
{
	my ($node, $want_running) = @_;
	my $cond = $want_running ? '= 1' : '= 0';

	$node->poll_query_until('postgres',
		qq{SELECT count(*) $cond FROM pg_stat_activity WHERE backend_type = 'relation reclaimer'})
	  or die "timed out waiting for relation reclaimer state=$want_running on "
	  . $node->name;
}

sub plant_dummy_dropfile
{
	my ($tmpdir, $name, $bytes) = @_;
	make_path($tmpdir);
	my $path = "$tmpdir/$name";
	open my $fh, '>:raw', $path or die "open $path: $!";
	print $fh ("\0" x $bytes) if $bytes > 0;
	close $fh or die "close $path: $!";
	return $path;
}

sub release_reclaim_wait
{
	my ($node, $point) = @_;
	$node->safe_psql('postgres', "SELECT injection_points_detach('$point')");
	$node->psql('postgres', "SELECT injection_points_wakeup('$point')");
}

# 1. Start primary with default defer_relation_unlink = on and streaming standby.
my $primary = PostgreSQL::Test::Cluster->new('primary');
$primary->init(allows_streaming => 1);
$primary->append_conf(
	'postgresql.conf', qq(
allow_in_place_tablespaces = on
wal_keep_size = '128MB'
));
$primary->start;

is($primary->safe_psql('postgres', 'SHOW defer_relation_unlink'),
	'on', 'defer_relation_unlink defaults to on');
poll_worker_state($primary, 1);

is( $primary->safe_psql(
		'postgres',
		q{SELECT wait_event FROM pg_stat_activity WHERE backend_type = 'relation reclaimer'}
	),
	'RelReclaimerMain',
	'relation reclaimer reports RelReclaimerMain wait event when idle');

my $have_inj = ($ENV{enable_injection_points} // '') eq 'yes'
  && $primary->check_extension('injection_points');
$primary->safe_psql('postgres', 'CREATE EXTENSION injection_points')
  if $have_inj;

my $backup_name = 'base_backup';
$primary->backup($backup_name);

my $standby = PostgreSQL::Test::Cluster->new('standby');
$standby->init_from_backup($primary, $backup_name, has_streaming => 1);
$standby->start;
poll_worker_state($standby, 1);

# 2. Standby defers MAIN_FORKNUM segment 0 on DROP TABLE, TRUNCATE, and
#    ROLLBACK of CREATE TABLE; pg_basebackup + pg_verifybackup skip pending
#    files; crash-restart and clean fast-restart with GUC off still drain.
$primary->safe_psql(
	'postgres', q{
	CREATE TABLE t_standby (id int, pad text);
	ALTER TABLE t_standby ALTER COLUMN pad SET STORAGE EXTERNAL;
	INSERT INTO t_standby SELECT g, repeat('x', 2000) FROM generate_series(1, 1200) g;
	CREATE TABLE t_trunc (id int, pad text);
	ALTER TABLE t_trunc ALTER COLUMN pad SET STORAGE EXTERNAL;
	INSERT INTO t_trunc SELECT g, repeat('y', 2000) FROM generate_series(1, 1200) g;
});
$primary->wait_for_replay_catchup($standby);

if ($have_inj)
{
	$standby->safe_psql('postgres',
		"SELECT injection_points_attach('relreclaim-before-file', 'wait')");

	$primary->safe_psql('postgres', 'DROP TABLE t_standby');
	$primary->wait_for_replay_catchup($standby);

	$standby->poll_query_until(
		'postgres',
		q{SELECT count(*) > 0 FROM pg_ls_tmpdir() WHERE name LIKE 'pgsql\_tmpdrop.%\_main.0.%'}
	) or die 'standby did not detach MAIN_FORKNUM segment 0';
	pass('standby detaches MAIN_FORKNUM segment 0 into base/pgsql_tmp');

	# pg_basebackup and pg_verifybackup must succeed and skip pending files.
	my $bkdir = $standby->backup_dir . '/verify_pending';
	$standby->command_ok(
		[ 'pg_basebackup', '-D', $bkdir, '-X', 'none', '-c', 'fast' ],
		'pg_basebackup succeeds while deferred unlink files are pending');
	$standby->command_ok([ 'pg_verifybackup', '-n', $bkdir ],
		'pg_verifybackup succeeds on backup taken with pending deferred files');
	my @bk_left = glob("$bkdir/base/pgsql_tmp/pgsql_tmpdrop.*");
	is(scalar(@bk_left), 0, 'pg_basebackup omits pgsql_tmpdrop.* files');

	# Immediate crash-stop and restart with defer_relation_unlink = off must
	# still drain leftover files and then stop the worker.
	$standby->stop('immediate');
	$standby->append_conf('postgresql.conf',
		"defer_relation_unlink = off\nremove_temp_files_after_crash = off\n");
	$standby->start;
	poll_reclaim_empty($standby);
	poll_worker_state($standby, 0);
	pass('crash-restart with GUC off and remove_temp_files_after_crash=off drains leftovers');

	# Re-enable, park again, and verify clean fast-restart with GUC off.
	$standby->append_conf('postgresql.conf', "defer_relation_unlink = on\n");
	$standby->reload;
	poll_worker_state($standby, 1);
	$standby->safe_psql('postgres',
		"SELECT injection_points_attach('relreclaim-before-file', 'wait')");

	$primary->safe_psql('postgres', 'TRUNCATE t_trunc');
	$primary->wait_for_replay_catchup($standby);
	$standby->poll_query_until(
		'postgres',
		q{SELECT count(*) > 0 FROM pg_ls_tmpdir() WHERE name LIKE 'pgsql\_tmpdrop.%\_main.0.%'}
	) or die 'standby did not detach truncated MAIN_FORKNUM segment 0';

	# Release the worker, wait for the truncated segment to drain, then test
	# clean fast-restart with defer_relation_unlink = off by planting a file
	# while stopped and confirming startup still drains it and exits the worker.
	release_reclaim_wait($standby, 'relreclaim-before-file');
	poll_reclaim_empty($standby);

	$standby->stop('fast');
	plant_dummy_dropfile($standby->data_dir . '/base/pgsql_tmp',
		'pgsql_tmpdrop.5.77777_main.0.1.1.1', 65536);
	$standby->append_conf('postgresql.conf', "defer_relation_unlink = off\n");
	$standby->start;
	poll_reclaim_empty($standby);
	poll_worker_state($standby, 0);
	pass('clean restart with GUC off drains leftovers and exits worker');

	$standby->append_conf('postgresql.conf', "defer_relation_unlink = on\n");
	$standby->reload;
	poll_worker_state($standby, 1);
}
else
{
	$primary->safe_psql('postgres', 'DROP TABLE t_standby; TRUNCATE t_trunc;');
	$primary->wait_for_replay_catchup($standby);
	poll_reclaim_empty($standby);
}

# ROLLBACK of CREATE TABLE + INSERT
$primary->safe_psql(
	'postgres', q{
	BEGIN;
	CREATE TABLE t_abort (id int, pad text);
	ALTER TABLE t_abort ALTER COLUMN pad SET STORAGE EXTERNAL;
	INSERT INTO t_abort SELECT g, repeat('z', 2000) FROM generate_series(1, 1200) g;
	ROLLBACK;
});
$primary->wait_for_replay_catchup($standby);
poll_reclaim_empty($primary);
poll_reclaim_empty($standby);

# 3. Non-default tablespace (in-place): pending files, pg_basebackup,
#    DROP TABLESPACE inline drain (primary + standby tblspc_redo).
$primary->safe_psql('postgres', "CREATE TABLESPACE ts_reclaim LOCATION ''");
my $ts_oid = $primary->safe_psql('postgres',
	"SELECT oid FROM pg_tablespace WHERE spcname = 'ts_reclaim'");
$primary->safe_psql(
	'postgres', q{
	CREATE TABLE t_ts (id int, pad text) TABLESPACE ts_reclaim;
	ALTER TABLE t_ts ALTER COLUMN pad SET STORAGE EXTERNAL;
	INSERT INTO t_ts SELECT g, repeat('t', 2000) FROM generate_series(1, 1200) g;
});
$primary->wait_for_replay_catchup($standby);

if ($have_inj)
{
	$standby->safe_psql('postgres',
		"SELECT injection_points_attach('relreclaim-before-file', 'wait')");
	$primary->safe_psql('postgres', 'DROP TABLE t_ts');
	$primary->wait_for_replay_catchup($standby);

	$standby->poll_query_until('postgres',
		qq{SELECT count(*) > 0 FROM pg_ls_tmpdir($ts_oid) WHERE name LIKE 'pgsql\\_tmpdrop.%'})
	  or die 'standby did not detach segment in non-default tablespace';

	my $bkts = $standby->backup_dir . '/verify_ts_pending';
	$standby->command_ok(
		[ 'pg_basebackup', '-D', $bkts, '-X', 'none', '-c', 'fast' ],
		'pg_basebackup succeeds with pending files in non-default tablespace');
	$standby->command_ok([ 'pg_verifybackup', '-n', $bkts ],
		'pg_verifybackup succeeds with pending files in non-default tablespace');

	# Primary DROP TABLESPACE while standby worker is paused exercises inline
	# drain in tblspc_redo().  Plant a file on primary too so primary
	# DropTableSpace() exercises inline drain before TablespaceCreateLock.
	my @ts_ver_dirs = glob($primary->data_dir . "/pg_tblspc/$ts_oid/PG_*");
	$primary->safe_psql('postgres',
		"SELECT injection_points_attach('relreclaim-before-file', 'wait')");
	plant_dummy_dropfile($ts_ver_dirs[0] . '/pgsql_tmp',
		'pgsql_tmpdrop.5.88888_main.1.1.1.1', 32768);
	$primary->safe_psql('postgres', 'DROP TABLESPACE ts_reclaim');
	$primary->wait_for_replay_catchup($standby);

	is($primary->safe_psql('postgres',
		"SELECT count(*) FROM pg_tablespace WHERE spcname = 'ts_reclaim'"),
		'0', 'DROP TABLESPACE drained deferred segments inline on primary');
	is($standby->safe_psql('postgres',
		"SELECT count(*) FROM pg_tablespace WHERE spcname = 'ts_reclaim'"),
		'0', 'DROP TABLESPACE replayed and drained deferred segments on standby');

	release_reclaim_wait($primary, 'relreclaim-before-file');
	release_reclaim_wait($standby, 'relreclaim-before-file');
}
else
{
	$primary->safe_psql('postgres',
		'DROP TABLE t_ts; CHECKPOINT; DROP TABLESPACE ts_reclaim;');
	$primary->wait_for_replay_catchup($standby);
}

# 4. Multi-segment primary MAIN_FORKNUM detachment (small-segment builds).
my $segsize = $primary->safe_psql('postgres',
	"SELECT setting::bigint * current_setting('block_size')::bigint FROM pg_settings WHERE name = 'segment_size'");
if ($segsize <= 1048576 && $have_inj)
{
	$primary->safe_psql(
		'postgres', q{
		CREATE TABLE t_multiseg (id int, pad text);
		ALTER TABLE t_multiseg ALTER COLUMN pad SET STORAGE PLAIN;
		INSERT INTO t_multiseg SELECT g, repeat('m', 4000) FROM generate_series(1, 500) g;
	});
	$primary->safe_psql('postgres',
		"SELECT injection_points_attach('relreclaim-before-file', 'wait')");
	$primary->safe_psql('postgres', 'DROP TABLE t_multiseg');
	$primary->poll_query_until(
		'postgres',
		q{SELECT count(*) > 0 FROM pg_ls_tmpdir() WHERE name LIKE 'pgsql\_tmpdrop.%\_main.1.%'}
	) or die 'primary did not detach multi-segment MAIN_FORKNUM segment >= 1';
	pass('primary detaches multi-segment MAIN_FORKNUM segments >= 1');

	release_reclaim_wait($primary, 'relreclaim-before-file');
	$primary->reload;
	poll_reclaim_empty($primary);
}

# 5. Live SIGHUP on -> off stops worker; on small-segment builds per-session
#    SET defer_relation_unlink = on launches it on demand via
#    PMSIGNAL_START_REL_RECLAIMER, drains, and exits.
$primary->append_conf('postgresql.conf', "defer_relation_unlink = off\n");
$primary->reload;
poll_worker_state($primary, 0);
pass('live SIGHUP on -> off exits relation reclaimer once empty');

if ($segsize <= 1048576)
{
	$primary->safe_psql(
		'postgres', q{
		SET defer_relation_unlink = on;
		CREATE TABLE t_ondemand (id int, pad text);
		ALTER TABLE t_ondemand ALTER COLUMN pad SET STORAGE PLAIN;
		INSERT INTO t_ondemand SELECT g, repeat('d', 4000) FROM generate_series(1, 500) g;
		DROP TABLE t_ondemand;
	});
	poll_reclaim_empty($primary);
	poll_worker_state($primary, 0);
	pass('per-session SET on launches worker on demand, drains, and exits');
}

plant_dummy_dropfile($primary->data_dir . '/base/pgsql_tmp',
	'pgsql_tmpdrop.5.66666_main.1.1.1.1', 32768);
$primary->append_conf('postgresql.conf', "defer_relation_unlink = on\n");
$primary->reload;
poll_worker_state($primary, 1);
poll_reclaim_empty($primary);
pass('re-enabling via SIGHUP relaunches worker and drains pending files');

# Stray reserved OIDs (e.g. pg_tblspc/1664 = GLOBALTABLESPACE_OID) must be
# ignored safely without tripping assertions.
my $stray_tblspc = $primary->data_dir . '/pg_tblspc/1664';
open my $sfh, '>', $stray_tblspc or die "open $stray_tblspc: $!";
close $sfh or die "close $stray_tblspc: $!";
$primary->reload;
poll_worker_state($primary, 1);
is($primary->safe_psql('postgres', 'SELECT 1'),
	'1', 'stray pg_tblspc/1664 entry is ignored without tripping assertions');
unlink($stray_tblspc);

# 6. Symlink guard: non-regular pgsql_tmpdrop.* is unlinked without truncating
#    its target canary (and does not linger or spam warnings).
if (!$windows_os)
{
	my $canary = $primary->basedir . '/symlink_canary.dat';
	open my $cfh, '>:raw', $canary or die "open $canary: $!";
	print $cfh ('CANARY' x 1024);
	close $cfh or die "close $canary: $!";
	my $canary_sz = -s $canary;

	my $tmpdir = $primary->data_dir . '/base/pgsql_tmp';
	make_path($tmpdir);
	symlink($canary, "$tmpdir/pgsql_tmpdrop.5.99999_main.0.1.1.1")
	  or die "symlink failed: $!";
	$primary->reload;
	poll_reclaim_empty($primary);
	is(-s $canary, $canary_sz,
		'symlink guard removes stray symlink without truncating canary target');
}

# 7. Error recovery via sigsetjmp (injection point 'error').
if ($have_inj)
{
	my $log_off = -s $primary->logfile;
	$primary->safe_psql('postgres',
		"SELECT injection_points_attach('relreclaim-before-file', 'error')");
	plant_dummy_dropfile($primary->data_dir . '/base/pgsql_tmp',
		'pgsql_tmpdrop.5.55555_main.1.1.1.1', 16384);
	$primary->reload;

	$primary->wait_for_log(qr/error triggered for injection point relreclaim-before-file/,
		$log_off)
	  or die 'worker did not hit injected error';
	$primary->safe_psql('postgres',
		"SELECT injection_points_detach('relreclaim-before-file')");
	$primary->reload;
	poll_reclaim_empty($primary);
	pass('relation reclaimer recovers from ERROR via sigsetjmp and drains backlog');
}

# 8. Unremovable directory in one tablespace must NOT delay healthy drops in
#    base/pgsql_tmp (producer wakeup interrupts error retry wait).
if (!$windows_os && $> != 0)
{
	$primary->safe_psql('postgres', "CREATE TABLESPACE ts_ro LOCATION ''");
	my $ro_oid = $primary->safe_psql('postgres',
		"SELECT oid FROM pg_tablespace WHERE spcname = 'ts_ro'");
	my @ro_ver = glob($primary->data_dir . "/pg_tblspc/$ro_oid/PG_*");
	my $ro_tmp = $ro_ver[0] . '/pgsql_tmp';
	plant_dummy_dropfile($ro_tmp, 'pgsql_tmpdrop.5.44444_main.1.1.1.1', 16384);
	chmod(0500, $ro_tmp) or die "chmod 0500 $ro_tmp: $!";

	my $log_off = -s $primary->logfile;
	$primary->reload;
	$primary->wait_for_log(qr/could not remove file .*pgsql_tmpdrop\.5\.44444/,
		$log_off)
	  or die 'worker did not log error on read-only tmpdir';

	# Now plant a healthy file in base/pgsql_tmp and wake via reload: it must
	# drain promptly without waiting for the 60s error retry timer.
	plant_dummy_dropfile($primary->data_dir . '/base/pgsql_tmp',
		'pgsql_tmpdrop.5.44445_main.1.1.1.1', 16384);
	$primary->reload;
	poll_reclaim_empty($primary);
	pass('healthy tablespace drains promptly despite error in another tablespace');

	chmod(0700, $ro_tmp) or die "chmod 0700 $ro_tmp: $!";
	$primary->reload;
	poll_reclaim_empty($primary, $ro_oid);
	$primary->safe_psql('postgres', 'DROP TABLESPACE ts_ro');
}

# 9. Bounded ENOSPC rescue in mdzeroextend(): with the worker paused and 3
#    pending files in base/pgsql_tmp, a local ENOSPC injection on an 8 kB
#    INSERT reclaims only 1 file inline and succeeds without touching the
#    remaining 2 files.
if ($have_inj)
{
	$primary->safe_psql('postgres', 'CREATE TABLE t_enospc (a int)');
	$primary->safe_psql('postgres',
		"SELECT injection_points_attach('relreclaim-before-file', 'wait')");
	plant_dummy_dropfile($primary->data_dir . '/base/pgsql_tmp',
		'pgsql_tmpdrop.5.22220_main.1.1.1.1', 16384);
	$primary->reload;
	$primary->poll_query_until(
		'postgres',
		q{SELECT wait_event = 'relreclaim-before-file' FROM pg_stat_activity WHERE backend_type = 'relation reclaimer'}
	) or die 'worker did not park on relreclaim-before-file';

	for my $i (1 .. 3)
	{
		plant_dummy_dropfile($primary->data_dir . '/base/pgsql_tmp',
			"pgsql_tmpdrop.5.2222$i" . "_main.1.1.1.$i", 131072);
	}

	$primary->safe_psql(
		'postgres', q{
		SELECT injection_points_set_local();
		SELECT injection_points_attach('relreclaim-mdzeroextend-enospc', 'notice');
		INSERT INTO t_enospc VALUES (1);
	});

	is($primary->safe_psql('postgres', 'SELECT count(*) FROM t_enospc'),
		'1', 'ENOSPC rescue in mdzeroextend retries and succeeds');
	is( $primary->safe_psql(
			'postgres',
			q{SELECT count(*) FROM pg_ls_tmpdir() WHERE name LIKE 'pgsql\_tmpdrop.5.2222%'}
		),
		'3',
		'ENOSPC rescue is bounded: reclaims 1 of 4 pending files for an 8 kB extend');

	release_reclaim_wait($primary, 'relreclaim-before-file');
	$primary->reload;
	poll_reclaim_empty($primary);
}

$standby->stop;
$primary->stop;
done_testing();
