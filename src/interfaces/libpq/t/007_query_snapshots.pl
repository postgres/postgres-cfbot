# Copyright (c) 2026, PostgreSQL Global Development Group
use strict;
use warnings FATAL => 'all';

use PostgreSQL::Test::Cluster;
use PostgreSQL::Test::Utils;
use Test::More;

my $node = PostgreSQL::Test::Cluster->new('pinned_snapshots');
$node->init;
$node->start;

command_ok(
	[ 'libpq_testclient', '--pinned-snapshots', $node->connstr('postgres') ],
	'libpq exposes one result per snapshot exchange and preserves release acknowledgments');


done_testing();
