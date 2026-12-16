
# Copyright (c) 2021-2026, PostgreSQL Global Development Group

use strict;
use warnings FATAL => 'all';

use PostgreSQL::Test::Cluster;
use Test::More;

my $node = PostgreSQL::Test::Cluster->new('main');
$node->init;
$node->start;

$node->issues_sql_like(
	[ 'vacuumdb', '--all' ],
	qr/statement: VACUUM.*statement: VACUUM/s,
	'vacuum all databases');

$node->safe_psql(
	'postgres', q(
	CREATE DATABASE regression_invalid;
	UPDATE pg_database SET datconnlimit = -2 WHERE datname = 'regression_invalid';
));
$node->command_ok([ 'vacuumdb', '--all' ],
	'invalid database not targeted by vacuumdb -a');

# Doesn't quite belong here, but don't want to waste time by creating an
# invalid database in 010_vacuumdb.pl as well.
$node->command_fails_like(
	[ 'vacuumdb', '--dbname' => 'regression_invalid' ],
	qr/FATAL:  cannot connect to invalid database "regression_invalid"/,
	'vacuumdb cannot target invalid database');

# --exclude-database tests
$node->safe_psql('postgres', q(CREATE DATABASE regression_excl_test;));
$node->safe_psql('postgres', q(CREATE DATABASE regression_excl_test2;));
$node->safe_psql('postgres', q(CREATE DATABASE "Regression_Excl_Mixed";));

$node->command_checks_all(
	[ 'vacuumdb', '--all', '--exclude-database' => 'regression_excl_test' ],
	0,
	[
		qr/^(?!.*vacuuming database "regression_excl_test").*$/s,
		qr/vacuuming database "regression_excl_test2"/
	],
	[qr//],
	'vacuumdb --all --exclude-database skips specified database');

$node->command_checks_all(
	[
		'vacuumdb', '--all',
		'-D' => 'regression_excl_test',
		'-D' => 'regression_excl_test2'
	],
	0,
	[
		qr/^(?!.*vacuuming database "regression_excl_test")(?!.*vacuuming database "regression_excl_test2").*$/s
	],
	[qr//],
	'vacuumdb --all with multiple -D switches');

$node->command_checks_all(
	[ 'vacuumdb', '--all', '--exclude-database' => 'regression_excl_*' ],
	0,
	[
		qr/^(?!.*vacuuming database "regression_excl_test")(?!.*vacuuming database "regression_excl_test2").*$/s,
		qr/vacuuming database "postgres"/
	],
	[qr//],
	'vacuumdb --all --exclude-database with wildcard pattern');

$node->command_checks_all(
	[
		'vacuumdb', '--all',
		'--exclude-database' => '"Regression_Excl_Mixed"'
	],
	0,
	[qr/^(?!.*vacuuming database "Regression_Excl_Mixed").*$/s],
	[qr//],
	'vacuumdb --all --exclude-database with quoted mixed-case name');

$node->command_checks_all(
	[ 'vacuumdb', '--all', '--exclude-database' => 'Regression_Excl_Mixed' ],
	1,
	[qr/^$/],
	[
		qr/no matching databases were found for pattern "Regression_Excl_Mixed"/
	],
	'vacuumdb --all --exclude-database folds unquoted names to lower case');

$node->command_checks_all(
	[
		'vacuumdb', '--all',
		'-D' => 'regression_excl_test',
		'-D' => 'regression_excl_nonexistent'
	],
	1,
	[qr/^$/],
	[
		qr/no matching databases were found for pattern "regression_excl_nonexistent"/
	],
	'vacuumdb --all --exclude-database fails for pattern matching no database'
);

$node->command_checks_all(
	[ 'vacuumdb', '--all', '--exclude-database' => 'postgres' ],
	0,
	[
		qr/^(?!.*vacuuming database "postgres").*$/s,
		qr/vacuuming database "template1"/
	],
	[qr//],
	'vacuumdb --all --exclude-database can exclude the maintenance database');

$node->command_checks_all(
	[
		'vacuumdb', '--all',
		'--analyze-in-stages', '--exclude-database' => 'regression_excl_*'
	],
	0,
	[
		qr/^(?!.*processing database "regression_excl_).*$/s,
		qr/processing database "postgres"/
	],
	[qr//],
	'vacuumdb --all --analyze-in-stages --exclude-database skips matching databases'
);

$node->command_fails_like(
	[ 'vacuumdb', '--all', '--exclude-database' => 'myhost.mydb' ],
	qr/improper qualified name \(too many dotted names\): myhost\.mydb/,
	'vacuumdb --all --exclude-database rejects multipart database names');

$node->command_ok(
	[ 'vacuumdb', '--all', '--exclude-database' => 'template0' ],
	'vacuumdb --all --exclude-database accepts non-connectable database');

$node->command_fails_like(
	[ 'vacuumdb', '--exclude-database' => 'regression_excl_test' ],
	qr/cannot use the "exclude-database" option without the "all" option/,
	'cannot use --exclude-database without --all');

$node->command_fails_like(
	[
		'vacuumdb',
		'--dbname' => 'postgres',
		'--exclude-database' => 'regression_excl_test'
	],
	qr/options -d\/--dbname and -D\/--exclude-database cannot be used together/,
	'cannot use --exclude-database with --dbname');

done_testing();
