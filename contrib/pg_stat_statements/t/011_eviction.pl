# Copyright (c) 2026, PostgreSQL Global Development Group

# Tests for the eviction of pg_stat_statements entries, for lowering
# pg_stat_statements.max with a reload, for the release of the references to
# evicted entries, and for the min/max times.

use strict;
use warnings FATAL => 'all';
use PostgreSQL::Test::Cluster;
use PostgreSQL::Test::Utils;
use Test::More;

my $node = PostgreSQL::Test::Cluster->new('main');
$node->init;
$node->append_conf(
	'postgresql.conf', qq{
shared_preload_libraries = 'pg_stat_statements'
pg_stat_statements.max = 200
pg_stat_statements.track_utility = off
});
$node->start;

$node->safe_psql('postgres', 'CREATE EXTENSION pg_stat_statements');

# Run "count" distinct statements, which differ by their number of columns,
# starting from "first".
sub run_distinct
{
	my ($first, $count) = @_;
	my $sql = '';

	for my $n ($first .. $first + $count - 1)
	{
		$sql .= 'SELECT ' . join(', ', (1) x $n) . ";\n";
	}
	$node->safe_psql('postgres', $sql);
}

my $count_query = "SELECT count(*) FROM pg_stat_statements";

# A backend running a statement again in the same transaction, after its
# entry was removed by another backend, finds its reference to the removed
# entry stale, discards its pending statistics and counts in a new entry.
my $session = $node->background_psql('postgres');
$session->query_safe("BEGIN");
$session->query_safe("SELECT count(*) AS stale FROM pg_class");
$node->safe_psql('postgres', "SELECT pg_stat_statements_reset()");
$session->query_safe("SELECT count(*) AS stale FROM pg_class");
$session->query_safe("COMMIT");
$session->query_safe("SELECT pg_stat_force_next_flush()");
$session->quit;
is( $node->safe_psql(
		'postgres',
		"SELECT calls, query <> '' FROM pg_stat_statements WHERE query LIKE '%AS stale FROM pg_class'"
	),
	'1|t',
	'statement counted in a new entry after its entry was removed');

# A statement executed often, which eviction keeps.
$node->safe_psql('postgres',
	"SELECT 'hot' AS hot;\n" x 50 . "SELECT pg_stat_force_next_flush();");

run_distinct(1, 400);

my $count = $node->safe_psql('postgres', $count_query);
cmp_ok($count, '<=', 200, 'number of entries bounded by .max');
cmp_ok($count, '>=', 150, 'eviction keeps most entries');
cmp_ok($node->safe_psql('postgres',
		"SELECT dealloc FROM pg_stat_statements_info"),
	'>', 0, 'deallocations counted');
is( $node->safe_psql(
		'postgres',
		"SELECT calls FROM pg_stat_statements WHERE query LIKE '%AS hot'"),
	'50',
	'frequently executed statement kept');

# Lowering .max with a reload applies at the next new entry, and trims to
# the new maximum, not further.  Lower it to a quarter, so that the entries
# exceed twice the new maximum.
$node->append_conf('postgresql.conf', 'pg_stat_statements.max = 400');
$node->reload;
run_distinct(401, 400);
cmp_ok($node->safe_psql('postgres', $count_query),
	'>', 200, 'entries exceed twice the maximum to come');
$node->append_conf('postgresql.conf', 'pg_stat_statements.max = 100');
$node->reload;
run_distinct(801, 1);

$count = $node->safe_psql('postgres', $count_query);
cmp_ok($count, '<=', 100, 'number of entries bounded by lowered .max');
cmp_ok($count, '>=', 80, 'lowering .max keeps most entries');
is( $node->safe_psql(
		'postgres',
		"SELECT count(*) FROM pg_stat_statements WHERE query LIKE '%, \$801'"
	),
	'1',
	'new statement tracked after lowering .max');

# A long transaction keeps references to the entries it used.  Once another
# session removes them, the flushes of the transaction release them, so that
# they are freed before it ends.  Without the flushes at statement boundaries,
# which release all the references, see below, only pg_stat_force_next_flush()
# flushes here.
my $entry_count_query =
  "SELECT entry_count FROM pg_stat_get_kind_info() WHERE name = 'pg_stat_statements'";
$node->safe_psql('postgres', 'SELECT pg_stat_statements_reset()');
$session = $node->background_psql('postgres');
$session->query_safe('SET stats_flush_in_transaction = off');
$session->query_safe('BEGIN');
$session->query_safe(
	join('', map { 'SELECT ' . join(', ', (2) x $_) . " AS long_xact;\n" } 1 .. 90));
$session->query_safe('SELECT pg_stat_force_next_flush()');
$node->safe_psql('postgres', 'SELECT pg_stat_statements_reset()');
cmp_ok($node->safe_psql('postgres', $entry_count_query),
	'>=', 90, 'entries removed during a long transaction still referenced');
