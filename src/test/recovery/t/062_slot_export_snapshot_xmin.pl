# Copyright (c) 2026, PostgreSQL Global Development Group

# A snapshot exported by CREATE_REPLICATION_SLOT ... (SNAPSHOT 'export') must
# keep the tuples it needs after the slot resets its data xmin at the end of
# the command.  The walsender stops right after that reset, another session
# replaces a row and vacuums the table, and the exported snapshot must still
# show the old row version.
use strict;
use warnings FATAL => 'all';

use PostgreSQL::Test::Cluster;
use PostgreSQL::Test::Utils;
use Test::More;

plan skip_all => 'Injection points not supported by this build'
  unless $ENV{enable_injection_points} eq 'yes';

my $node = PostgreSQL::Test::Cluster->new('primary');
$node->init(allows_streaming => 'logical');
$node->append_conf('postgresql.conf', 'autovacuum = off');
$node->start;

if (!$node->check_extension('injection_points'))
{
	plan skip_all => 'Extension injection_points not installed';
}

$node->safe_psql('postgres', q(CREATE EXTENSION injection_points));
$node->safe_psql(
	'postgres',
	q(CREATE TABLE tab(i int PRIMARY KEY, j int);
	  INSERT INTO tab VALUES (1, 1)));

my $point = 'replication-slot-release-after-xmin-reset';
$node->safe_psql('postgres',
	"SELECT injection_points_attach('$point', 'wait')");

my $walsender = $node->background_psql('postgres', replication => 'database');
$walsender->query_until(
	qr/started/, q(\echo started
CREATE_REPLICATION_SLOT slot_export TEMPORARY LOGICAL test_decoding (SNAPSHOT 'export');
));
$node->wait_for_event('walsender', $point);

# The snapshot is exported, and the slot no longer holds back the xmin
# horizon.  Replace the row version, and let VACUUM remove what it can.
$node->safe_psql('postgres', q(UPDATE tab SET j = j + 1 WHERE i = 1));
$node->safe_psql('postgres', q(VACUUM tab));

$node->safe_psql('postgres', "SELECT injection_points_wakeup('$point')");
$node->safe_psql('postgres', "SELECT injection_points_detach('$point')");

my $result = $walsender->query_until(qr/test_decoding/, '');
my ($snapshot) = $result =~ /\|([0-9A-F]+-[0-9A-F]+-[0-9]+)\|/;
ok(defined $snapshot, 'slot creation returned a snapshot name')
  or diag("output: $result");

# The walsender keeps the snapshot exported until its next command.
my $rows = $node->safe_psql(
	'postgres', qq(BEGIN ISOLATION LEVEL REPEATABLE READ;
SET TRANSACTION SNAPSHOT '$snapshot';
SELECT i, j FROM tab;
COMMIT;));
is($rows, '1|1', 'exported snapshot shows the row version it needs');

$walsender->quit;
$node->stop;

done_testing();
