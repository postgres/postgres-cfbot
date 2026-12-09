
# Copyright (c) 2026, PostgreSQL Global Development Group

# A dictionary-compressed datum names its dictionary by OID.  If the row at
# that OID ever held another dictionary than the one a value was compressed
# with, decoding the value with it would return wrong data rather than fail.
# The lifecycle rules keep that from happening; this test checks the
# backstop for when they are broken anyway: zstd writes the ID of the
# dictionary into each frame, lz4_dict writes a fingerprint of the
# dictionary into each value, and decoding checks either against the
# dictionary found at the OID.
#
# Force the case.  Compress values of table a with a's dictionary, delete
# that dictionary's row, and, in binary-upgrade mode (used only to choose
# the OID), install b's dictionary at the same OID.  Reading a's values must
# then fail with the mismatch error, whole and sliced, and never return
# data.  Tables c and d do the same for lz4_dict, if the server has lz4.

use strict;
use warnings FATAL => 'all';

use PostgreSQL::Test::Cluster;
use PostgreSQL::Test::Utils;
use Test::More;

my $node = PostgreSQL::Test::Cluster->new('main');
$node->init;
$node->start;

if ($node->safe_psql('postgres',
		"SELECT NOT (enumvals @> '{zstd}') FROM pg_settings WHERE name = 'default_toast_compression'"
	) eq 't')
{
	plan skip_all => 'server built without zstd';
}
my $have_lz4 = $node->safe_psql('postgres',
	"SELECT enumvals @> '{lz4}' FROM pg_settings WHERE name = 'default_toast_compression'"
) eq 't';

# Two tables with unlike content, so their dictionaries differ.  The
# dictionaries are trained in transactions of their own, since a dictionary
# compresses nothing in the transaction that trained it.
$node->safe_psql(
	'postgres', q{
CREATE FUNCTION doc(i int, tag text) RETURNS text LANGUAGE sql IMMUTABLE AS $$
  SELECT format('{"id": %s, "tag": "%s", "status": "active", "notes": "%s"}',
                i, tag, repeat(tag || ' lorem ipsum dolor sit amet ', 60))
$$;
CREATE TABLE a (id int, f text COMPRESSION zstd_dict);
INSERT INTO a SELECT g, doc(g, 'alpha') FROM generate_series(1, 400) g;
CREATE TABLE b (id int, f text COMPRESSION zstd_dict);
INSERT INTO b SELECT g, doc(g, 'omega ' || md5(g::text)) FROM generate_series(1, 400) g;
});
$node->safe_psql('postgres',
	"SELECT pg_train_toast_dictionary('a', 'f', 4096)");
$node->safe_psql('postgres',
	"SELECT pg_train_toast_dictionary('b', 'f', 4096)");
$node->safe_psql(
	'postgres', q{
UPDATE a SET f = f || '' WHERE id = 7;
CREATE TABLE a_dict AS
  SELECT oid AS dictid FROM pg_toast_dictionary WHERE tdrelid = 'a'::regclass;
CREATE TABLE b_dict AS
  SELECT tddict FROM pg_toast_dictionary WHERE tdrelid = 'b'::regclass;
});
is( $node->safe_psql(
		'postgres', "SELECT pg_column_compression(f) FROM a WHERE id = 7"),
	'zstd_dict',
	'value of a is compressed with its dictionary');

if ($have_lz4)
{
	$node->safe_psql(
		'postgres', q{
CREATE TABLE c (id int, f text COMPRESSION lz4_dict);
INSERT INTO c SELECT g, doc(g, 'alpha') FROM generate_series(1, 400) g;
CREATE TABLE d (id int, f text COMPRESSION lz4_dict);
INSERT INTO d SELECT g, doc(g, 'omega ' || md5(g::text)) FROM generate_series(1, 400) g;
});
	$node->safe_psql('postgres',
		"SELECT pg_train_toast_dictionary('c', 'f', 4096)");
	$node->safe_psql('postgres',
		"SELECT pg_train_toast_dictionary('d', 'f', 4096)");
	$node->safe_psql(
		'postgres', q{
UPDATE c SET f = f || '' WHERE id = 7;
CREATE TABLE c_dict AS
  SELECT oid AS dictid FROM pg_toast_dictionary WHERE tdrelid = 'c'::regclass;
CREATE TABLE d_dict AS
  SELECT tddict FROM pg_toast_dictionary WHERE tdrelid = 'd'::regclass;
});
	is( $node->safe_psql(
			'postgres', "SELECT pg_column_compression(f) FROM c WHERE id = 7"
		),
		'lz4_dict',
		'value of c is compressed with its dictionary');
}

