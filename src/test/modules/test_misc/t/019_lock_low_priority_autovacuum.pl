
# Copyright (c) 2026, PostgreSQL Global Development Group

use strict;
use warnings FATAL => 'all';

use PostgreSQL::Test::Cluster;
use PostgreSQL::Test::Utils;
use Test::More;

my $node = PostgreSQL::Test::Cluster->new('node');
$node->init;
$node->append_conf(
	'postgresql.conf', q{
autovacuum_naptime = 1s
log_autovacuum_min_duration = 0
});
$node->start;

$node->safe_psql(
	'postgres', q{
CREATE TABLE lpav (x int) WITH (autovacuum_enabled = false,
	autovacuum_vacuum_threshold = 0, autovacuum_vacuum_scale_factor = 0);
INSERT INTO lpav SELECT generate_series(1, 100);
DELETE FROM lpav;
});
$node->poll_query_until('postgres',
	"SELECT n_dead_tup > 0 FROM pg_stat_user_tables WHERE relname = 'lpav'")
  or die;

my $holder = $node->background_psql('postgres');
my $waiter = $node->background_psql('postgres');

$holder->query_safe("BEGIN; LOCK TABLE lpav IN ACCESS SHARE MODE;");
$waiter->query_until(qr/lp_lock/,
	"\\echo lp_lock\nBEGIN;\nLOCK TABLE lpav LOW PRIORITY;\n");
$node->poll_query_until('postgres',
	"SELECT count(*) > 0 FROM pg_locks WHERE relation = 'lpav'::regclass AND NOT granted"
) or die;

my $log_offset = -s $node->logfile;
$node->safe_psql('postgres',
	'ALTER TABLE lpav SET (autovacuum_enabled = true)');
$node->wait_for_log(
	qr/skipping vacuum of "lpav" --- lock not available|automatic vacuum of table "postgres\.public\.lpav"/,
	$log_offset);
my $log = slurp_file($node->logfile, $log_offset);
unlike($log, qr/automatic vacuum of table "postgres\.public\.lpav"/);

$holder->query_safe('COMMIT');
$waiter->query_safe('COMMIT');
$node->wait_for_log(qr/automatic vacuum of table "postgres\.public\.lpav"/,
	$log_offset);
pass('autovacuum processes the table after the waiter is gone');

$holder->quit;
$waiter->quit;

done_testing();
