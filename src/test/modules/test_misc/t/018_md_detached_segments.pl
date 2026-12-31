# Copyright (c) 2026, PostgreSQL Global Development Group

# Test detached relation segments, which md.c opens without opening the
# segments before them.
#
# A backend opens segments that way when it writes out dirty buffers of a
# relation it is not otherwise using.  pg_buffercache_evict() makes a backend
# do that for chosen buffers.  Injection points raise a NOTICE in that backend
# for each detached open, and for each detached segment that is later moved
# into the array of segments opened in sequence.
#
# The tables used span many segments, so the test runs only with segments of
# at most 32 blocks, for example with -Dsegsize_blocks=6.

use strict;
use warnings FATAL => 'all';
use PostgreSQL::Test::Cluster;
use PostgreSQL::Test::Utils;
use Test::More;

if ($ENV{enable_injection_points} ne 'yes')
{
	plan skip_all => 'Injection points not supported by this build';
}

my $common_conf = q(
shared_buffers = 128MB
autovacuum = off
bgwriter_lru_maxpages = 0
checkpoint_timeout = 1h
);

my $node = PostgreSQL::Test::Cluster->new('main');
$node->init(allows_streaming => 1);

my ($controldata) = run_command([ 'pg_controldata', $node->data_dir ]);
my ($segblocks) =
  $controldata =~ /^Blocks per segment of large relation:\s+(\d+)$/m;
my ($blcksz) = $controldata =~ /^Database block size:\s+(\d+)$/m;
plan skip_all => "segment size is $segblocks blocks, more than 32"
  if $segblocks > 32;
plan skip_all => "block size is $blcksz, more than 8192"
  if $blcksz > 8192;

$node->append_conf('postgresql.conf', $common_conf);
$node->start;

foreach my $ext ('injection_points', 'pg_buffercache')
{
	plan skip_all => "Extension $ext not installed"
	  if !$node->check_extension($ext);
}

# Run a script in one session, and return the last line of its output together
# with the number of detached opens and of adoptions the session reported.  The
# injection points are attached for this session only.
sub run_session
{
	my ($n, $db, $sql) = @_;
	my ($stdout, $stderr) = ('', '');

	$n->psql(
		$db, qq{
SELECT injection_points_set_local();
SELECT injection_points_attach('md-detached-open', 'notice');
SELECT injection_points_attach('md-detached-adopt', 'notice');
$sql},
		stdout => \$stdout,
		stderr => \$stderr,
		on_error_die => 1,
		on_error_stop => 1);
	my $opens = () = $stderr =~ /injection point md-detached-open/g;
	my $adopts = () = $stderr =~ /injection point md-detached-adopt/g;
	return ((split /\n/, $stdout)[-1], $opens, $adopts);
}

# With debug_discard_caches, every cache flush closes all segments, so that a
# session may open a segment again, and move fewer over.
my $discard =
  $node->safe_psql('postgres', 'SHOW debug_discard_caches') ne '0';

sub opens_is
{
	my ($got, $expected, $name) = @_;

	return cmp_ok($got, '>=', $expected, $name) if $discard;
	return is($got, $expected, $name);
}

sub adopts_is
{
	my ($got, $expected, $name) = @_;

	return cmp_ok($got, '<=', $expected, $name) if $discard;
	return is($got, $expected, $name);
}

# Run a script once beforehand, while it finds nothing to write out, so that
# the catalog blocks it reads are in shared buffers.  A read that misses could
# open a segment of a catalog as a detached segment, which would count too.
sub warm
{
	my ($n, $db, $sql) = @_;

	$n->safe_psql($db, $sql);
	return;
}

# A query that writes out and evicts the dirty buffers of the main fork of a
# relation beyond its first segment, from any database, in block order, and
# returns the number of segments written to.
sub evict_query
{
	my ($dboid, $filenode) = @_;

	return qq{
SELECT count(DISTINCT b.relblocknumber / $segblocks)
  FROM (SELECT bufferid, relblocknumber FROM pg_buffercache
          WHERE reldatabase = $dboid AND relfilenode = $filenode
            AND relforknumber = 0 AND relblocknumber >= $segblocks
          ORDER BY relblocknumber) b,
    LATERAL pg_buffercache_evict(b.bufferid) e
  WHERE e.buffer_flushed;
};
}

