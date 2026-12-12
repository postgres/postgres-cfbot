# Copyright (c) 2026, PostgreSQL Global Development Group
#
# Checkpoints must keep working after dropping a table whose main fork
# files are gone.

use strict;
use warnings FATAL => 'all';

use PostgreSQL::Test::Cluster;
use PostgreSQL::Test::Utils;
use Test::More;

if ($windows_os)
{
	plan skip_all => 'cannot remove files that are still open';
}

my $node = PostgreSQL::Test::Cluster->new('main');
$node->init(allows_streaming => 1);
# Keep the buffers dirty and the fsync requests pending.  The buffer pool
# has to be large enough that no backend picks one of the dirty buffers as
# a victim once its file is gone, because writing it out would fail.
$node->append_conf(
	'postgresql.conf', q{
shared_buffers = 16MB
fsync = on
autovacuum = off
checkpoint_timeout = 1h
bgwriter_lru_maxpages = 0
});
$node->start;

# Remove all segments of a table's main fork from the given node.
sub remove_files
{
	my ($target, $table) = @_;
	my $path = $target->data_dir . '/'
	  . $node->safe_psql('postgres', "SELECT pg_relation_filepath('$table')");
	unlink($path, glob("$path.*")) or die "could not remove \"$path\": $!";
}

sub drop_without_files
{
	my ($table) = @_;
	remove_files($node, $table);
	$node->safe_psql('postgres', "DROP TABLE $table");
}

# A one-page table has no FSM, so DROP TABLE cannot tell it has buffers.
$node->safe_psql('postgres',
	'CREATE TABLE small (a int); INSERT INTO small VALUES (1);');
drop_without_files('small');
is($node->psql('postgres', 'CHECKPOINT'), 0, 'checkpoint after small table');

# This table spans several segments only in builds with a small segment
# size (--with-segsize-blocks).  With the default segment size it has a
# single segment, so the later segments are not covered.
$node->safe_psql('postgres',
	"CREATE TABLE big (a text); INSERT INTO big SELECT repeat('x', 100) FROM generate_series(1, 2000);"
);
drop_without_files('big');
is($node->psql('postgres', 'CHECKPOINT'), 0, 'checkpoint after big table');

# The same on a standby that replays the drop.
$node->backup('backup');
my $standby = PostgreSQL::Test::Cluster->new('standby');
$standby->init_from_backup($node, 'backup', has_streaming => 1);
$standby->start;

$node->safe_psql('postgres',
	"CREATE TABLE big2 (a text); INSERT INTO big2 SELECT repeat('x', 100) FROM generate_series(1, 2000);"
);
$node->wait_for_catchup($standby);
remove_files($standby, 'big2');
$node->safe_psql('postgres', 'DROP TABLE big2');
# A restartpoint needs a new checkpoint record.
$node->safe_psql('postgres', 'CHECKPOINT');
$node->wait_for_catchup($standby);
is($standby->psql('postgres', 'CHECKPOINT'),
	0, 'restartpoint after big table dropped on primary');

done_testing();
