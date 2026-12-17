--
-- A composite datum that is incompatible with the current definition of its
-- type is refused when it is stored.  If it were stored, logical decoding of
-- the transaction that stored it would fail, as the output plugin deforms the
-- row with the current descriptor, and the slot could not advance past that
-- transaction.
--

-- predictability
SET synchronous_commit = on;

-- the decoding errors' CONTEXT includes an LSN
\set VERBOSITY terse

CREATE TYPE ld_type AS (a bytea, i int);
SELECT 'init' FROM pg_create_logical_replication_slot('regression_slot', 'test_decoding');

-- Form a datum, alter the type underneath it in a later transaction, then
-- try to store the stale datum.
CREATE PROCEDURE ld_store() LANGUAGE plpgsql AS $$
DECLARE v ld_type;
BEGIN
  v := '(\\x4649584d45,1)'::ld_type;
  COMMIT;
  ALTER TYPE ld_type ALTER ATTRIBUTE a TYPE text;
  CREATE TABLE ld_tbl (id int, c ld_type);
  COMMIT;
  INSERT INTO ld_tbl VALUES (1, v);
END $$;
CALL ld_store();

-- Nothing was stored ...
SELECT count(*) FROM ld_tbl;

-- ... and the slot keeps decoding, including rows stored afterwards.
INSERT INTO ld_tbl VALUES (2, ROW('current', 2)::ld_type);
SELECT data FROM pg_logical_slot_get_changes('regression_slot', NULL, NULL, 'include-xids', '0', 'skip-empty-xacts', '1');

SELECT pg_drop_replication_slot('regression_slot');
DROP TABLE ld_tbl;
DROP PROCEDURE ld_store();
DROP TYPE ld_type;
