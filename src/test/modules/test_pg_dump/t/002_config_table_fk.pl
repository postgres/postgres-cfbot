
# Copyright (c) 2026, PostgreSQL Global Development Group

# Test that the TABLE DATA entries of tables linked by a foreign key keep
# their ordering dependency in the archive, so that a parallel restore does
# not load the referencing table before the referenced one.  pg_dump sets up
# that dependency when the foreign key exists before the data is loaded: for
# extension configuration tables, whose foreign keys are created by CREATE
# EXTENSION, and for all tables in a data-only dump.

use strict;
use warnings FATAL => 'all';

use PostgreSQL::Test::Cluster;
use PostgreSQL::Test::Utils;
use Test::More;

my $tempdir = PostgreSQL::Test::Utils::tempdir;

my $node = PostgreSQL::Test::Cluster->new('main');
$node->init;
$node->start;

$node->safe_psql(
	'postgres', qq(
	CREATE ROLE regress_dump_test_role;
	CREATE DATABASE regress_src;
));
$node->safe_psql(
	'regress_src', qq(
	CREATE EXTENSION test_pg_dump;
	INSERT INTO regress_fk_parent_dumpable
		SELECT g FROM generate_series(1, 100000) g;
	INSERT INTO regress_fk_child_dumpable
		SELECT g, 100001 - g FROM generate_series(1, 1000) g;
	CREATE TABLE regress_fk_parent (id int PRIMARY KEY);
	CREATE TABLE regress_fk_child (
		id int PRIMARY KEY,
		parent_id int NOT NULL REFERENCES regress_fk_parent (id));
	INSERT INTO regress_fk_parent
		SELECT g FROM generate_series(1, 100000) g;
	INSERT INTO regress_fk_child
		SELECT g, 100001 - g FROM generate_series(1, 1000) g;
));

# Return the dump ID of the TABLE DATA entry for the given table and the
# list of dump IDs it depends on, from "pg_restore --list --verbose".
sub table_data_entry
{
	my ($listing, $table) = @_;

	if ($listing =~
		/^(\d+); \d+ \d+ TABLE DATA public $table \S+\n;\s+depends on:([\d ]+)\n/m
	  )
	{
		return ($1, [ split ' ', $2 ]);
	}
	return (undef, []);
}

# Check that the TABLE DATA entry of each referencing table in the archive
# depends on the TABLE DATA entry of the table it references, and that this
# is not its first dependency: pg_restore takes the first dependency of a
# TABLE DATA entry to be its table.
sub check_dependencies
{
	my ($archive, $label, @pairs) = @_;

	my ($stdout, $stderr) =
	  run_command([ 'pg_restore', '--list', '--verbose', $archive ]);
	my %table_data_ids =
	  map { $_ => 1 } ($stdout =~ /^(\d+); \d+ \d+ TABLE DATA /mg);

	foreach my $pair (@pairs)
	{
		my ($parent, $child) = @$pair;
		my ($parent_id) = table_data_entry($stdout, $parent);
		my ($child_id, $child_deps) = table_data_entry($stdout, $child);

		ok( defined $parent_id && defined $child_id,
			"$label: TABLE DATA entries of $child and $parent found");
		ok( (grep { defined $parent_id && $_ == $parent_id } @$child_deps),
			"$label: TABLE DATA of $child depends on TABLE DATA of $parent");
		ok( defined $child_deps->[0] && !$table_data_ids{ $child_deps->[0] },
			"$label: first dependency of TABLE DATA of $child is not a TABLE DATA"
		);
	}
}

# Restore the archive in parallel into new databases, a few times since the
# failure depends on timing, and check that the referencing tables got their
# rows.
my $restore_db = 0;

sub check_parallel_restore
{
	my ($archive, $label, $template, @children) = @_;

	foreach my $run (1 .. 3)
	{
		$restore_db++;
		my $dbname = "regress_restore_$restore_db";
		$node->safe_psql('postgres',
			"CREATE DATABASE $dbname"
			  . (defined $template ? " TEMPLATE $template" : ''));
		$node->command_ok(
			[
				'pg_restore',
				'--jobs' => 4,
				'--dbname' => $node->connstr($dbname),
				$archive,
			],
			"$label: parallel restore $run");
		foreach my $child (@children)
		{
			is( $node->safe_psql($dbname, "SELECT count(*) FROM $child"),
				'1000',
				"$label: parallel restore $run loaded $child");
		}
	}
}

# Full dumps.  Only the configuration tables need the dependency here, since
# the foreign key between the ordinary tables is created after their data.
# (The configuration tables themselves are not in the archive: CREATE
# EXTENSION creates them.)
foreach my $format ('custom', 'directory')
{
	my $archive = "$tempdir/config_fk_$format";
	my @jobs = $format eq 'directory' ? ('--jobs' => 2) : ();

	$node->command_ok(
		[
			'pg_dump', '--no-sync',
			'--format' => $format,
			@jobs,
			'--file' => $archive,
			'--dbname' => $node->connstr('regress_src'),
		],
		"pg_dump --format=$format");
	check_dependencies($archive, $format,
		[ 'regress_fk_parent_dumpable', 'regress_fk_child_dumpable' ]);
	check_parallel_restore($archive, $format, undef,
		'regress_fk_child_dumpable', 'regress_fk_child');
}

# Data-only dumps, restored into a database that already has the schema, so
# all the foreign keys exist before the data is loaded.
$node->command_ok(
	[
		'pg_dump', '--no-sync',
		'--format' => 'custom',
		'--schema-only',
		'--file' => "$tempdir/schema",
		'--dbname' => $node->connstr('regress_src'),
	],
	'pg_dump --schema-only');
$node->safe_psql('postgres', 'CREATE DATABASE regress_schema');
$node->command_ok(
	[
		'pg_restore',
		'--dbname' => $node->connstr('regress_schema'),
		"$tempdir/schema",
	],
	'restore the schema');

foreach my $format ('custom', 'directory')
{
	my $archive = "$tempdir/data_only_$format";
	my @jobs = $format eq 'directory' ? ('--jobs' => 2) : ();

	$node->command_ok(
		[
			'pg_dump', '--no-sync',
			'--format' => $format,
			@jobs,
			'--data-only',
			'--file' => $archive,
			'--dbname' => $node->connstr('regress_src'),
		],
		"pg_dump --data-only --format=$format");
	check_dependencies(
		$archive,
		"data-only $format",
		[ 'regress_fk_parent_dumpable', 'regress_fk_child_dumpable' ],
		[ 'regress_fk_parent', 'regress_fk_child' ]);
	check_parallel_restore($archive, "data-only $format", 'regress_schema',
		'regress_fk_child_dumpable', 'regress_fk_child');
}

$node->stop;

done_testing();
