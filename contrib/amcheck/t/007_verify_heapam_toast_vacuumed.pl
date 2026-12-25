# Copyright (c) 2026, PostgreSQL Global Development Group

# verify_heapam() must not report TOAST chunks of a tuple with a committed
# deleter as missing, even if its xmax is not yet older than the xmin of the
# checking backend's snapshot: a transaction in another database holds that
# xmin back, but not the removal horizon of this database, so VACUUM may
# remove the TOAST chunks of the dead tuple.
#
# Holding a transaction open in another database requires a second
# connection to a different database, which isolation tests cannot do.

use strict;
use warnings FATAL => 'all';

use PostgreSQL::Test::Cluster;
use PostgreSQL::Test::Utils;

use Test::More;

my $node = PostgreSQL::Test::Cluster->new('test');
$node->init(no_data_checksums => 1);
$node->append_conf('postgresql.conf', 'autovacuum = off');
$node->start;

$node->safe_psql('postgres', 'CREATE EXTENSION amcheck');
$node->safe_psql('postgres', 'CREATE DATABASE other_db');

$node->safe_psql(
	'postgres', q{
CREATE TABLE t (id int PRIMARY KEY, data text)
  WITH (autovacuum_enabled = off, toast.autovacuum_enabled = off);
ALTER TABLE t ALTER COLUMN data SET STORAGE EXTERNAL;
INSERT INTO t SELECT g, repeat(md5(g::text), 100) FROM generate_series(1, 20) g;
});

# Its XID is older than the one of the DELETE below, so it keeps the xmin of
# backends in "postgres" behind the DELETE.
my $holder = $node->background_psql('other_db');
$holder->query_safe('BEGIN; SELECT pg_current_xact_id();');

$node->safe_psql('postgres', 'DELETE FROM t WHERE id <= 5');

# Remove the TOAST chunks of the deleted tuples, but keep the tuples
$node->safe_psql('postgres', 'VACUUM (PROCESS_MAIN false) t');

my $toastrel = $node->safe_psql('postgres',
	q{SELECT reltoastrelid::regclass FROM pg_class WHERE oid = 't'::regclass});
is( $node->safe_psql(
		'postgres', "SELECT count(DISTINCT chunk_id) FROM $toastrel"),
	'15',
	'only the TOAST values of the live tuples remain');

my $result = $node->safe_psql('postgres',
	q{SELECT blkno, offnum, attnum, msg
	    FROM verify_heapam('t', check_toast := true)});
is($result, '', 'no TOAST corruption reported for deleted tuples');

$holder->query_safe('COMMIT;');
$holder->quit;

$node->stop;

done_testing();