sub evict_table
{
	my ($n, $table) = @_;

	return evict_query(
		split /\|/,
		$n->safe_psql(
			'postgres', qq{
SELECT oid, pg_relation_filenode('$table') FROM pg_database
  WHERE datname = current_database()}));
}

# A table of $rows rows filled across many segments.
sub create_filled
{
	my ($name, $rows) = @_;

	return qq{
CREATE TABLE $name (id int, n int, pad text) WITH (fillfactor = 10);
INSERT INTO $name SELECT g, 0, repeat('x', 200) FROM generate_series(1, $rows) g;
CREATE INDEX ON $name (id);
};
}

$node->safe_psql('postgres',
	'CREATE EXTENSION injection_points; CREATE EXTENSION pg_buffercache;');
$node->safe_psql('postgres', 'CREATE DATABASE other');
$node->safe_psql('other',
	'CREATE EXTENSION injection_points; CREATE EXTENSION pg_buffercache;');
$node->safe_psql('postgres',
	create_filled('t', 3600) . create_filled('td', 1200));

# Pick two rows, in the first and the last block, of each of 16 segments
# after the first, neighbors among them: more than the hash table of detached
# segments holds before it grows, which moves its entries.  Writing out a
# segment's second block finds the segment open.  %id_in_seg maps those
# segment numbers to the id of the first row.
my (%min_id, %max_id);
foreach (
	split /\n/,
	$node->safe_psql(
		'postgres', qq{
SELECT (ctid::text::point)[0]::int / $segblocks, min(id), max(id)
  FROM t GROUP BY 1}))
{
	my ($seg, $lo, $hi) = split /\|/;
	$min_id{$seg} = $lo;
	$max_id{$seg} = $hi;
}
my $last = (sort { $b <=> $a } keys %min_id)[0];
cmp_ok($last, '>=', 20, 't spans many segments');
my @segs = (1, 2, map { $last - $_ } reverse(0 .. 13));
my %id_in_seg = map { $_ => $min_id{$_} } @segs;

my $nseg = scalar(@segs);
my $ids = join(',', map { ($min_id{$_}, $max_id{$_}) } @segs);

# Dirty the buffer of each chosen row, keeping track of the sum of n over
# them.
my $sum_n = 0;

sub dirty_rows
{
	$node->safe_psql(
		'postgres', qq{
SET enable_seqscan = off;
UPDATE t SET n = n + 1 WHERE id IN ($ids);
});
	$sum_n += 2 * $nseg;
	return;
}
my $read_rows = qq{
SET enable_seqscan = off;
SELECT sum(n) FROM t WHERE id IN ($ids);
};
my $evict_t = evict_table($node, 't');

# Write out the buffers dirtied by setting hint bits above.
$node->safe_psql('postgres', 'CHECKPOINT');

$node->backup('bkp');
my $standby = PostgreSQL::Test::Cluster->new('standby');
$standby->init_from_backup($node, 'bkp', has_streaming => 1);
$standby->start;


# A backend of another database writes out the dirty buffers.  It has no
# relcache entry for t, and opens each segment as a detached segment.
warm($node, 'other', $evict_t);
dirty_rows();
my ($out, $opens, $adopts) = run_session($node, 'other', $evict_t);
is($out, $nseg, 'a dirty buffer in each chosen segment written out');
opens_is($opens, $nseg, 'each written through a detached open');
adopts_is($adopts, 0, 'no detached segment moved over');
$node->safe_psql('postgres', 'CHECKPOINT');
$node->append_conf('postgresql.conf',
	"fsync = on\nlog_min_messages = notice\nlog_line_prefix = '%m [%p] %b '");
