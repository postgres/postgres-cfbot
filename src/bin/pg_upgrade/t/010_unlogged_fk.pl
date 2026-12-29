# Copyright (c) 2026, PostgreSQL Global Development Group
#
# Check for foreign keys referencing unlogged partitions.

use strict;
use warnings FATAL => 'all';

use PostgreSQL::Test::Cluster;
use PostgreSQL::Test::Utils;
use Test::More;

my $old = PostgreSQL::Test::Cluster->new('old');
my $new = PostgreSQL::Test::Cluster->new('new');
$old->init;
$new->init;
$old->start;

# Simulate a permanent referencing table, which older releases allowed.
$old->safe_psql(
	'postgres', q{
	CREATE TABLE pk (i int PRIMARY KEY) PARTITION BY LIST (i);
	CREATE TABLE part PARTITION OF pk DEFAULT PARTITION BY RANGE (i);
	CREATE UNLOGGED TABLE leaf PARTITION OF part DEFAULT;
	CREATE UNLOGGED TABLE fk (i int CONSTRAINT fk_ref REFERENCES pk);
	UPDATE pg_class SET relpersistence = 'p' WHERE oid = 'fk'::regclass;
});

chdir ${PostgreSQL::Test::Utils::tmp_check};
my @check = (
	'pg_upgrade', '--check', '--no-sync',
	'--old-datadir' => $old->data_dir,
	'--new-datadir' => $new->data_dir,
	'--old-bindir' => $old->config_data('--bindir'),
	'--new-bindir' => $new->config_data('--bindir'),
	'--socketdir' => $new->host,
	'--old-port' => $old->port,
	'--new-port' => $new->port);

$old->stop;
command_checks_all(
	\@check, 1,
	[qr/unlogged_fk_refs\.txt/],
	[],
	'reject reference to an unlogged partition');

my $dir = $new->data_dir;
my ($report) = glob(qq{"$dir/pg_upgrade_output.d"/*/unlogged_fk_refs.txt});
like(
	slurp_file($report),
	qr/In database: postgres\s+public\.fk constraint fk_ref references public\.leaf/,
	'identify the foreign key and the unlogged leaf');

$old->start;
$old->safe_psql('postgres',
	q{UPDATE pg_class SET relpersistence = 'u' WHERE oid = 'fk'::regclass});
$old->stop;
command_ok(\@check, 'allow the reference from an unlogged table');

done_testing();
