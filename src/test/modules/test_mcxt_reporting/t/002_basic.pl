
use strict;
use warnings FATAL => 'all';

use PostgreSQL::Test::Cluster;
use PostgreSQL::Test::Utils;
use Test::More;

my $node = PostgreSQL::Test::Cluster->new('primary');
$node->init;
$node->start;

$node->safe_psql('postgres', 'CREATE EXTENSION test_mcxt_reporting;');

my $bsession = $node->background_psql('postgres');
my $bpid = $bsession->get_pid();
my $res = $bsession->query_safe("SELECT pg_get_process_memory_contexts($bpid);");
unlike($res, qr/test_mcxt_context/, 'Context is not created yet');

$bsession->query_safe('SELECT create_mcxt(true);');
$res = $node->safe_psql('postgres', "SELECT pg_get_process_memory_contexts($bpid);");
like($res, qr/test_mcxt_context/, 'Context is created in B');

my $csession = $node->background_psql('postgres');
my $cpid = $csession->get_pid();
ok($cpid ne $bpid, "PIDs are distinct");
$res = $node->safe_psql('postgres', "SELECT pg_get_process_memory_contexts($cpid);");
unlike($res, qr/test_mcxt_context/, 'Context is not visible in C');

$csession->query_safe("SELECT create_longname_mcxt(true);");
$res = $node->safe_psql('postgres', "SELECT pg_get_process_memory_contexts($cpid);");
diag "XXX" . $res;
#like($res, qr/test_xact_mcxt_context/, 'Context is visible under TransactionContext in C');
#$res = $node->safe_psql('postgres', "SELECT pg_get_process_memory_contexts($bpid);");
#unlike($res, qr/test_xact_mcxt_context/, 'Context is not visible in B');

# Summary mode must aggregate children of TopMemoryContext which don't fit in
# the reporting buffer instead of writing past its end.
$bsession->query_safe(
	'SELECT count(create_mcxt(false)) FROM generate_series(1, 5000);');
$res = $node->safe_psql('postgres',
	"SELECT count(*), max(num_agg_contexts) FILTER (WHERE name = 'Remaining Totals') FROM pg_get_process_memory_contexts($bpid, true);"
);
like($res, qr/^\d+\|\d+$/,
	'Summary of many TopMemoryContext children aggregates the remainder');
$res = $bsession->query_safe('SELECT 1;');
is($res, '1', 'Target process survives summary of many contexts');

# With overflow, the number of rows equals the maximum number of entries.
my $max_stats = $node->safe_psql('postgres',
	"SELECT count(*) FROM pg_get_process_memory_contexts($bpid, true);");

# Fill C's summary to exactly the maximum: the last child must be reported
# individually rather than as "Remaining Totals".
my $nrows = $node->safe_psql('postgres',
	"SELECT count(*) FROM pg_get_process_memory_contexts($cpid, true);");
my $ncreate = $max_stats - $nrows;
$csession->query_safe(
	"SELECT count(create_mcxt(false)) FROM generate_series(1, $ncreate);");
$res = $node->safe_psql('postgres',
	"SELECT count(*), count(*) FILTER (WHERE name = 'Remaining Totals') FROM pg_get_process_memory_contexts($cpid, true);"
);
is($res, "$max_stats|0",
	'Last child fitting in the last slot is reported individually');

# One more child no longer fits: the last two are aggregated.
$csession->query_safe('SELECT create_mcxt(false);');
$res = $node->safe_psql('postgres',
	"SELECT count(*), count(*) FILTER (WHERE name = 'Remaining Totals' AND num_agg_contexts >= 2) FROM pg_get_process_memory_contexts($cpid, true);"
);
is($res, "$max_stats|1", 'Remaining children are aggregated');

$bsession->quit;
$csession->quit;
$node->stop;

done_testing();
