--
-- Test explicit subtransactions
--

CREATE TABLE subtransaction_tbl (
    i integer
);

--
-- We use this wrapper to catch errors and return errormsg only,
-- because values of $::errorinfo variable contain procedure name which
-- includes OID, so it's not stable
--
CREATE FUNCTION pltcl_wrapper(statement text) RETURNS text
AS $$
    if [catch {spi_exec $1} msg] {
        return "ERROR: $msg"
    } else {
        return "SUCCESS: $msg"
    }
$$ LANGUAGE pltcl;

-- Test subtransaction successfully committed

CREATE FUNCTION subtransaction_ctx_success() RETURNS void
AS $$
    spi_exec "INSERT INTO subtransaction_tbl VALUES(1)"
    subtransaction {
        spi_exec "INSERT INTO subtransaction_tbl VALUES(2)"
    }
$$ LANGUAGE pltcl;

BEGIN;
INSERT INTO subtransaction_tbl VALUES(0);
SELECT subtransaction_ctx_success();
COMMIT;
SELECT * FROM subtransaction_tbl;
TRUNCATE subtransaction_tbl;

-- Test subtransaction rollback

CREATE FUNCTION subtransaction_ctx_test(what_error text = NULL) RETURNS void
AS $$
    spi_exec "INSERT INTO subtransaction_tbl VALUES (1)"
    subtransaction {
        spi_exec "INSERT INTO subtransaction_tbl VALUES (2)"
        if {$1 == "SPI"} {
            spi_exec "INSERT INTO subtransaction_tbl VALUES ('oops')"
        } elseif { $1 == "Tcl"} {
            elog ERROR "Tcl error"
        }
    }
$$ LANGUAGE pltcl;

SELECT pltcl_wrapper('SELECT subtransaction_ctx_test()');
SELECT * FROM subtransaction_tbl;
TRUNCATE subtransaction_tbl;

SELECT pltcl_wrapper('SELECT subtransaction_ctx_test(''SPI'')');
SELECT * FROM subtransaction_tbl;
TRUNCATE subtransaction_tbl;

SELECT pltcl_wrapper('SELECT subtransaction_ctx_test(''Tcl'')');
SELECT * FROM subtransaction_tbl;
TRUNCATE subtransaction_tbl;

-- Nested subtransactions

CREATE FUNCTION subtransaction_nested_test(swallow boolean = 'f') RETURNS text
AS $$
spi_exec "INSERT INTO subtransaction_tbl VALUES (1)"
subtransaction {
    spi_exec "INSERT INTO subtransaction_tbl VALUES (2)"
    if [catch {
        subtransaction {
            spi_exec "INSERT INTO subtransaction_tbl VALUES (3)"
            spi_exec "error"
        }
    } errormsg] {
        if {$1 != "t"} {
            error $errormsg $::errorInfo $::errorCode
        }
        elog NOTICE "Swallowed $errormsg"
    }
}
return "ok"
$$ LANGUAGE pltcl;

SELECT pltcl_wrapper('SELECT subtransaction_nested_test()');
SELECT * FROM subtransaction_tbl;
TRUNCATE subtransaction_tbl;

SELECT pltcl_wrapper('SELECT subtransaction_nested_test(''t'')');
SELECT * FROM subtransaction_tbl;
TRUNCATE subtransaction_tbl;

-- A value read in a subtransaction that trained a TOAST dictionary and
-- then rolled back must still read back afterwards, although the rollback
-- deletes the dictionary row.  It does because a dictionary compresses
-- nothing in the transaction that trained it, so the value was stored
-- with plain zstd, which the function reports too.
SELECT NOT (enumvals @> '{zstd}') AS skip_zstd FROM pg_settings
  WHERE name = 'default_toast_compression' \gset
\if :skip_zstd
\else
CREATE TABLE subxact_dict (id int, f text COMPRESSION zstd_dict);
INSERT INTO subxact_dict
  SELECT g, repeat('{"id": ' || g || ', "status": "active"} ', 80)
  FROM generate_series(1, 300) g;
CREATE FUNCTION subxact_dict_rollback() RETURNS text AS $$
set v ""
set cm ""
catch {
    subtransaction {
        spi_exec "SELECT pg_train_toast_dictionary('subxact_dict', 'f', 4096)"
        spi_exec "UPDATE subxact_dict SET f = f || '' WHERE id = 6"
        spi_exec "SELECT f AS v, pg_column_compression(f) AS cm FROM subxact_dict WHERE id = 6"
        elog ERROR "roll back"
    }
}
spi_exec "SELECT repeat('{\"id\": 6, \"status\": \"active\"} ', 80) AS want"
return "[expr {$v eq $want}] $cm"
$$ LANGUAGE pltcl;
SELECT subxact_dict_rollback();
SELECT count(*) FROM pg_toast_dictionary
  WHERE tdrelid = 'subxact_dict'::regclass;
DROP TABLE subxact_dict;
\endif
