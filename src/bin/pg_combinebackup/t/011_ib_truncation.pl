# Copyright (c) 2025-2026, PostgreSQL Global Development Group
#
# This test aims to validate three things: (1) that the calculated truncation
# block never exceeds the segment size, (2) that the correct limit block
# length is calculated for the VM fork, and (3) that truncating and regrowing
# a relation with unwritten zero-filled blocks does not restore stale blocks.

use strict;
use warnings FATAL => 'all';
use PostgreSQL::Test::Cluster;
use PostgreSQL::Test::Utils;
use Test::More;

# Initialize primary node
my $primary = PostgreSQL::Test::Cluster->new('primary');
$primary->init(has_archiving => 1, allows_streaming => 1);
# Raise shared_buffers above the 1MB test default so COPY can extend
# relations by multiple blocks at once.
$primary->append_conf('postgresql.conf', <<EOF);
summarize_wal = on
shared_buffers = 2048
EOF
$primary->start;

# Backup locations
my $backup_path = $primary->backup_dir;
my $full_backup = "$backup_path/full";

# To avoid using up lots of disk space in the CI/buildfarm environment, this
# test will only find the issue when run with a small RELSEG_SIZE. As of this
# writing, one of the CI runs is configured using --with-segsize-blocks=6, and
# we aim to have this test check for the issue only in that configuration.
my $target_blocks = 6;
my $block_size = $primary->safe_psql('postgres',
	"SELECT current_setting('block_size')::int;");

# We'll have two blocks more than the target number of blocks (one will
# survive the subsequent truncation).
my $target_rows = int($target_blocks + 2);
my $rows_after_truncation = int($target_rows - 1);

# Create a test table. STORAGE PLAIN prevents compression and TOASTing of
# repetitive data, ensuring predictable row sizes.
$primary->safe_psql(
	'postgres', q{
    CREATE TABLE t (
        id int,
        data text STORAGE PLAIN
    ) WITH (autovacuum_enabled = false);
});

# The tuple size should be enough to prevent two tuples from being on the same
# page. Since the template string has a length of 32 bytes, it's enough to
# repeat it (block_size / (2*32)) times.
$primary->safe_psql(
	'postgres',
	"INSERT INTO t
        SELECT i,
            repeat('0123456789ABCDEF0123456789ABCDEF', ($block_size / (2*32)))
    FROM generate_series(1, $target_rows) i;"
);

# Make sure hint bits are set.
$primary->safe_psql('postgres', 'VACUUM t;');

# Verify that the relation is as large as was desired.
my $t_blocks = $primary->safe_psql('postgres',
	"SELECT pg_relation_size('t') / current_setting('block_size')::int;");
cmp_ok($t_blocks, '>', $target_blocks, 'target block size exceeded');

# Take a full base backup
$primary->backup('full');

# Delete rows at the logical end of the table, creating removable pages.
$primary->safe_psql('postgres',
	"DELETE FROM t WHERE id > ($rows_after_truncation);");

# VACUUM the table. TRUNCATE is enabled by default, and is just mentioned here
# for emphasis.
$primary->safe_psql('postgres', 'VACUUM (TRUNCATE) t;');

# Verify expected length after truncation.
$t_blocks = $primary->safe_psql('postgres',
	"SELECT pg_relation_size('t') / current_setting('block_size')::int;");
is($t_blocks, $rows_after_truncation,
	'post-truncation row count as expected');
cmp_ok($t_blocks, '>', $target_blocks,
	'post-truncation block count as expected');

# Take an incremental backup based on the full backup manifest
$primary->backup('incr',
	backup_options => [ '--incremental', "$full_backup/backup_manifest" ]);

# We used to have a bug where the wrong limit block was calculated for the
# VM fork, so verify that the WAL summary records the correct VM fork
# truncation limit. We can't just check whether the restored VM fork is
# the right size on disk, because it's so small that the incremental backup
# code will send the entire file.
my $relfilenode =
  $primary->safe_psql('postgres', "SELECT pg_relation_filenode('t');");
my $vm_limits = $primary->safe_psql(
	'postgres',
	"SELECT string_agg(relblocknumber::text, ',')
	   FROM pg_available_wal_summaries() s,
	        pg_wal_summary_contents(s.tli, s.start_lsn, s.end_lsn) c
	  WHERE c.relfilenode = $relfilenode
	    AND c.relforknumber = 2
	    AND c.is_limit_block;");
is($vm_limits, '1', 'WAL summary has correct VM fork truncation limit');

# Combine full and incremental backups.  Before the fix, this failed because
# the INCREMENTAL file header contained an incorrect truncation_block_length
# value.
my $restored = PostgreSQL::Test::Cluster->new('node2');
$restored->init_from_backup($primary, 'incr', combine_with_prior => ['full']);
$restored->start();

# Check that the restored table contains the correct number of rows
my $restored_count =
  $restored->safe_psql('postgres', "SELECT count(*) FROM t;");
is($restored_count, $rows_after_truncation,
	'Restored backup has correct row count');

$restored->stop;

# Truncate t to four blocks and regrow it via two COPY commands with a low
# fillfactor so each COPY extends t by two blocks and writes only the first.
# With six-block segments, the first unwritten block is at the end of the
# first segment and a new row is in the second, verifying that reconstruction
# zero-fills unwritten blocks and preserves the first segment's length.
my $pad =
  '0123456789ABCDEF0123456789ABCDEF' x int($block_size / (2 * 32));
my $t_relpath =
  $primary->safe_psql('postgres', "SELECT pg_relation_filepath('t');");
(my $t_inc_relpath = $t_relpath) =~ s{([^/]+)$}{INCREMENTAL.$1};

# Keep t open so the second COPY retains the target block under
# RELCACHE_FORCE_RELEASE.
$primary->safe_psql('postgres', <<EOF);
ALTER TABLE t SET (fillfactor = 10);
DELETE FROM t WHERE id > 4;
VACUUM (TRUNCATE) t;
BEGIN;
DECLARE c CURSOR FOR SELECT * FROM t;
COPY t FROM STDIN;
100	$pad
\\.
COPY t FROM STDIN;
101	$pad
\\.
COMMIT;
EOF

$t_blocks = $primary->safe_psql('postgres',
	"SELECT pg_relation_size('t') / $block_size;");
is($t_blocks, '8', 'COPY re-extended the relation to eight blocks');

$primary->backup('incr2',
	backup_options => [ '--incremental', "$full_backup/backup_manifest" ]);
$primary->stop;

ok(-f "$backup_path/incr2/$t_inc_relpath",
	'truncated and regrown relation was backed up incrementally');

my $node3 = PostgreSQL::Test::Cluster->new('node3');
$node3->init_from_backup($primary, 'incr2', combine_with_prior => ['full']);
$node3->start();

my $node3_rows =
  $node3->safe_psql('postgres', "SELECT array_agg(id ORDER BY id) FROM t;");
is($node3_rows, '{1,2,3,4,100,101}',
	'restored backup does not retain rows from truncated blocks');
my $node3_blocks = $node3->safe_psql('postgres',
	"SELECT pg_relation_size('t') / $block_size;");
is($node3_blocks, '8', 'restored backup preserves relation block length');

$node3->stop;

done_testing();
