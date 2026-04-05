--
-- DMLs on test table
--

SET pg_stat_statements.track_utility = FALSE;

CREATE TEMP TABLE pgss_dml_tab (a int, b char(20));

INSERT INTO pgss_dml_tab VALUES(generate_series(1, 10), 'aaa');
UPDATE pgss_dml_tab SET b = 'bbb' WHERE a > 7;
DELETE FROM pgss_dml_tab WHERE a > 9;

-- explicit transaction
BEGIN;
UPDATE pgss_dml_tab SET b = '111' WHERE a = 1 ;
COMMIT;

BEGIN \;
UPDATE pgss_dml_tab SET b = '222' WHERE a = 2 \;
COMMIT ;

UPDATE pgss_dml_tab SET b = '333' WHERE a = 3 \;
UPDATE pgss_dml_tab SET b = '444' WHERE a = 4 ;

BEGIN \;
UPDATE pgss_dml_tab SET b = '555' WHERE a = 5 \;
UPDATE pgss_dml_tab SET b = '666' WHERE a = 6 \;
COMMIT ;

-- many INSERT values
INSERT INTO pgss_dml_tab (a, b) VALUES (1, 'a'), (2, 'b'), (3, 'c');

-- SELECT with constants
SELECT * FROM pgss_dml_tab WHERE a > 5 ORDER BY a ;

SELECT *
  FROM pgss_dml_tab
  WHERE a > 9
  ORDER BY a ;

-- these two need to be done on a different table
-- SELECT without constants
SELECT * FROM pgss_dml_tab ORDER BY a;

-- SELECT with IN clause
SELECT * FROM pgss_dml_tab WHERE a IN (1, 2, 3, 4, 5);

SELECT calls, rows, query FROM pg_stat_statements ORDER BY query COLLATE "C";
SELECT pg_stat_statements_reset() IS NOT NULL AS t;

-- MERGE
MERGE INTO pgss_dml_tab USING pgss_dml_tab st ON (st.a = pgss_dml_tab.a AND st.a >= 4)
 WHEN MATCHED THEN UPDATE SET b = st.b || st.a::text;
MERGE INTO pgss_dml_tab USING pgss_dml_tab st ON (st.a = pgss_dml_tab.a AND st.a >= 4)
 WHEN MATCHED THEN UPDATE SET b = pgss_dml_tab.b || st.a::text;
MERGE INTO pgss_dml_tab USING pgss_dml_tab st ON (st.a = pgss_dml_tab.a AND st.a >= 4)
 WHEN MATCHED AND length(st.b) > 1 THEN UPDATE SET b = pgss_dml_tab.b || st.a::text;
MERGE INTO pgss_dml_tab USING pgss_dml_tab st ON (st.a = pgss_dml_tab.a)
 WHEN NOT MATCHED THEN INSERT (a, b) VALUES (0, NULL);
MERGE INTO pgss_dml_tab USING pgss_dml_tab st ON (st.a = pgss_dml_tab.a)
 WHEN NOT MATCHED THEN INSERT VALUES (0, NULL);	-- same as above
MERGE INTO pgss_dml_tab USING pgss_dml_tab st ON (st.a = pgss_dml_tab.a)
 WHEN NOT MATCHED THEN INSERT (b, a) VALUES (NULL, 0);
MERGE INTO pgss_dml_tab USING pgss_dml_tab st ON (st.a = pgss_dml_tab.a)
 WHEN NOT MATCHED THEN INSERT (a) VALUES (0);
MERGE INTO pgss_dml_tab USING pgss_dml_tab st ON (st.a = pgss_dml_tab.a AND st.a >= 4)
 WHEN MATCHED THEN DELETE;
MERGE INTO pgss_dml_tab USING pgss_dml_tab st ON (st.a = pgss_dml_tab.a AND st.a >= 4)
 WHEN MATCHED THEN DO NOTHING;
MERGE INTO pgss_dml_tab USING pgss_dml_tab st ON (st.a = pgss_dml_tab.a AND st.a >= 4)
 WHEN NOT MATCHED THEN DO NOTHING;

DROP TABLE pgss_dml_tab;

SELECT calls, rows, query FROM pg_stat_statements ORDER BY query COLLATE "C";

-- check that [temp] table relation extensions are tracked as writes
CREATE TABLE pgss_extend_tab (a int, b text);
CREATE TEMP TABLE pgss_extend_temp_tab (a int, b text);
SELECT pg_stat_statements_reset() IS NOT NULL AS t;
INSERT INTO pgss_extend_tab (a, b) SELECT generate_series(1, 1000), 'something';
INSERT INTO pgss_extend_temp_tab (a, b) SELECT generate_series(1, 1000), 'something';
WITH sizes AS (
  SELECT
    pg_relation_size('pgss_extend_tab') / current_setting('block_size')::int8 AS rel_size,
    pg_relation_size('pgss_extend_temp_tab') / current_setting('block_size')::int8 AS temp_rel_size
)
SELECT
    SUM(local_blks_written) >= (SELECT temp_rel_size FROM sizes) AS temp_written_ok,
    SUM(local_blks_dirtied) >= (SELECT temp_rel_size FROM sizes) AS temp_dirtied_ok,
    SUM(shared_blks_written) >= (SELECT rel_size FROM sizes) AS written_ok,
    SUM(shared_blks_dirtied) >= (SELECT rel_size FROM sizes) AS dirtied_ok
