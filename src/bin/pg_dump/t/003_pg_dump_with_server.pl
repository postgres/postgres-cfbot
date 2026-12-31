
# Copyright (c) 2021-2026, PostgreSQL Global Development Group

use strict;
use warnings FATAL => 'all';

use PostgreSQL::Test::Cluster;
use PostgreSQL::Test::Utils;
use Test::More;

my $tempdir = PostgreSQL::Test::Utils::tempdir;

my $node = PostgreSQL::Test::Cluster->new('main');
my $port = $node->port;

$node->init;
$node->start;

#########################################
# Verify that dumping foreign data includes only foreign tables of
# matching servers

$node->safe_psql('postgres', "CREATE FOREIGN DATA WRAPPER dummy");
$node->safe_psql('postgres', "CREATE SERVER s0 FOREIGN DATA WRAPPER dummy");
$node->safe_psql('postgres', "CREATE SERVER s1 FOREIGN DATA WRAPPER dummy");
$node->safe_psql('postgres', "CREATE SERVER s2 FOREIGN DATA WRAPPER dummy");
$node->safe_psql('postgres', "CREATE FOREIGN TABLE t0 (a int) SERVER s0");
$node->safe_psql('postgres', "CREATE FOREIGN TABLE t1 (a int) SERVER s1");

command_fails_like(
	[
		"pg_dump",
		'--port' => $port,
		'--include-foreign-data' => 's0',
		'postgres'
	],
	qr/foreign-data wrapper \"dummy\" has no handler\r?\npg_dump: detail: Query was: .*t0/,
	"correctly fails to dump a foreign table from a dummy FDW");

command_ok(
	[
		"pg_dump",
		'--port' => $port,
		'--data-only',
		'--include-foreign-data' => 's2',
		'postgres'
	],
	"dump foreign server with no tables");

#########################################
# Verify that another session's temporary objects don't change the dump
# order.  Without a temp function depending on table t, f() sorts before t;
# the temp function used to drag t ahead of f().

$node->safe_psql('postgres', "CREATE TABLE t (a int)");
$node->safe_psql('postgres',
	"CREATE FUNCTION f() RETURNS int LANGUAGE sql AS 'SELECT 1'");

command_ok(
	[
		"pg_dump",
		'--port' => $port,
		'--schema-only',
		'--restrict-key' => 'test',
		'--file' => "$tempdir/no_temp.sql",
		'postgres'
	],
	"dump without temporary objects");

my $bg = $node->background_psql('postgres');
$bg->query_safe(
	"CREATE FUNCTION pg_temp.g() RETURNS SETOF t LANGUAGE sql AS 'SELECT * FROM t'"
);

command_ok(
	[
		"pg_dump",
		'--port' => $port,
		'--schema-only',
		'--restrict-key' => 'test',
		'--file' => "$tempdir/with_temp.sql",
		'postgres'
	],
	"dump while another session has temporary objects");

$bg->quit;

is( slurp_file("$tempdir/with_temp.sql"),
	slurp_file("$tempdir/no_temp.sql"),
	"another session's temporary objects don't change the dump");

done_testing();
