
# Copyright (c) 2021-2026, PostgreSQL Global Development Group

# This test checks that constraints work on subscriber
use strict;
use warnings FATAL => 'all';
use PostgreSQL::Test::Cluster;
use PostgreSQL::Test::Utils;
use Test::More;

# Initialize publisher node
my $node_publisher = PostgreSQL::Test::Cluster->new('publisher');
$node_publisher->init(allows_streaming => 'logical');
$node_publisher->start;

# Create subscriber node
my $node_subscriber = PostgreSQL::Test::Cluster->new('subscriber');
$node_subscriber->init;
$node_subscriber->start;

# Setup structure on publisher
$node_publisher->safe_psql('postgres',
	"CREATE TABLE tab_fk (bid int PRIMARY KEY);");
$node_publisher->safe_psql('postgres',
	"CREATE TABLE tab_fk_ref (id int PRIMARY KEY, junk text, bid int REFERENCES tab_fk (bid));"
);

# Setup structure on subscriber; column order intentionally different
$node_subscriber->safe_psql('postgres',
	"CREATE TABLE tab_fk (bid int PRIMARY KEY);");
$node_subscriber->safe_psql('postgres',
	"CREATE TABLE tab_fk_ref (id int PRIMARY KEY, bid int REFERENCES tab_fk (bid), junk text);"
);

# Setup logical replication
my $publisher_connstr = $node_publisher->connstr . ' dbname=postgres';
$node_publisher->safe_psql('postgres',
	"CREATE PUBLICATION tap_pub FOR ALL TABLES;");

$node_subscriber->safe_psql('postgres',
	"CREATE SUBSCRIPTION tap_sub CONNECTION '$publisher_connstr' PUBLICATION tap_pub WITH (copy_data = false)"
);

$node_publisher->wait_for_catchup('tap_sub');

$node_publisher->safe_psql('postgres',
	"INSERT INTO tab_fk (bid) VALUES (1);");
# "junk" value is meant to be large enough to force out-of-line storage
$node_publisher->safe_psql('postgres',
	"INSERT INTO tab_fk_ref (id, bid, junk) VALUES (1, 1, repeat(pi()::text,20000));"
);

$node_publisher->wait_for_catchup('tap_sub');

# Check data on subscriber
my $result = $node_subscriber->safe_psql('postgres',
	"SELECT count(*), min(bid), max(bid) FROM tab_fk;");
is($result, qq(1|1|1), 'check replicated tab_fk inserts on subscriber');

$result = $node_subscriber->safe_psql('postgres',
	"SELECT count(*), min(bid), max(bid) FROM tab_fk_ref;");
is($result, qq(1|1|1), 'check replicated tab_fk_ref inserts on subscriber');

# Drop the fk on publisher
$node_publisher->safe_psql('postgres', "DROP TABLE tab_fk CASCADE;");

# Insert data
$node_publisher->safe_psql('postgres',
	"INSERT INTO tab_fk_ref (id, bid) VALUES (2, 2);");

$node_publisher->wait_for_catchup('tap_sub');

# FK is not enforced on subscriber
$result = $node_subscriber->safe_psql('postgres',
	"SELECT count(*), min(bid), max(bid) FROM tab_fk_ref;");
is($result, qq(2|1|2), 'check FK ignored on subscriber');

# Add replica trigger
$node_subscriber->safe_psql(
	'postgres', qq{
CREATE FUNCTION filter_basic_dml_fn() RETURNS TRIGGER AS \$\$
BEGIN
    IF (TG_OP = 'INSERT') THEN
        IF (NEW.id < 10) THEN
            RETURN NEW;
        ELSE
            RETURN NULL;
        END IF;
    ELSIF (TG_OP = 'UPDATE') THEN
        RETURN NULL;
    ELSE
        RAISE WARNING 'Unknown action';
        RETURN NULL;
    END IF;
END;
\$\$ LANGUAGE plpgsql;
CREATE TRIGGER filter_basic_dml_trg
    BEFORE INSERT OR UPDATE OF bid ON tab_fk_ref
    FOR EACH ROW EXECUTE PROCEDURE filter_basic_dml_fn();
ALTER TABLE tab_fk_ref ENABLE REPLICA TRIGGER filter_basic_dml_trg;
});

# Insert data
$node_publisher->safe_psql('postgres',
	"INSERT INTO tab_fk_ref (id, bid) VALUES (10, 10);");

$node_publisher->wait_for_catchup('tap_sub');

# The trigger should cause the insert to be skipped on subscriber
$result = $node_subscriber->safe_psql('postgres',
	"SELECT count(*), min(bid), max(bid) FROM tab_fk_ref;");
is($result, qq(2|1|2), 'check replica insert trigger applied on subscriber');