FROM pg_stat_statements;

SELECT pg_stat_statements_reset() IS NOT NULL AS t;

-- Buffer usage of an AFTER trigger should be counted towards the statement
-- that fired it.  AFTER triggers run once the plan has finished executing, so
-- this usage is not part of any plan node.  The trigger scans a multi-page
-- temporary table, so the statement must show at least one local block access
-- per page of it.
CREATE TEMP TABLE pgss_trig_tab (a int);
CREATE TEMP TABLE pgss_trig_work_tab (a int);
INSERT INTO pgss_trig_work_tab SELECT generate_series(1, 10000);
CREATE FUNCTION pgss_trig_func() RETURNS trigger AS $$
BEGIN
    PERFORM count(*) FROM pgss_trig_work_tab;
    RETURN NULL;
END;
$$ LANGUAGE plpgsql;
CREATE TRIGGER pgss_trig AFTER INSERT ON pgss_trig_tab
    FOR EACH ROW EXECUTE FUNCTION pgss_trig_func();
SELECT pg_stat_statements_reset() IS NOT NULL AS t;

INSERT INTO pgss_trig_tab VALUES (1);

SELECT query, calls,
  local_blks_hit + local_blks_read >=
    pg_relation_size('pgss_trig_work_tab') / current_setting('block_size')::int
    AS has_trigger_block_accesses
  FROM pg_stat_statements
  WHERE query LIKE 'INSERT INTO pgss_trig_tab%'
  ORDER BY query COLLATE "C";

-- Buffer usage of a cursor's query should be counted towards the statement
-- that fetched from the cursor, also when the cursor's query is tracked
-- itself (track = all), and different statements fetch from the same cursor.
-- Each of the two statements moves through half of the table's rows, so each
-- must show between a quarter and three quarters of its pages, and both
-- together at least all of them.  (Bounds rather than exact counts, as the
-- scan need not stop at exactly half of the pages; they still catch usage
-- that is lost or attributed to the wrong statement.)
SET pg_stat_statements.track = 'all';
CREATE FUNCTION pgss_cursor_open_half() RETURNS void AS $$
DECLARE
    cur refcursor := 'pgss_split_cursor';
BEGIN
    OPEN cur NO SCROLL FOR SELECT * FROM pgss_trig_work_tab;
    MOVE FORWARD 5000 IN cur;
END;
$$ LANGUAGE plpgsql;
CREATE FUNCTION pgss_cursor_move_rest() RETURNS void AS $$
DECLARE
    cur refcursor := 'pgss_split_cursor';
BEGIN
    MOVE FORWARD ALL IN cur;
    CLOSE cur;
END;
$$ LANGUAGE plpgsql;
SELECT pg_stat_statements_reset() IS NOT NULL AS t;

BEGIN;
SELECT pgss_cursor_open_half();
SELECT pgss_cursor_move_rest();
COMMIT;

SELECT query, calls,
  local_blks_hit + local_blks_read BETWEEN pages / 4 AND pages * 3 / 4
    AS has_half_block_accesses
  FROM pg_stat_statements,
    (SELECT pg_relation_size('pgss_trig_work_tab') /
       current_setting('block_size')::int AS pages) s
  WHERE query LIKE 'SELECT pgss_cursor_%'
  ORDER BY query COLLATE "C";
SELECT sum(local_blks_hit + local_blks_read) >=
    pg_relation_size('pgss_trig_work_tab') / current_setting('block_size')::int
    AS has_all_block_accesses
  FROM pg_stat_statements
  WHERE query LIKE 'SELECT pgss_cursor_%';
DROP FUNCTION pgss_cursor_open_half;
DROP FUNCTION pgss_cursor_move_rest;

-- Likewise when the cursor's query fails after an earlier fetch has
-- completed, and the error is caught.  The first fetch moves through half of
-- the table, the second one through the rest before it fails at the last row.
-- The statement must show clearly more than half of the table's pages (none
-- lost) and clearly less than one and a half times them (none counted twice).
CREATE FUNCTION pgss_cursor_fail_func() RETURNS void AS $$
DECLARE
    cur CURSOR FOR SELECT a, 1 / (a - 10000) FROM pgss_trig_work_tab;
BEGIN
    OPEN cur;
    MOVE FORWARD 5000 IN cur;
    BEGIN
        MOVE FORWARD ALL IN cur;
    EXCEPTION WHEN division_by_zero THEN
        NULL;
    END;
END;
$$ LANGUAGE plpgsql;
SELECT pg_stat_statements_reset() IS NOT NULL AS t;

SELECT pgss_cursor_fail_func();

SELECT query, calls,
  local_blks_hit + local_blks_read BETWEEN pages * 3 / 4 AND pages * 5 / 4
    AS has_cursor_block_accesses
  FROM pg_stat_statements,
    (SELECT pg_relation_size('pgss_trig_work_tab') /
       current_setting('block_size')::int AS pages) s
  WHERE query LIKE 'SELECT pgss_cursor_fail_func%'
  ORDER BY query COLLATE "C";
RESET pg_stat_statements.track;
DROP FUNCTION pgss_cursor_fail_func;

DROP TABLE pgss_trig_tab;
DROP TABLE pgss_trig_work_tab;
DROP FUNCTION pgss_trig_func;
SELECT pg_stat_statements_reset() IS NOT NULL AS t;