$node->restart;
is($node->safe_psql('postgres', $read_rows),
	$sum_n, 'those writes survive restart');

# The checkpointer writes out dirty buffers through detached opens as well,
# and then syncs those segments through the descriptors it holds, which needs
# fsync on.  Its notices go to the server log.
$node->safe_psql('postgres',
	"SELECT injection_points_attach('md-detached-open', 'notice')");
dirty_rows();
my $log_offset = -s $node->logfile;
$node->safe_psql('postgres', 'CHECKPOINT');
$node->safe_psql('postgres',
	"SELECT injection_points_detach('md-detached-open')");
my $ckpt_opens = () = slurp_file($node->logfile, $log_offset) =~
  /checkpointer NOTICE:  notice triggered for injection point md-detached-open/g;
cmp_ok($ckpt_opens, '>=', $nseg,
	'checkpointer writes through detached opens');
$node->stop('immediate');
$node->start;
is($node->safe_psql('postgres', $read_rows),
	$sum_n, 'checkpointed writes survive crash recovery');

# In one transaction, write out the buffers before using t, then scan t
# sequentially.  Computing its size for that opens its segments in sequence,
# which moves the detached segments over.
my $own_session = qq{
BEGIN;
$evict_t
SELECT count(*) FROM t WHERE n >= 0;
$read_rows
COMMIT;
};
warm($node, 'postgres', $own_session);
dirty_rows();
($out, $opens, $adopts) = run_session($node, 'postgres', $own_session);
is($out, $sum_n, 'read after detached opens');
opens_is($opens, $nseg, 'own buffers written through detached opens');
adopts_is($adopts, $nseg, 'detached segments moved over');

# Recovery.  After a checkpoint, the next change of each block is logged as a
# full-page image, and replay writes those to the high segments again.  Also
# write to a high segment of a table that is then dropped, so that replay
# finds its files gone, and have a hot standby backend write the replayed
# blocks through detached opens.
$node->safe_psql('postgres', 'CHECKPOINT');
my $tdpath = $node->data_dir . '/'
  . $node->safe_psql('postgres', "SELECT pg_relation_filepath('td')");
my $evict_td = evict_table($node, 'td');
warm($node, 'other', $evict_td);
$node->safe_psql(
	'postgres', q{
SET enable_seqscan = off;
UPDATE td SET n = n + 1 WHERE id = 1200;
});
($out, $opens, $adopts) = run_session($node, 'other', $evict_td);
opens_is($opens, 1,
	'buffer of the table to drop written through a detached open');
$node->safe_psql('postgres', 'DROP TABLE td');

$node->wait_for_replay_catchup($standby);
warm($standby, 'other', $evict_t);
warm($standby, 'postgres', $read_rows);
warm($node, 'other', $evict_t);
dirty_rows();
$node->wait_for_replay_catchup($standby);
($out, $opens, $adopts) = run_session($standby, 'other', $evict_t);
is($out, $nseg, 'replayed changes written out on standby');
opens_is($opens, $nseg, 'through detached opens');
is($standby->safe_psql('postgres', $read_rows),
	$sum_n, 'standby has the changes');

($out, $opens, $adopts) = run_session($node, 'other', $evict_t);
opens_is($opens, $nseg,
	'buffers written through detached opens before crash');
$node->stop('immediate');
$node->start;
is($node->safe_psql('postgres', $read_rows),
	$sum_n, 'changes survive crash recovery');
$node->safe_psql('postgres', 'CHECKPOINT');
my @leftover = grep { -e } glob("$tdpath $tdpath.* ${tdpath}_*");
is(scalar(@leftover), 0, 'no files of the dropped table remain');

dirty_rows();
$node->wait_for_replay_catchup($standby);
is($standby->safe_psql('postgres', $read_rows),
	$sum_n, 'standby follows after crash recovery');
$standby->stop;

my $stderr;