# Update data
$node_publisher->safe_psql('postgres',
	"UPDATE tab_fk_ref SET bid = 2 WHERE bid = 1;");

$node_publisher->wait_for_catchup('tap_sub');

# The trigger should cause the update to be skipped on subscriber
$result = $node_subscriber->safe_psql('postgres',
	"SELECT count(*), min(bid), max(bid) FROM tab_fk_ref;");
is($result, qq(2|1|2),
	'check replica update column trigger applied on subscriber');

# Update on a column not specified in the trigger, but it will trigger
# anyway because logical replication ships all columns in an update.
$node_publisher->safe_psql('postgres',
	"UPDATE tab_fk_ref SET id = 6 WHERE id = 1;");

$node_publisher->wait_for_catchup('tap_sub');

$result = $node_subscriber->safe_psql('postgres',
	"SELECT count(*), min(id), max(id) FROM tab_fk_ref;");
is($result, qq(2|1|2),
	'check column trigger applied even on update for other column');

# Only the subscriber has domain constraints and the extra column.
$node_publisher->safe_psql(
	'postgres', q{
	CREATE TABLE tab_domain (id int PRIMARY KEY, qty int, payload text);
	ALTER TABLE tab_domain ALTER payload SET STORAGE EXTERNAL;
	INSERT INTO tab_domain VALUES (1, 10, repeat('x', 10000));
});
$node_subscriber->safe_psql(
	'postgres', q{
	CREATE DOMAIN required_text AS text NOT NULL;
	CREATE DOMAIN checked_int AS int CONSTRAINT qty_nonnull CHECK (VALUE IS NOT NULL);
	CREATE TABLE tab_domain (id int PRIMARY KEY, qty checked_int,
		payload required_text, extra required_text);
});

# Initial COPY must reject the implicit NULL in extra.  A valid default
# lets the existing subscription retry and finish the copy.
my $null_error = qr/domain public\.required_text does not allow null values/;
my $offset = -s $node_subscriber->logfile;
$node_subscriber->safe_psql('postgres',
	'ALTER SUBSCRIPTION tap_sub REFRESH PUBLICATION');
$node_subscriber->wait_for_log($null_error, $offset);
my $set_default = q{ALTER TABLE tab_domain ALTER extra SET DEFAULT 'local'};
$node_subscriber->safe_psql('postgres', $set_default);
$node_subscriber->wait_for_subscription_sync($node_publisher, 'tap_sub');
is($node_subscriber->safe_psql('postgres', 'SELECT extra FROM tab_domain'),
	'local', 'initial copy uses the subscriber column default');

# The apply worker must check the same omitted column on INSERT.
$node_subscriber->safe_psql('postgres',
	'ALTER TABLE tab_domain ALTER extra DROP DEFAULT');
$offset = -s $node_subscriber->logfile;
$node_publisher->safe_psql('postgres',
	"INSERT INTO tab_domain VALUES (2, 20, 'two')");
$node_subscriber->wait_for_log($null_error, $offset);
$node_subscriber->safe_psql('postgres', $set_default);
$node_publisher->wait_for_catchup('tap_sub');

# Explicit NULL on INSERT must go through the supplied column's domain CHECK.
# Relax the column type after the error so the same INSERT can be replayed.
$offset = -s $node_subscriber->logfile;
$node_publisher->safe_psql('postgres',
	"INSERT INTO tab_domain VALUES (3, NULL, 'three')");
$node_subscriber->wait_for_log(qr/violates check constraint "qty_nonnull"/,
	$offset);
$node_subscriber->safe_psql('postgres',
	'ALTER TABLE tab_domain ALTER qty TYPE int');
$node_publisher->wait_for_catchup('tap_sub');

# Old keys contain NULL placeholders.  A key update must also preserve an
# unchanged TOAST value, while an explicit NULL on UPDATE must be rejected.
$node_subscriber->safe_psql('postgres',
	'ALTER SUBSCRIPTION tap_sub SET (binary = true)');
$node_publisher->safe_psql(
	'postgres', q{
	UPDATE tab_domain SET id = 11 WHERE id = 1;
	DELETE FROM tab_domain WHERE id = 3;
});
$node_publisher->wait_for_catchup('tap_sub');
$offset = -s $node_subscriber->logfile;
$node_publisher->safe_psql('postgres',
	'UPDATE tab_domain SET payload = NULL WHERE id = 11');
$node_subscriber->wait_for_log($null_error, $offset);
is( $node_subscriber->safe_psql(
		'postgres',
		'SELECT id, qty, length(payload), extra FROM tab_domain ORDER BY id'),
	"2|20|3|local\n11|10|10000|local",
	'key change, delete and rejected UPDATE leave the expected rows');

$node_subscriber->stop('fast');
$node_publisher->stop('fast');

done_testing();
