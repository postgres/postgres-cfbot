
# Copyright (c) 2026, PostgreSQL Global Development Group

# Test that the TABLE DATA entries of extension configuration tables linked
# by a foreign key keep their ordering dependency in the archive, so that a
# parallel restore does not load the referencing table before the referenced
# one.  The foreign key is created by CREATE EXTENSION, before any data is
# restored, so loading the tables in the wrong order fails.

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

my $restore_db = 0;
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

	my ($stdout, $stderr) =
	  run_command([ 'pg_restore', '--list', '--verbose', $archive ]);
	my ($parent_id) = table_data_entry($stdout, 'regress_fk_parent_dumpable');
	my ($child_id, $child_deps) =
	  table_data_entry($stdout, 'regress_fk_child_dumpable');
	ok( defined $parent_id && defined $child_id,
		"$format: TABLE DATA entries found");
	ok( (grep { defined $parent_id && $_ == $parent_id } @$child_deps),
		"$format: child TABLE DATA depends on parent TABLE DATA");

	# pg_restore takes the first dependency of a TABLE DATA entry to be its
	# table, so the dependency on the other TABLE DATA entry must not come
	# first.  (The table itself is not in the archive: CREATE EXTENSION
	# creates it.)
	my %table_data_ids =
	  map { $_ => 1 } ($stdout =~ /^(\d+); \d+ \d+ TABLE DATA /mg);
	ok( defined $child_deps->[0] && !$table_data_ids{ $child_deps->[0] },
		"$format: first dependency of child TABLE DATA is not a TABLE DATA");

	# Restore the archive in parallel, a few times since the failure
	# depends on timing, and check that the referencing table got its rows.
	foreach my $run (1 .. 3)
	{
		$restore_db++;
		my $dbname = "regress_restore_$restore_db";
		$node->safe_psql('postgres', "CREATE DATABASE $dbname");
		$node->command_ok(
			[
				'pg_restore',
				'--jobs' => 4,
				'--dbname' => $node->connstr($dbname),
				$archive,
			],
			"$format: parallel restore $run");
		is( $node->safe_psql(
				$dbname, 'SELECT count(*) FROM regress_fk_child_dumpable'),
			'1000',
			"$format: parallel restore $run loaded the referencing table");
	}
}

$node->stop;

done_testing();