$session->query_safe('SELECT pg_stat_force_next_flush()');
cmp_ok($node->safe_psql('postgres', $entry_count_query),
	'<', 10, 'entries removed during a long transaction freed at its flush');
$node->safe_psql('postgres',
	join('', map { "SELECT 'other'::text" . ', 1' x $_ . ";\n" } 1 .. 20));
is( $node->safe_psql(
		'postgres',
		"SELECT count(*) FROM pg_stat_statements WHERE query LIKE 'SELECT \$1::text%'"
	),
	'20',
	'statements tracked during a long transaction');
$session->query_safe('COMMIT');
$session->quit;

# A session idle in a transaction does not look up entries, so it would not
# see a request to release references.  The flush while it is idle releases
# them all, so that the entries it used are freed once removed, while it stays
# idle.  Wait for that flush, which makes its counts visible.
$node->safe_psql('postgres', 'SELECT pg_stat_statements_reset()');
$session = $node->background_psql('postgres');
$session->query_safe('BEGIN');
$session->query_safe(
	join('', map { 'SELECT ' . join(', ', (4) x $_) . " AS idle_xact;\n" } 1 .. 90));
$node->poll_query_until('postgres',
	"SELECT count(*) = 90 FROM pg_stat_statements WHERE query LIKE '%AS idle_xact' AND calls = 1"
) or die "timed out waiting for the flush of the idle transaction";
$node->safe_psql('postgres', 'SELECT pg_stat_statements_reset()');
cmp_ok($node->safe_psql('postgres', $entry_count_query),
	'<', 10, 'entries removed while a session is idle in a transaction freed');
$session->query_safe('COMMIT');
$session->quit;

# A procedure, or a DO block, does not flush until it ends, so it keeps the
# references to the entries of its nested statements.  Once others evict them
# and half as many entries as can be live wait to be freed, backends are asked
# to release them, which the block does at its next nested statement.
$node->safe_psql('postgres', 'SELECT pg_stat_statements_reset()');
my $locker = $node->background_psql('postgres');
$locker->query_safe('SELECT pg_advisory_lock(1)');
$locker->query_safe('SELECT pg_advisory_lock(2)');
$session = $node->background_psql('postgres');
$session->query_safe("SET pg_stat_statements.track = 'all'");
$session->query_until(
	qr/started/, q(\echo started
DO $$
BEGIN
  FOR n IN 1 .. 90 LOOP
    EXECUTE 'SELECT ' || array_to_string(array_fill(2, ARRAY[n]), ', ') ||
      ' AS long_stmt';
  END LOOP;
  PERFORM pg_advisory_lock(1);
  EXECUTE 'SELECT 3 AS after_request';
  PERFORM pg_advisory_lock(2);
END
$$;
));
my $waiting_on = sub {
	my ($lock) = @_;
	$node->poll_query_until('postgres',
		"SELECT count(*) = 1 FROM pg_locks WHERE locktype = 'advisory' AND NOT granted AND objid = $lock"
	) or die "timed out waiting for advisory lock $lock";
};
$waiting_on->(1);
$node->safe_psql('postgres',
	join('', map { ('SELECT ' . join(', ', (1) x $_) . " AS evict;\n") x 5 }
		  1 .. 200));
cmp_ok($node->safe_psql('postgres', $entry_count_query),
	'>=', 170, 'entries evicted during a long statement still referenced');
$locker->query_safe('SELECT pg_advisory_unlock(1)');
$waiting_on->(2);
cmp_ok($node->safe_psql('postgres', $entry_count_query),
	'<=', 110, 'entries evicted during a long statement freed before it ends');
$locker->query_safe('SELECT pg_advisory_unlock(2)');
$session->quit;
$locker->quit;

# Executions update the min/max times in the entry directly, not through
# pending statistics, so they show before the execution is flushed, and the
# flush does not bring back min/max times reset since.
my $minmax_query =
  "SELECT calls, min_exec_time > 0, max_exec_time > 0 FROM pg_stat_statements WHERE query LIKE '%AS minmax'";
$node->safe_psql('postgres',
	"SELECT 5 AS minmax;\nSELECT pg_stat_force_next_flush();");
$node->safe_psql('postgres', 'SELECT pg_stat_statements_reset(0, 0, 0, true)');
is($node->safe_psql('postgres', $minmax_query), '1|f|f', 'min/max times reset');
$session = $node->background_psql('postgres');
$session->query_safe('SET stats_flush_in_transaction = off');
$session->query_safe('BEGIN');
$session->query_safe('SELECT 5 AS minmax');
is($node->safe_psql('postgres', $minmax_query),
	'1|t|t', 'min/max times show an execution not flushed yet');
$node->safe_psql('postgres', 'SELECT pg_stat_statements_reset(0, 0, 0, true)');
$session->query_safe('COMMIT');
$session->query_safe('SELECT pg_stat_force_next_flush()');
$session->quit;
is($node->safe_psql('postgres', $minmax_query),
	'2|f|f', 'flush of an execution does not bring back reset min/max times');

$node->stop;

done_testing();
