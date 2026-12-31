# Copyright (c) 2026, PostgreSQL Global Development Group

# Test two-phase decoding when two_phase is enabled at an explicit start LSN
# ahead of the slot's confirmed_flush, and when the slot's two_phase_at can be
# ahead of the LSN from which a later decoding session starts.
use strict;
use warnings FATAL => 'all';

use PostgreSQL::Test::Cluster;
use PostgreSQL::Test::Utils;
use Test::More;

my $node = PostgreSQL::Test::Cluster->new('primary');
$node->init(allows_streaming => 'logical');
$node->append_conf(
	'postgresql.conf',
	"max_prepared_transactions = 10\nwal_sender_timeout = 10min");
$node->start;

$node->safe_psql(
	'postgres', qq(
	CREATE TABLE t (id int primary key, v text);
	CREATE PUBLICATION pub FOR TABLE t;
));

my %pgoutput_options = (
	proto_version => 3,
	publication_names => 'pub',
	two_phase => 'on');

sub recvlogical_args
{
	my ($slot, $startpos, $endpos, $outfile) = @_;

	my @cmd = (
		$node->installed_command('pg_recvlogical'),
		'--dbname' => $node->connstr('postgres'),
		'--slot' => $slot,
		'--start',
		'--startpos' => $startpos,
		'--file' => $outfile);

	push @cmd, '--endpos' => $endpos, '--no-loop' if defined $endpos;

	for my $k (sort keys %pgoutput_options)
	{
		push @cmd, '--option' => "$k=$pgoutput_options{$k}";
	}

	return @cmd;
}

sub run_recvlogical
{
	my ($slot, $startpos, $endpos) = @_;

	my @cmd = recvlogical_args($slot, $startpos, $endpos, '-');
	my ($stdout, $stderr);
	my $timeout = IPC::Run::timeout($PostgreSQL::Test::Utils::timeout_default,
		exception => 'pg_recvlogical timed out');
	my $ret;

	eval {
		$ret = IPC::Run::run(\@cmd, '>' => \$stdout, '2>' => \$stderr, $timeout);
	};

	is($ret, 1, "pg_recvlogical on $slot succeeded")
	  or diag "error: $@\nstderr: $stderr";

	return $stdout;
}

sub prepare_xact
{
	my ($gid, $values) = @_;

	$node->safe_psql('postgres',
		"BEGIN; INSERT INTO t VALUES ($values); PREPARE TRANSACTION '$gid';");
}

sub count_matches
{
	my ($str, $needle) = @_;

	return 0 unless defined $str;
	my $count = () = $str =~ /\Q$needle\E/g;
	return $count;
}

sub start_unacked_recvlogical
{
	my ($slot, $startpos, $outfile) = @_;

	my $recv_err = '';
	my $recv = IPC::Run::start(
		[
			recvlogical_args($slot, $startpos, undef, $outfile),
			'--status-interval' => 3600,
		],
		'2>' => \$recv_err);

	if (!$node->poll_query_until('postgres',
			"SELECT active AND two_phase FROM pg_replication_slots"
		  . " WHERE slot_name = '$slot';"))
	{
		$recv->signal('KILL');
		$recv->finish;
		die "two_phase was not enabled at streaming start: $recv_err";
	}

	# Use SIGKILL so pg_recvlogical does not send final feedback.
	$recv->signal('KILL');
	$recv->finish;

	$node->poll_query_until('postgres',
			"SELECT active_pid IS NULL FROM pg_replication_slots"
		  . " WHERE slot_name = '$slot';")
	  or die "slot $slot was not released";
}

