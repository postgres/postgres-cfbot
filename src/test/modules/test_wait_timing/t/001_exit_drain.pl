# Copyright (c) 2026, PostgreSQL Global Development Group

# The final drain at backend exit.
#
# Core registers a before_shmem_exit callback, the first time timing is
# enabled, that delivers what is still buffered.  A session enables timing,
# records synthetic waits under the module's dedicated custom wait events
# (every other record is ignored by the test consumer, so the count is exact
# whatever real waits happen), and disconnects without draining.  The test
# consumer writes each delivery to the server log, which is where the
# final batch is looked for.

use strict;
use warnings FATAL => 'all';
use PostgreSQL::Test::Cluster;
use PostgreSQL::Test::Utils;
use Test::More;

my $node = PostgreSQL::Test::Cluster->new('main');
$node->init;
$node->start;
$node->safe_psql('postgres', 'CREATE EXTENSION test_wait_timing');

# A huge time trigger and a large capacity: no incidental real wait can fill
# the buffer or elapse the interval, so nothing but the exit drain delivers
# the handful of synthetic waits.  Cache discarding would cause enough real
# waits to fill even that buffer, so it is turned off.
my $setup = q{
SET debug_discard_caches = 0;
SELECT wt_set_interval_ns(1000000000000000);
SELECT wt_enable(2048);
SELECT wt_set_log(true);
};

# 1. Records buffered at exit are delivered.
my $offset = -s $node->logfile;
$node->safe_psql(
	'postgres', $setup . q{
SELECT wt_record(wt_code(1), 1, 100);
SELECT wt_record(wt_code(2), 2, 100);
SELECT wt_record(wt_code(3), 3, 100);
SELECT wt_record(wt_code(4), 4, 100);
SELECT wt_record(wt_code(1), 5, 100);
});
ok( $node->wait_for_log(
		qr/test_wait_timing: consumer 1 delivered 5 records/, $offset),
	'final batch delivered at backend exit');

# 2. A consumer that fails in the exit drain is reported but cannot
# interfere with the exit.
$offset = -s $node->logfile;
$node->safe_psql(
	'postgres', $setup . q{
SELECT wt_set_throw(true);
SELECT wt_record(wt_code(2), 9, 100);
SELECT wt_record(wt_code(2), 9, 100);
});
ok( $node->wait_for_log(
		qr/test_wait_timing: consumer 1 delivered 2 records/, $offset),
	'batch reached the consumer at exit');
ok( $node->wait_for_log(qr/test consumer error/, $offset),
	'consumer error reported in the exit drain');
is($node->safe_psql('postgres', 'SELECT 1'),
	'1', 'server fine after a failing exit drain');

# 3. A later session works normally.
$offset = -s $node->logfile;
$node->safe_psql(
	'postgres', $setup . q{
SELECT wt_record(wt_code(3), 1, 100);
});
ok( $node->wait_for_log(
		qr/test_wait_timing: consumer 1 delivered 1 records/, $offset),
	'a later session delivers at exit too');

$node->stop;
done_testing();
