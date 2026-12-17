# Copyright (c) 2026, PostgreSQL Global Development Group

# Random BufFile operations checked against a model, on temporary and fileset
# files, near the start of a file and around the end of its first 1GB
# segment (about 1GB written per seed); and random tuplestore calls on a
# store that stays in memory and one that spills, checked against each other,
# also with rows of a few bytes, enough of them to thin the spilled store's
# position index.  Both run with several settings of temp_file_extra_buffers.
# The summary goes to stress-<label>.txt.
#
# SPILL_STRESS_SEEDS (default 200) and SPILL_STRESS_BOUNDARY_SEEDS (default
# 4) set the number of seeds, SPILL_STRESS_OPS (default 20000) the
# operations per seed.
use strict;
use warnings FATAL => 'all';
use FindBin;
use lib $FindBin::RealBin;
use PostgreSQL::Test::Cluster;
use PostgreSQL::Test::Utils;
use SpillResult;
use Test::More;

if (!$ENV{PG_TEST_EXTRA} || $ENV{PG_TEST_EXTRA} !~ /\bspill_stress\b/)
{
	plan skip_all => "test spill_stress not enabled in PG_TEST_EXTRA";
}

my $seeds = $ENV{SPILL_STRESS_SEEDS} // 200;
my $bseeds = $ENV{SPILL_STRESS_BOUNDARY_SEEDS} // 4;
my $nops = $ENV{SPILL_STRESS_OPS} // 20000;

my $node = PostgreSQL::Test::Cluster->new('main');
$node->init;
$node->start;
$node->safe_psql('postgres', 'CREATE EXTENSION test_spill');

my @rows;

# Run $call for $n seeds from $from (default 1), each after $setup, which may
# be a function of the seed.  Add a row with the count of failures, the first
# one and $ops (default $nops), which is only reported.
sub run_seeds
{
	my ($what, $n, $call, $setup, $from, $ops) = @_;
	my ($fail, $first) = (0, '');

	$from //= 1;
	for my $seed ($from .. $from + $n - 1)
	{
		my $sql =
			(ref $setup ? $setup->($seed) : $setup // '')
		  . "SELECT "
		  . $call->($seed);
		my ($ret, $out, $err) = $node->psql('postgres', $sql);
		next if $ret == 0 && $out =~ /^ok/;
		$fail++;
		if (!$first)
		{
			($first = "$sql: $err") =~ s/\s+/ /g;
		}
	}
	push @rows, [ $what, $n, $ops // $nops, $fail, $first ];
	is($fail, 0, "$what, $n seeds") or diag($first);
}

# Numbers of extra buffers to try near the start of a file
my @nbufs = (1, 3, 16);

# Around the end of a segment: four seeds run 1 and 16 each with and without
# stones, and the next four swap the odd and the even seeds
my $boundary_setup = sub {
	"SET temp_file_extra_buffers = "
	  . (16, 16, 1, 1, 1, 1, 16, 16)[ ($_[0] - 1) % 8 ] . ";\n";
};

foreach my $kind (0, 1)
{
	foreach my $boundary (0, 1)
	{
		foreach my $i ($boundary ? (undef) : (0 .. $#nbufs))
		{
			my $nb = defined $i ? $nbufs[$i] : undef;
			# seeds split among the buffer counts, rounded up
			my $n = $boundary ? $bseeds : int(($seeds + $#nbufs) / @nbufs);

			run_seeds(
				'buffile '
				  . ($kind       ? 'fileset'             : 'temporary')
				  . ($boundary   ? ', segment boundary'  : ', file start')
				  . (defined $nb ? ", $nb extra buffers" : ''),
				$n,
				sub {
					"test_spill_buffile_stress($_[0], $nops, $kind, "
					  . ($boundary ? 'true' : 'false') . ")";
				},
				defined $nb
				? "SET temp_file_extra_buffers = $nb;\n"
				: $boundary_setup,
				defined $i ? 1 + $i * $n : 1);
		}
	}
}
# More extra buffers than the default, for every fourth seed
my $store_setup =
  sub { $_[0] % 4 ? '' : "SET temp_file_extra_buffers = 256;\n" };

run_seeds('tuplestore, memory against spilled',
	$seeds, sub { "test_spill_tuplestore_stress($_[0], $nops, 70000)" },
	$store_setup);

# Narrow rows need more operations to fill the index: fewer seeds, each longer
my $narrow_ops = 8 * $nops;
run_seeds(
	'tuplestore, narrow rows',
	int(($seeds + 7) / 8),
	sub { "test_spill_tuplestore_stress($_[0], $narrow_ops, 0)" },
	$store_setup, 1, $narrow_ops);

my $file = SpillResult::write_table('stress', $node,
	[ 'test', 'seeds', 'ops', 'failures', 'first failure' ], \@rows);
note("results in $file");

$node->stop;
done_testing();