# Reads.  Fetching a toasted value does not compute the size of the toast
# relation, so a new session reads the chunks through detached opens.  With
# the segment of the first chunk removed, the read fails with the error it
# reports when the segments are opened in sequence.
$node->safe_psql(
	'postgres', q{
CREATE TABLE tt (id int, v text);
ALTER TABLE tt ALTER COLUMN v SET STORAGE EXTERNAL;
INSERT INTO tt SELECT g, repeat(md5(g::text), 3200)
  FROM generate_series(1, 8) g;
CHECKPOINT;
});
my ($toastrel, $toastfilenode, $toastpath, $pgdboid) = split /\|/,
  $node->safe_psql(
	'postgres', q{
SELECT c.reltoastrelid::regclass, pg_relation_filenode(c.reltoastrelid),
       pg_relation_filepath(c.reltoastrelid), d.oid
  FROM pg_class c, pg_database d
  WHERE c.relname = 'tt' AND d.datname = current_database()});
$toastpath = $node->data_dir . "/$toastpath";
my ($vfirst, $vlast) = split /\|/, $node->safe_psql(
	'postgres', qq{
SELECT min((ctid::text::point)[0]::int / $segblocks),
       max((ctid::text::point)[0]::int / $segblocks)
  FROM $toastrel
  WHERE chunk_id::text =
    (SELECT pg_column_toast_chunk_id(v)::text FROM tt WHERE id = 8)});
cmp_ok($vfirst, '>=', 2, 'toasted value lies beyond the second segment');
my $evict_toast = qq{
SELECT count(*)
  FROM pg_buffercache b, LATERAL pg_buffercache_evict(b.bufferid) e
  WHERE b.reldatabase = $pgdboid AND b.relfilenode = $toastfilenode
    AND e.buffer_evicted;
};
# md5() reads every chunk of the value.  length() would not: with a
# single-byte database encoding it takes the length from the toast pointer.
my $read_toast =
  q{SELECT md5(v) = md5(repeat(md5('8'), 3200)) FROM tt WHERE id = 8;};

warm($node, 'postgres', $read_toast);
$node->safe_psql('postgres', $evict_toast);
($out, $opens, $adopts) = run_session($node, 'postgres', $read_toast);
is($out, 't', 'toasted value read');
opens_is(
	$opens,
	$vlast - $vfirst + 1,
	'its chunks read through detached opens');

my $path = "$toastpath.$vfirst";
$node->safe_psql('postgres', $evict_toast);
rename($path, "$path.moved") or die "could not rename $path: $!";
$stderr = '';
$node->psql('postgres', $read_toast, stderr => \$stderr);
like(
	$stderr,
	qr/could not open file ".*\.$vfirst" \(target block \d+\): No such file or directory/,
	"read fails with segment $vfirst missing");
rename("$path.moved", $path) or die "could not rename $path.moved: $!";
is($node->safe_psql('postgres', $read_toast),
	't', 'toasted value read once the segments are back');

# Extension.  Inserting beyond the last key of an index in a new session reads
# the last leaf page through a detached open, and splits it.  The split extends
# the index while holding locks, so it must not open the segments in between.
# It would move the detached segment over if it did.  Then insert enough to add
# several segments, which are created as detached segments too.
$node->safe_psql(
	'postgres', q{
CREATE TABLE bt (k int, pad text);
ALTER TABLE bt ALTER COLUMN pad SET STORAGE PLAIN;
INSERT INTO bt SELECT g, repeat('x', 1100) FROM generate_series(1, 1441) g;
CREATE INDEX bt_k ON bt (k) INCLUDE (pad) WITH (fillfactor = 100);
CHECKPOINT;
});
my $btfilenode =
  $node->safe_psql('postgres', "SELECT pg_relation_filenode('bt_k')");
