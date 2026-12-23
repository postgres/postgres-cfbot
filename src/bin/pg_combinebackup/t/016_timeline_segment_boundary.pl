# Copyright (c) 2026, PostgreSQL Global Development Group
#
# Test that WAL summaries have no gap at a timeline switch that happens
# exactly at a WAL segment boundary. That is what happens when archive
# recovery ends after replaying a segment that ends with an XLOG_SWITCH
# record (for instance one forced by archive_timeout or pg_switch_wal()).

use strict;
use warnings FATAL => 'all';
use PostgreSQL::Test::Cluster;
use PostgreSQL::Test::Utils;
use Test::More;

# Set up a primary with WAL archiving and WAL summarization.
my $node1 = PostgreSQL::Test::Cluster->new('node1');
$node1->init(has_archiving => 1, allows_streaming => 1);
$node1->append_conf('postgresql.conf', 'summarize_wal = on');
$node1->start;

$node1->safe_psql('postgres', <<EOM);
CREATE TABLE mytable (a int, b text);
INSERT INTO mytable VALUES (1, 'avocado');
EOM

# Take a full backup.
my $backup1path = $node1->backup_dir . '/backup1';
$node1->command_ok(
	[
		'pg_basebackup',
		'--pgdata' => $backup1path,
		'--no-sync',
		'--checkpoint' => 'fast',
	],
	"full backup from node1");

# Generate some WAL, then switch to a new segment and wait until the
# finished segment has been archived.
$node1->safe_psql('postgres', "INSERT INTO mytable VALUES (2, 'beetle')");
my $walfile = $node1->safe_psql('postgres',
	"SELECT pg_walfile_name(pg_current_wal_lsn())");
$node1->safe_psql('postgres', 'SELECT pg_switch_wal()');
$node1->poll_query_until('postgres',
	"SELECT last_archived_wal >= '$walfile' FROM pg_stat_archiver")
  or die "timed out waiting for WAL archiving";
$node1->stop;

# Restore the full backup using only the archive. Recovery ends at the
# end of the archived WAL, which is a segment boundary, and a new timeline
# begins there.
# Archiving is turned off on the restored nodes, so that they
# don't add files, in particular 00000002.history, to node1's archive.
my $node2 = PostgreSQL::Test::Cluster->new('node2');
$node2->init_from_backup($node1, 'backup1', has_restoring => 1, standby => 0);
$node2->append_conf(
	'postgresql.conf', qq(
archive_mode = off
summarize_wal = on
));
$node2->start;
$node2->poll_query_until('postgres', "SELECT NOT pg_is_in_recovery()")
  or die "timed out waiting for end of recovery";

my $tli = $node2->safe_psql('postgres',
	"SELECT timeline_id FROM pg_control_checkpoint()");
is($tli, 2, "node2 is on timeline 2");

# An incremental backup on the new timeline, using the full backup as the
# reference, needs WAL summaries starting exactly at the switch point.
my $backup2path = $node1->backup_dir . '/backup2';
$node2->command_ok(
	[
		'pg_basebackup',
		'--pgdata' => $backup2path,
		'--no-sync',
		'--checkpoint' => 'fast',
		'--incremental' => $backup1path . '/backup_manifest',
	],
	"incremental backup from node2 after a switch at a segment boundary");

# Restore the full backup again, this time with WAL summarization off, and
# restart the server before any WAL summary exists for timeline 2. The
# summarizer then has to find its starting point from the WAL files alone,
# and it must still start exactly at the switch point.
my $node3 = PostgreSQL::Test::Cluster->new('node3');
$node3->init_from_backup($node1, 'backup1', has_restoring => 1, standby => 0);
$node3->append_conf(
	'postgresql.conf', qq(
archive_mode = off
summarize_wal = off
));
$node3->start;
$node3->poll_query_until('postgres', "SELECT NOT pg_is_in_recovery()")
  or die "timed out waiting for end of recovery on node3";

my $history = slurp_file($node3->data_dir . '/pg_wal/00000002.history');
$history =~ /^1\t([0-9A-F]+\/[0-9A-F]+)/m
  or die "could not parse switch LSN from 00000002.history: $history";
my $switch_lsn = $1;

$node3->restart;

$node3->append_conf('postgresql.conf', 'summarize_wal = on');
$node3->reload;
$node3->safe_psql('postgres',
	"INSERT INTO mytable VALUES (3, 'cherry'); CHECKPOINT;");
$node3->poll_query_until('postgres',
	"SELECT EXISTS (SELECT 1 FROM pg_available_wal_summaries() WHERE tli = 2)"
) or die "timed out waiting for timeline 2 WAL summary on node3";

my $min_start_lsn = $node3->safe_psql('postgres',
	"SELECT min(start_lsn) FROM pg_available_wal_summaries() WHERE tli = 2");
is($min_start_lsn, $switch_lsn,
	"timeline 2 summary starts at the switch LSN after a restart");

done_testing();