# Restart in binary-upgrade mode so binary_upgrade_add_toast_dictionary()
# is callable.  Objects are created before the restart, since
# binary-upgrade mode wants preassigned OIDs for new relations.
$node->stop;
$node->start(options => '-b');

$node->safe_psql(
	'postgres', q{
DELETE FROM pg_toast_dictionary WHERE tdrelid = 'a'::regclass;
SELECT binary_upgrade_add_toast_dictionary('b'::regclass, 2::int2,
         (SELECT dictid FROM a_dict), false, false,
         (SELECT tddict FROM b_dict));
});
is( $node->safe_psql(
		'postgres', q{
SELECT tdrelid::regclass FROM pg_toast_dictionary
  WHERE oid = (SELECT dictid FROM a_dict)}),
	'b',
	"b's dictionary sits at the OID of a's dictionary");

my ($ret, $stdout, $stderr) =
  $node->psql('postgres', "SELECT f FROM a WHERE id = 7");
isnt($ret, 0, 'reading the value fails');
is($stdout, '', 'reading the value returns no data');
like(
	$stderr,
	qr/ERROR:  compressed value does not match compression dictionary \d+/,
	'reading the value reports the dictionary mismatch');

($ret, $stdout, $stderr) =
  $node->psql('postgres', "SELECT substr(f, 1, 20) FROM a WHERE id = 7");
isnt($ret, 0, 'reading a slice of the value fails');
like(
	$stderr,
	qr/ERROR:  compressed value does not match compression dictionary \d+/,
	'reading a slice of the value reports the dictionary mismatch');

# Values of a compressed without a dictionary still read back.
is( $node->safe_psql(
		'postgres',
		"SELECT bool_and(f = doc(id, 'alpha')) FROM a WHERE id <> 7"),
	't',
	'other values of a read back exactly');

SKIP:
{
	skip 'server built without lz4', 6 unless $have_lz4;

	# An lz4 block does not say which dictionary it needs, and decoding it
	# with another one returns wrong data.  The fingerprint in the value
	# turns that into the mismatch error.
	$node->safe_psql(
		'postgres', q{
DELETE FROM pg_toast_dictionary WHERE tdrelid = 'c'::regclass;
SELECT binary_upgrade_add_toast_dictionary('d'::regclass, 2::int2,
         (SELECT dictid FROM c_dict), false, false,
         (SELECT tddict FROM d_dict));
});
	is( $node->safe_psql(
			'postgres', q{
SELECT tdrelid::regclass FROM pg_toast_dictionary
  WHERE oid = (SELECT dictid FROM c_dict)}),
		'd',
		"d's dictionary sits at the OID of c's dictionary");

	($ret, $stdout, $stderr) =
	  $node->psql('postgres', "SELECT f FROM c WHERE id = 7");
	isnt($ret, 0, 'reading the lz4_dict value fails');
	is($stdout, '', 'reading the lz4_dict value returns no data');
	like(
		$stderr,
		qr/ERROR:  compressed value does not match compression dictionary \d+/,
		'reading the lz4_dict value reports the dictionary mismatch');

	($ret, $stdout, $stderr) =
	  $node->psql('postgres', "SELECT substr(f, 1, 20) FROM c WHERE id = 7");
	like(
		$stderr,
		qr/ERROR:  compressed value does not match compression dictionary \d+/,
		'reading a slice of the lz4_dict value reports the dictionary mismatch'
	);

	is( $node->safe_psql(
			'postgres',
			"SELECT bool_and(f = doc(id, 'alpha')) FROM c WHERE id <> 7"),
		't',
		'other values of c read back exactly');
}

$node->stop;
done_testing();
