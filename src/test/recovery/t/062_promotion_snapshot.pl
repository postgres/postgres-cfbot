# Copyright (c) 2026, PostgreSQL Global Development Group

# Check that a query does not trigger an assertion failure during promotion.
use strict;
use warnings FATAL => 'all';

use PostgreSQL::Test::Cluster;
use PostgreSQL::Test::Utils;
use Test::More;

plan skip_all => 'Injection points not supported by this build'
  unless $ENV{enable_injection_points} eq 'yes';

my $primary = PostgreSQL::Test::Cluster->new('primary');
$primary->init(allows_streaming => 1);
$primary->start;

if (!$primary->check_extension('injection_points'))
{
	plan skip_all => 'Extension injection_points not installed';
}
$primary->safe_psql('postgres',
	'CREATE EXTENSION injection_points; CREATE TABLE t (i int)');
$primary->backup('backup');

my $standby = PostgreSQL::Test::Cluster->new('standby');
$standby->init_from_backup($primary, 'backup', has_streaming => 1);
$standby->start;

# Leave a transaction running on the primary so that snapshot xmin can
# advance when recovery ends and snapshots stop including that transaction.
my $writer = $primary->background_psql('postgres');
$writer->query_safe('BEGIN; INSERT INTO t VALUES (1)');
$primary->safe_psql('postgres', 'SELECT pg_log_standby_snapshot()');
$primary->wait_for_catchup($standby);

$standby->safe_psql(
	'postgres',
	q(SELECT injection_points_attach('promotion-after-wal-segment-cleanup', 'wait');
	  SELECT injection_points_attach('promotion-before-recovery-shutdown', 'wait');
	  SELECT pg_promote(false)));
$standby->wait_for_event('startup', 'promotion-after-wal-segment-cleanup');

# This backend has a cached catalog snapshot from connection setup but has
# not taken a transaction snapshot.  Its first query after recovery ends
# must not reuse that older catalog snapshot with a newer transaction xmin.
my $reader = $standby->background_psql('postgres');
$standby->safe_psql('postgres',
	q(SELECT injection_points_wakeup('promotion-after-wal-segment-cleanup')));
$standby->wait_for_event('startup', 'promotion-before-recovery-shutdown');

$reader->query_safe('SELECT NOT pg_is_in_recovery()');
pass('query completes without an assertion failure after recovery ends');

$standby->safe_psql('postgres',
	q(SELECT injection_points_wakeup('promotion-before-recovery-shutdown')));
$reader->quit;
$writer->query_safe('ROLLBACK');
$writer->quit;
$standby->stop;
$primary->stop;

done_testing();
