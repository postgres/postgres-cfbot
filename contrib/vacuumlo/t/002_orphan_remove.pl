# Copyright (c) 2026, PostgreSQL Global Development Group

# This tests that vacuumlo correctly removes orphaned large objects while
# preserving references stored in oid columns, lo columns, and domains,
# composite types, and arrays built over either.

use strict;
use warnings FATAL => 'all';

use PostgreSQL::Test::Cluster;
use PostgreSQL::Test::Utils;
use Test::More;

my $node = PostgreSQL::Test::Cluster->new('main');
$node->init;
$node->start;

my $dbname = 'vacuumlo_test';
$node->safe_psql('postgres', "CREATE DATABASE $dbname");

# Install the lo extension (creates the lo type, a domain over oid).
$node->safe_psql($dbname, "CREATE EXTENSION lo");

# Create a new large object and return its OID.
sub new_lo
{
	return $node->safe_psql($dbname, "SELECT lo_create(0)");
}

# Large objects that are referenced and must survive vacuumlo.
my @referenced;

# Create $count large objects and reference them using $fmt, a SQL
# statement with one %s placeholder per large object.
sub add_referenced
{
	my ($count, $fmt) = @_;
	my @oids = map { new_lo() } 1 .. $count;

	push @referenced, @oids;
	$node->safe_psql($dbname, sprintf($fmt, @oids));
}

# Plain oid and lo columns.
$node->safe_psql(
	$dbname, q{
    CREATE TABLE t_plain_oid (loid oid);
    CREATE TABLE t_lo (loid lo);
});
add_referenced(1, "INSERT INTO t_plain_oid VALUES ('%s')");
add_referenced(1, "INSERT INTO t_lo VALUES ('%s')");

# Domains over oid and lo.
$node->safe_psql(
	$dbname, q{
    CREATE DOMAIN oid_domain AS oid;
    CREATE DOMAIN lo_domain AS lo;
    CREATE TABLE t_oid_domain (loid oid_domain);
    CREATE TABLE t_lo_domain (loid lo_domain);
});
add_referenced(1, "INSERT INTO t_oid_domain VALUES ('%s')");
add_referenced(1, "INSERT INTO t_lo_domain VALUES ('%s')");

# Composite types with oid or lo fields, including nested ones and field
# names that need quoting.
$node->safe_psql(
	$dbname, q{
    CREATE TYPE comp_with_lo AS (label text, loid lo);
    CREATE TYPE nested_comp AS (label text, inner_comp comp_with_lo);
    CREATE TYPE "Quoted Comp" AS ("Lo Field" oid);
    CREATE TABLE t_comp (val comp_with_lo);
    CREATE TABLE t_nested_comp (val nested_comp);
    CREATE TABLE t_quoted_comp ("Comp Col" "Quoted Comp");
});
add_referenced(1, "INSERT INTO t_comp VALUES (ROW('a', '%s')::comp_with_lo)");
add_referenced(1,
	"INSERT INTO t_nested_comp VALUES (ROW('b', ROW('c', '%s')::comp_with_lo)::nested_comp)"
);
add_referenced(1,
	q{INSERT INTO t_quoted_comp VALUES (ROW('%s')::"Quoted Comp")});

# Schema and table names that need quoting, which are quoted on the
# server along with the column name.
$node->safe_psql(
	$dbname, q{
    CREATE SCHEMA "Mixed Schema";
    CREATE TABLE "Mixed Schema"."Mixed Table" ("Lo Ref" oid);
});
add_referenced(1, q{INSERT INTO "Mixed Schema"."Mixed Table" VALUES ('%s')});

# Arrays of oid, lo, and composites.
$node->safe_psql(
	$dbname, q{
    CREATE TABLE t_array_oid (loids oid[]);
    CREATE TABLE t_array_lo (loids lo[]);
    CREATE TABLE t_array_comp (vals comp_with_lo[]);
});
add_referenced(2,
	"INSERT INTO t_array_oid VALUES (ARRAY['%s', '%s']::oid[])");
add_referenced(1, "INSERT INTO t_array_lo VALUES (ARRAY['%s']::lo[])");
add_referenced(2,
	"INSERT INTO t_array_comp VALUES (ARRAY[ROW('d', '%s'), ROW('e', '%s')]::comp_with_lo[])"
);

# Domains over an array and over a composite, and an array of a domain.
$node->safe_psql(
	$dbname, q{
    CREATE DOMAIN oid_array_domain AS oid[];
    CREATE DOMAIN comp_domain AS comp_with_lo;
    CREATE TABLE t_domain_over_array (loids oid_array_domain);
    CREATE TABLE t_domain_over_comp (val comp_domain);
    CREATE TABLE t_array_of_domain (loids oid_domain[]);
});
add_referenced(1,
	"INSERT INTO t_domain_over_array VALUES (ARRAY['%s']::oid_array_domain)");
add_referenced(1,
	"INSERT INTO t_domain_over_comp VALUES (ROW('f', '%s')::comp_domain)");
add_referenced(1,
	"INSERT INTO t_array_of_domain VALUES (ARRAY['%s']::oid_domain[])");

# Large objects that are not referenced anywhere.
my @orphans = map { new_lo() } 1 .. 5;

my $count_before =
  $node->safe_psql($dbname, "SELECT count(*) FROM pg_largeobject_metadata");
is($count_before, @referenced + @orphans,
	'all large objects exist before vacuumlo');

$node->command_like(
	[ 'vacuumlo', '--verbose', $dbname ],
	qr/Successfully removed 5 large objects/,
	'vacuumlo removes orphan large objects');

my $remaining = $node->safe_psql($dbname,
	"SELECT string_agg(oid::text, ',' ORDER BY oid) FROM pg_largeobject_metadata"
);
is($remaining, join(',', sort { $a <=> $b } @referenced),
	'only referenced large objects remain after vacuumlo');

$node->stop;
done_testing();
