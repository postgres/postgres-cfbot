
# Copyright (c) 2026, PostgreSQL Global Development Group

use strict;
use warnings FATAL => 'all';

use PostgreSQL::Test::Cluster;
use PostgreSQL::Test::Utils;
use Test::More;

my $node = PostgreSQL::Test::Cluster->new('node');
$node->init;
$node->append_conf('postgresql.conf',
	"log_lock_waits = on\ndeadlock_timeout = 10ms");
$node->start;

$node->safe_psql(
	'postgres', q{
create function dpu_lock(x int) returns int
language plpgsql parallel safe as
$$
begin
  if exists (select 1 from pg_stat_activity
             where pid = pg_backend_pid() and
               backend_type = 'parallel worker') then
    lock table dpu_u in access share mode;
  else
    while not exists (select 1 from pg_locks
                      where locktype = 'relation' and
                        relation = 'dpu_t'::regclass and
                        mode = 'AccessExclusiveLock' and not granted)
    loop
      perform pg_sleep(0.01);
    end loop;
    lock table dpu_t in row exclusive mode;
  end if;
  return 1;
end
$$;
create table dpu_t (x int);
create table dpu_u (x int);
create table dpu_scan (x int) with (fillfactor = 10);
insert into dpu_scan select generate_series(1, 200);
});

my $q_session = $node->background_psql('postgres');
my $a_session = $node->background_psql('postgres');
my $l_session = $node->background_psql('postgres', on_error_stop => 0);

$q_session->query_safe(
	"SET deadlock_timeout = '${PostgreSQL::Test::Utils::timeout_default}s';
BEGIN;
LOCK TABLE dpu_t IN ROW SHARE MODE;");
$a_session->query_safe(
	q{BEGIN;
LOCK TABLE dpu_u IN ACCESS EXCLUSIVE MODE;});
$l_session->query_safe(
	q{SET debug_parallel_query = off;
SET parallel_setup_cost = 0;
SET parallel_tuple_cost = 0;
SET min_parallel_table_scan_size = 0;
SET parallel_leader_participation = on;
SET max_parallel_workers_per_gather = 1;
BEGIN;
LOCK TABLE dpu_t IN ACCESS SHARE MODE;});

my $log_offset = -s $node->logfile;

$a_session->query_until(qr/a_lock/,
	"\\echo a_lock\nLOCK TABLE dpu_t IN EXCLUSIVE MODE;\n");
$node->wait_for_log(qr/still waiting for ExclusiveLock on relation/,
	$log_offset);

$l_session->query_until(qr/l_upgrade/,
	"\\echo l_upgrade\nSELECT sum(dpu_lock(x)) FROM dpu_scan;\n");
$node->wait_for_log(qr/still waiting for AccessShareLock on relation/,
	$log_offset);

$q_session->query_until(qr/q_lock/,
	"\\echo q_lock\nLOCK TABLE dpu_t IN ACCESS EXCLUSIVE MODE;\n");

$l_session->query('ROLLBACK');
like(
	$l_session->{stderr},
	qr/deadlock detected/,
	'lock group member that moved ahead of waiters reports the deadlock');

$q_session->quit;
$a_session->quit;
$l_session->quit;

done_testing();