my $evict_bt = qq{
SELECT count(*)
  FROM pg_buffercache b, LATERAL pg_buffercache_evict(b.bufferid) e
  WHERE b.reldatabase = $pgdboid AND b.relfilenode = $btfilenode
    AND e.buffer_evicted;
};
my $bt_size = q{SELECT pg_relation_size('bt_k')};
foreach my $range ([ 1442, 1442 ], [ 1443, 1443 + 60 * $segblocks ])
{
	my ($from, $to) = @$range;
	my $nrows = $to - $from + 1;
	my $before = $node->safe_psql('postgres', $bt_size);

	$node->safe_psql('postgres', $evict_bt);
	($out, $opens, $adopts) = run_session(
		$node,
		'postgres', qq{
INSERT INTO bt SELECT g, repeat('x', 1100) FROM generate_series($from, $to) g;
SELECT 'done';});
	cmp_ok($node->safe_psql('postgres', $bt_size),
		'>', $before, "index extended by inserting $nrows rows");
	cmp_ok($opens, '>=', 1, 'its last segment opened as a detached segment');
	adopts_is($adopts, 0, 'without opening the segments in between');
}
my $bt_check = q{
SET enable_seqscan = off;
SET enable_bitmapscan = off;
SELECT count(*) = max(k) AND bool_and(length(pad) = 1100) FROM bt WHERE k > 0;
};
is($node->safe_psql('postgres', $bt_check), 't', 'extended index is intact');
$node->stop('immediate');
$node->start;
is($node->safe_psql('postgres', $bt_check),
	't', 'extended index survives crash recovery');

$node->stop;

# A table created in the current transaction is not WAL-logged but synced at
# commit, and is truncated in place.  Have another backend write out its
# buffers through detached opens while the transaction is open, before and
# after truncating and refilling it, then crash right after commit.
my $minimal = PostgreSQL::Test::Cluster->new('minimal');
$minimal->init;
$minimal->append_conf(
	'postgresql.conf', qq(
$common_conf
wal_level = minimal
max_wal_senders = 0
wal_skip_threshold = 0
));
$minimal->start;
$minimal->safe_psql('postgres',
	'CREATE EXTENSION injection_points; CREATE EXTENSION pg_buffercache;');

my $ts_ids = '150, 350, 550, 750, 940, 1040, 1190';
my $ts_update = "UPDATE ts SET n = n + 1 WHERE id IN ($ts_ids);";
my $ts_nseg_query = qq{
SELECT count(DISTINCT (ctid::text::point)[0]::int / $segblocks) FROM ts
  WHERE id IN ($ts_ids)};

my $dboid = $minimal->safe_psql('postgres',
	"SELECT oid FROM pg_database WHERE datname = current_database()");
warm($minimal, 'postgres', evict_query($dboid, 0));
my $session = $minimal->background_psql('postgres', on_error_stop => 1);
$session->query_safe('BEGIN; ' . create_filled('ts', 1200) . $ts_update);
my $evict_ts =
  evict_query($dboid,
	$session->query_safe("SELECT pg_relation_filenode('ts')"));
my $ts_nseg = $session->query_safe($ts_nseg_query);
cmp_ok($ts_nseg, '>=', 5, 'chosen rows of ts lie in several segments');

($out, $opens, $adopts) = run_session($minimal, 'postgres', $evict_ts);
cmp_ok($out, '>=', $ts_nseg, 'buffers of the new table written out');
opens_is($opens, $out, 'through detached opens');

$session->query_safe(
	"TRUNCATE ts; INSERT INTO ts SELECT g, 0, repeat('z', 200) FROM generate_series(1, 1200) g; $ts_update"
);
($out, $opens, $adopts) = run_session($minimal, 'postgres', $evict_ts);
cmp_ok($out, '>=', $ts_nseg, 'buffers of the refilled table written out');
opens_is($opens, $out, 'through detached opens');

$session->query_safe('COMMIT');
$session->quit;

my $ts_state = q{
SELECT count(*), sum(n), count(*) FILTER (WHERE pad LIKE 'z%') FROM ts};
is($minimal->safe_psql('postgres', $ts_state),
	'1200|7|1200', 'contents of truncated and refilled table');
$minimal->stop('immediate');
$minimal->start;
is($minimal->safe_psql('postgres', $ts_state),
	'1200|7|1200', 'synced table survives crash recovery');
$minimal->stop;

done_testing();
