# Copyright (c) 2026, PostgreSQL Global Development Group

# Check BufFile and tuplestore behaviors that the stress test does not reach,
# and report each as T or F in semantics-<label>.txt.
use strict;
use warnings FATAL => 'all';
use FindBin;
use lib $FindBin::RealBin;
use PostgreSQL::Test::Cluster;
use PostgreSQL::Test::Utils;
use SpillResult;
use Test::More;

# The checks near the 1GB end of a segment run only with spill_stress
my $segments =
  ($ENV{PG_TEST_EXTRA} // '') =~ /\bspill_stress\b/ ? 'true' : 'false';

my $node = PostgreSQL::Test::Cluster->new('main');
$node->init;
$node->start;
$node->safe_psql('postgres', 'CREATE EXTENSION test_spill');

my $res = $node->safe_psql(
	'postgres',
	qq{SELECT property || '|' || CASE WHEN holds THEN 'T' ELSE 'F' END
	  FROM test_spill_buffile_semantics($segments)
	  UNION ALL
	  SELECT property || '|' || CASE WHEN holds THEN 'T' ELSE 'F' END
	  FROM test_spill_tuplestore_buffers()});
my @rows = map { [ split /\|/ ] } split /\n/, $res;

# A put past temp_file_limit leaves the store usable, wherever it fails
foreach my $case (
	[ 'refused_dump', 'false, false' ],
	[ 'refused_dump_after_trim', 'false, true' ],
	[ 'failed_write', 'true, false' ],
	[ 'failed_write_forward_only', 'true, false, false' ])
{
	my ($ret, $out, $err) = $node->psql('postgres',
		"SELECT test_spill_tuplestore_failed_put($case->[1])");
	my $holds = $ret == 0 && $out eq 't';

	diag("tuplestore_$case->[0]: $err") unless $holds;
	push @rows, [ "tuplestore_$case->[0]_leaves_store", $holds ? 'T' : 'F' ];
}

# A holdable cursor that cannot spill at commit raises the error once per
# commit and frees the session's temporary file space.  The rows come from a
# table so that no other temporary file frees space.
{
	$node->safe_psql('postgres',
			"CREATE TABLE hold_src AS SELECT repeat('x', 1000) AS p\n"
		  . "  FROM generate_series(1, 5000)");
	my $hold = q{BEGIN;
DECLARE c CURSOR WITH HOLD FOR SELECT p FROM hold_src;
COMMIT;
};
	my ($ret, $out, $err) = $node->psql(
		'postgres',
		"SET temp_file_limit = '1MB';\nSET work_mem = '64kB';\n"
		  . $hold
		  . $hold
		  . "SELECT count(*) FROM (SELECT repeat('x', 100) AS p\n"
		  . "  FROM generate_series(1, 5000) ORDER BY 1) s;\n",
		on_error_stop => 0);
	my $nerr = () = $err =~ /temporary file size exceeds "temp_file_limit"/g;
	my $holds =
	  $nerr == 2 && $err !~ /WARNING|FATAL|PANIC/ && $out =~ /^5000$/m;

	diag("holdable_cursor_failed_put: $err") unless $holds;
	push @rows,
	  [ 'holdable_cursor_failed_put_cleans_up', $holds ? 'T' : 'F' ];
}

# A holdable cursor that fits temp_file_limit at commit only because its last
# blocks are still in buffers fails once, at the FETCH that writes them out,
# and cannot be run after that.  The failing limit depends on the build, so
# try limits one block apart.
{
	my ($seen, $holds) = (0, 1);

	for (my $limit = 880; $limit <= 1120; $limit += 8)
	{
		my ($ret, $out, $err) = $node->psql(
			'postgres',
			"SET temp_file_limit = '${limit}kB';\nSET work_mem = '64kB';\n"
			  . "SET temp_file_extra_buffers = 1;\n"
			  . "BEGIN;\nDECLARE c CURSOR WITH HOLD FOR\n"
			  . "  SELECT p FROM hold_src LIMIT 1000;\nCOMMIT;\n"
			  . "FETCH 20 FROM c;\n" x 50
			  . "CLOSE c;\n",
			on_error_stop => 0);
		my $nerr = () =
		  $err =~ /temporary file size exceeds "temp_file_limit"/g;
		my $norun = () = $err =~ /portal "c" cannot be run/g;
		my $nrows = () = $out =~ /^x+$/mg;

		# The limit is too low while the commit fails, and high enough once
		# every row comes back
		next if $err =~ /cursor "c" does not exist/ && $nerr == 1;
		last if $err eq '' && $nrows == 1000;
		$seen++;
		next
		  if $nerr == 1
		  && $norun >= 1
		  && $norun + $nrows / 20 == 49
		  && $err !~ /WARNING|FATAL|PANIC|does not exist/;
		diag("holdable_cursor_failed_fetch at ${limit}kB: $err");
		$holds = 0;
	}
	diag("holdable_cursor_failed_fetch: no limit fails a FETCH") unless $seen;
	push @rows,
	  [
		'holdable_cursor_failed_fetch_ends_cursor',
		$seen && $holds ? 'T' : 'F'
	  ];
}

my $file = SpillResult::write_table('semantics', $node,
	[ 'property', 'holds' ], \@rows);
is($_->[1], 'T', $_->[0]) foreach @rows;
note("results in $file");

$node->stop;
done_testing();