# Part 1: enable two_phase at an explicit start LSN ahead of confirmed_flush,
# disconnect without acknowledging, then decode from confirmed_flush in a later
# session.  The prepared transaction must be sent exactly once and must not
# trigger an assertion in ReorderBufferFinishPrepared().
SKIP:
{
	skip "IPC::Run start/kill is not reliable on Windows", 3
	  if $windows_os;

	$node->safe_psql('postgres',
		"SELECT pg_create_logical_replication_slot('s_start_lsn', 'pgoutput');");
	my $confirmed = $node->safe_psql('postgres',
			"SELECT confirmed_flush_lsn FROM pg_replication_slots"
		  . " WHERE slot_name = 's_start_lsn';");

	# Let a later decoding session reach consistency before the prepared
	# transaction.
	$node->safe_psql('postgres', 'SELECT pg_log_standby_snapshot()');

	prepare_xact('p1', "1, 'p1val'");
	$node->safe_psql('postgres', "INSERT INTO t VALUES (99, 'pad')");
	my $startpos = $node->safe_psql('postgres', 'SELECT pg_current_wal_lsn()');

	start_unacked_recvlogical('s_start_lsn', $startpos,
		$node->basedir . '/s1.out');

	my $confirmed_after = $node->safe_psql('postgres',
			"SELECT confirmed_flush_lsn FROM pg_replication_slots"
		  . " WHERE slot_name = 's_start_lsn';");
	is($confirmed_after, $confirmed, 'confirmed_flush did not advance');

	$node->safe_psql('postgres', "COMMIT PREPARED 'p1'");
	$node->safe_psql('postgres', "INSERT INTO t VALUES (2, 'end')");
	$node->safe_psql('postgres', 'SELECT pg_log_standby_snapshot()');
	my $endpos = $node->safe_psql('postgres', 'SELECT pg_current_wal_lsn()');
	$node->safe_psql('postgres', "INSERT INTO t VALUES (101, 'past_endpos')");

	my $output = $node->pg_recvlogical_upto(
		'postgres', 's_start_lsn', $endpos,
		$PostgreSQL::Test::Utils::timeout_default,
		%pgoutput_options);

	is(count_matches($output, "p1\0"), 3,
		'prepared transaction sent exactly once');
	is(count_matches($output, 'p1val'), 1,
		'prepared transaction changes sent exactly once');
}

# Part 2: a session that starts at an explicit LSN after the prepare record
# must still replay the prepared transaction at COMMIT PREPARED.
{
	$node->safe_psql('postgres',
		"SELECT pg_create_logical_replication_slot('s_forward', 'pgoutput');");

	prepare_xact('p2', "3, 'p2val'");
	my $startpos = $node->safe_psql('postgres', 'SELECT pg_current_wal_lsn()');
	$node->safe_psql('postgres', "COMMIT PREPARED 'p2'");
	$node->safe_psql('postgres', "INSERT INTO t VALUES (4, 'after')");
	my $endpos = $node->safe_psql('postgres', 'SELECT pg_current_wal_lsn()');
	$node->safe_psql('postgres', "INSERT INTO t VALUES (102, 'past_endpos')");

	my $output = run_recvlogical('s_forward', $startpos, $endpos);

	is(count_matches($output, "p2\0"), 3,
		'prepared transaction replayed exactly once');
	is(count_matches($output, 'p2val'), 1,
		'prepared transaction changes replayed exactly once');
}

# Part 3: when confirmed_flush advances past the explicit start LSN, prepares
# skipped before the start LSN must still be replayed after a restart.
{
	$node->safe_psql('postgres',
		"SELECT pg_create_logical_replication_slot('s_ack', 'pgoutput');");

	prepare_xact('ack1', "5, 'ack1val'");
	prepare_xact('ack2', "6, 'ack2val'");
	my $startpos = $node->safe_psql('postgres', 'SELECT pg_current_wal_lsn()');

	# Generate a regular transaction after startpos so that the session has
	# something to acknowledge and advances confirmed_flush past startpos.
	$node->safe_psql('postgres', "INSERT INTO t VALUES (7, 'acked')");
	my $acked_lsn = $node->safe_psql('postgres', 'SELECT pg_current_wal_lsn()');
	$node->safe_psql('postgres', "INSERT INTO t VALUES (70, 'past_ack')");

	run_recvlogical('s_ack', $startpos, $acked_lsn);

	$node->poll_query_until('postgres',
			"SELECT confirmed_flush_lsn > '$startpos'::pg_lsn"
		  . " FROM pg_replication_slots WHERE slot_name = 's_ack';")
	  or die "confirmed_flush did not advance";

	$node->safe_psql('postgres', "COMMIT PREPARED 'ack1'");
	$node->safe_psql('postgres', "COMMIT PREPARED 'ack2'");
	$node->safe_psql('postgres', "INSERT INTO t VALUES (8, 'end')");
	my $endpos = $node->safe_psql('postgres', 'SELECT pg_current_wal_lsn()');
	$node->safe_psql('postgres', "INSERT INTO t VALUES (80, 'past_endpos')");

	my $output = $node->pg_recvlogical_upto(
		'postgres', 's_ack', $endpos,
		$PostgreSQL::Test::Utils::timeout_default,
		%pgoutput_options);

	is(count_matches($output, "ack1\0"), 3,
		'ack1 prepared transaction sent exactly once');
	is(count_matches($output, "ack2\0"), 3,
		'ack2 prepared transaction sent exactly once');
	unlike($output, qr/\Qacked\E/, 'acknowledged regular transaction not resent');
}

$node->stop();
done_testing();
