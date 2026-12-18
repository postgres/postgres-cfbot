# Copyright (c) 2026, PostgreSQL Global Development Group

use strict;
use warnings FATAL => 'all';
use File::Compare;
use PostgreSQL::Test::Cluster;
use PostgreSQL::Test::Utils;
use Test::More;

# Replaying XLOG_SWITCH advances the replay position to the end of the
# segment even if walreceiver is still receiving the padding.  WAIT FOR LSN
# in standby_flush mode also considers replay, so check walreceiver directly.
sub wait_for_receive
{
	my ($primary, $standby) = @_;
	my $lsn = $primary->lsn('flush');

	$standby->poll_query_until('postgres',
		"SELECT pg_last_wal_receive_lsn() >= '$lsn'")
	  or die "timed out waiting for walreceiver to flush $lsn";
}

my $primary = PostgreSQL::Test::Cluster->new('primary');
$primary->init(allows_streaming => 1);
$primary->start;

$primary->backup('backup');
my $standby = PostgreSQL::Test::Cluster->new('standby');
$standby->init_from_backup($primary, 'backup', has_streaming => 1);
$standby->start;

# The walreceiver connects some time after the standby starts accepting
# connections, so wait for its START_REPLICATION to show up rather than
# reading pg_stat_activity once.
ok( $primary->poll_query_until(
		'postgres',
		q[SELECT EXISTS (SELECT 1 FROM pg_stat_activity
		  WHERE backend_type = 'walsender'
		  AND query LIKE '%(WAL_ZEROS)')]),
	'standby requests compact zero WAL messages');

# Start near the beginning of a segment, then generate a small amount of WAL
# so that the next switch leaves a large zero-filled tail.
$primary->safe_psql('postgres', 'SELECT pg_switch_wal()');
wait_for_receive($primary, $standby);

# Any writes still pending in walreceiver's local counters at reset time
# can only make the upper bound below stricter.
$standby->safe_psql('postgres', "SELECT pg_stat_reset_shared('io')");
$primary->safe_psql('postgres',
	'CREATE TABLE stream_wal_zeros AS SELECT generate_series(1, 10) AS i');

my $walfile = $primary->safe_psql('postgres',
	'SELECT pg_walfile_name(pg_switch_wal())');
wait_for_receive($primary, $standby);

my $primary_wal = $primary->data_dir . '/pg_wal';
my $standby_wal = $standby->data_dir . '/pg_wal';

is(compare("$primary_wal/$walfile", "$standby_wal/$walfile"),
	0,
	'streamed WAL segment is reconstructed byte for byte');

# The bytes match whether the padding was streamed or skipped, so also check
# that the walreceiver did not write a whole segment.  Restart the standby
# to flush its I/O statistics first.
$standby->restart;

my $written = $standby->safe_psql('postgres',
	q[SELECT write_bytes FROM pg_stat_io
	  WHERE backend_type = 'walreceiver' AND object = 'wal'
	  AND context = 'normal']);
my $segsize = $standby->safe_psql('postgres',
	q[SELECT setting FROM pg_settings WHERE name = 'wal_segment_size']);
cmp_ok($written, '>', 0, 'walreceiver reported its WAL writes');
cmp_ok($written, '<', $segsize,
	'walreceiver did not write the zero-filled padding');

# An existing segment may contain old WAL.  Give it a nonzero tail without
# relying on a restartpoint to recycle a file at just the right time.
$standby->stop;
$primary->safe_psql('postgres', 'INSERT INTO stream_wal_zeros VALUES (11)');
$walfile = $primary->safe_psql('postgres',
	'SELECT pg_walfile_name(pg_switch_wal())');

open(my $fh, '>:raw', "$standby_wal/$walfile") or die $!;
print $fh "\xAA" x $segsize or die $!;
close($fh) or die $!;

$standby->start;
wait_for_receive($primary, $standby);
is(compare("$primary_wal/$walfile", "$standby_wal/$walfile"),
	0,
	'walreceiver overwrites stale data in an existing segment');

done_testing();
