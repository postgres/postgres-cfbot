# Copyright (c) 2026, PostgreSQL Global Development Group

# This tests that row-level security policies cannot hide large object
# references from vacuumlo.  A run that a policy would affect must fail
# without removing anything.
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

# regress_lo_user owns the large objects, so it is allowed to remove them,
# but it is not the owner of the table that references them.
$node->safe_psql(
	$dbname, q{
    CREATE ROLE regress_lo_user LOGIN;
    CREATE TABLE t_rls (loid oid);
    ALTER TABLE t_rls ENABLE ROW LEVEL SECURITY;
    CREATE POLICY p_select ON t_rls FOR SELECT USING (false);
    GRANT SELECT ON t_rls TO regress_lo_user;
});

my $referenced = $node->safe_psql($dbname,
	"SET ROLE regress_lo_user; SELECT lo_create(0)");
my $orphan = $node->safe_psql($dbname,
	"SET ROLE regress_lo_user; SELECT lo_create(0)");
$node->safe_psql($dbname, "INSERT INTO t_rls VALUES ('$referenced')");

sub lo_exists
{
	my ($oid) = @_;
	return $node->safe_psql($dbname,
		"SELECT count(*) FROM pg_largeobject_metadata WHERE oid = $oid");
}

# The policy hides the referencing row from regress_lo_user, so vacuumlo
# must fail rather than treat the referenced large object as an orphan.
$node->command_fails_like(
	[ 'vacuumlo', '--username' => 'regress_lo_user', $dbname ],
	qr/query would be affected by row-level security policy for table "t_rls"/,
	'vacuumlo fails when a row-level security policy would hide rows');
is(lo_exists($referenced), '1',
	'referenced large object is kept after the failed run');
is(lo_exists($orphan), '1', 'nothing is removed by the failed run');

# The error does not depend on whether any rows are hidden, so a policy
# that hides no rows must make vacuumlo fail as well.
$node->safe_psql($dbname, "ALTER POLICY p_select ON t_rls USING (true)");
$node->command_fails_like(
	[ 'vacuumlo', '--username' => 'regress_lo_user', $dbname ],
	qr/query would be affected by row-level security policy for table "t_rls"/,
	'vacuumlo fails when a row-level security policy hides no rows');
is(lo_exists($referenced), '1',
	'referenced large object is kept when the policy hides no rows');
is(lo_exists($orphan), '1',
	'nothing is removed when the policy hides no rows');
$node->safe_psql($dbname, "ALTER POLICY p_select ON t_rls USING (false)");

# Owning the table is not enough when row-level security is forced.
$node->safe_psql(
	$dbname, q{
    ALTER TABLE t_rls OWNER TO regress_lo_user;
    ALTER TABLE t_rls FORCE ROW LEVEL SECURITY;
});
$node->command_fails_like(
	[ 'vacuumlo', '--username' => 'regress_lo_user', $dbname ],
	qr/query would be affected by row-level security policy for table "t_rls"/,
	'vacuumlo fails for the table owner when row-level security is forced');
is(lo_exists($referenced), '1',
	'referenced large object is kept after the owner run');
is(lo_exists($orphan), '1', 'nothing is removed by the owner run');

# A role with BYPASSRLS sees the referencing row and can run vacuumlo.
$node->safe_psql($dbname, "ALTER ROLE regress_lo_user BYPASSRLS");
$node->command_like(
	[ 'vacuumlo', '--verbose', '--username' => 'regress_lo_user', $dbname ],
	qr/Successfully removed 1 large objects/,
	'vacuumlo run by a BYPASSRLS role removes only the orphan');
is(lo_exists($referenced), '1',
	'referenced large object is kept after the BYPASSRLS run');
is(lo_exists($orphan), '0', 'orphan large object is removed');

$node->stop;
done_testing();
