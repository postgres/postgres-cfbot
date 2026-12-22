
# Copyright (c) 2026, PostgreSQL Global Development Group

# Test that stats are flushed automatically while a session is idle in a
# transaction.  An injection point shortens the wait from
# PGSTAT_IDLE_INTERVAL (10s) to 1s.

use strict;
use warnings FATAL => 'all';

use PostgreSQL::Test::Cluster;
use PostgreSQL::Test::Utils;
use Test::More;

plan skip_all => 'Injection points not supported by this build'
  unless $ENV{enable_injection_points} eq 'yes';

my $node = PostgreSQL::Test::Cluster->new('node');
$node->init;
$node->append_conf('postgresql.conf', 'stats_fetch_consistency = none');
$node->start;

if (!$node->check_extension('injection_points'))
{
	plan skip_all => 'Extension injection_points not installed';
}

$node->safe_psql('postgres', 'CREATE EXTENSION injection_points;');
$node->safe_psql('postgres',
	"SELECT injection_points_attach('in-transaction-stats-short-interval', 'error');"
);
$node->safe_psql('postgres',
	'CREATE TABLE test_intxn(a int) WITH (autovacuum_enabled = off);');
$node->safe_psql('postgres',
	'INSERT INTO test_intxn SELECT generate_series(1, 100);');
$node->safe_psql('postgres', 'SELECT pg_stat_force_next_flush();');

my $seq_scan = q{SELECT seq_scan FROM pg_stat_user_tables
  WHERE relname = 'test_intxn'};
my $before = $node->safe_psql('postgres', $seq_scan);

# Scan the table, then leave the session idle in the transaction.  The scan
# must become visible to other sessions before the transaction ends.  Once it
# is, a flush just happened, so a second scan right away is normally throttled
# at the statement boundary and is flushed by the idle timeout.
my $session = $node->background_psql('postgres');
$session->query_safe('BEGIN;');
$session->query_safe('SELECT count(*) FROM test_intxn;');
ok($node->poll_query_until('postgres', $seq_scan, $before + 1),
	'stats flushed while idle in transaction');
$session->query_safe('SELECT count(*) FROM test_intxn;');
ok($node->poll_query_until('postgres', $seq_scan, $before + 2),
	'throttled stats flushed while idle in transaction');
$session->quit;

done_testing();
