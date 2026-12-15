-- JSON_TRANSFORM

-- Basic actions on a jsonb document
SELECT JSON_TRANSFORM('{"a": 1, "b": 2}'::jsonb, REMOVE '$.a');
SELECT JSON_TRANSFORM('{"a": 1}'::jsonb, INSERT '$.b' = '2');
SELECT JSON_TRANSFORM('{"a": 1}'::jsonb, REPLACE '$.a' = '9');
SELECT JSON_TRANSFORM('{"a": 1}'::jsonb, RENAME '$.a' = 'z');

-- INSERT of an existing key raises an error by default (ERROR ON EXISTING);
-- IGNORE ON EXISTING keeps the existing member unchanged
SELECT JSON_TRANSFORM('{"a": 1}'::jsonb, INSERT '$.a' = '2');
SELECT JSON_TRANSFORM('{"a": 1}'::jsonb, INSERT '$.a' = '2' IGNORE ON EXISTING);

-- INSERT does not create missing parent objects; nothing is inserted
SELECT JSON_TRANSFORM('{"a": 1}'::jsonb, INSERT '$.x.y' = '2');
SELECT JSON_TRANSFORM('{"a": {}}'::jsonb, INSERT '$.a.y' = '2');

-- REPLACE/RENAME/REMOVE of a missing key: default IGNORE ON MISSING
SELECT JSON_TRANSFORM('{"a": 1}'::jsonb, REPLACE '$.b' = '2');
SELECT JSON_TRANSFORM('{"a": 1}'::jsonb, REPLACE '$.b' = '2' ERROR ON MISSING);
SELECT JSON_TRANSFORM('{"a": 1}'::jsonb, REMOVE '$.b');
SELECT JSON_TRANSFORM('{"a": 1}'::jsonb, REMOVE '$.b' ERROR ON MISSING);
SELECT JSON_TRANSFORM('{"a": 1}'::jsonb, RENAME '$.b' = 'c');
SELECT JSON_TRANSFORM('{"a": 1}'::jsonb, RENAME '$.b' = 'c' ERROR ON MISSING);

-- RENAME onto a key that already exists in the same object is an error;
-- renaming a key to its own name is not, and keys of other objects do not
-- count
SELECT JSON_TRANSFORM('{"a": 1, "b": 2}'::jsonb, RENAME '$.a' = 'b');
SELECT JSON_TRANSFORM('{"a": 1, "b": 2}'::jsonb, RENAME '$.a' = 'a');
SELECT JSON_TRANSFORM('{"o": {"a": 1}, "b": 2}'::jsonb, RENAME '$.o.a' = 'b');

-- Wildcard member accessor '.*' applies the action to every member
SELECT JSON_TRANSFORM('{"a": 1, "b": 2}'::jsonb, REPLACE '$.*' = '0');
SELECT JSON_TRANSFORM('{"a": 1, "b": 2}'::jsonb, REMOVE '$.*');
-- ... also in the middle of a path, where non-objects are skipped (lax)
SELECT JSON_TRANSFORM('{"p": {"x": 1, "y": 2}, "q": {"x": 3}, "r": 5}'::jsonb,
                      REPLACE '$.*.x' = '0');
-- ... and a wildcard that matches nothing is a missing target
SELECT JSON_TRANSFORM('{}'::jsonb, REPLACE '$.*' = '0');
SELECT JSON_TRANSFORM('{}'::jsonb, REPLACE '$.*' = '0' ERROR ON MISSING);
SELECT JSON_TRANSFORM('{}'::jsonb, REMOVE '$.*' ERROR ON MISSING);

-- Nested member accessors
SELECT JSON_TRANSFORM('{"a": {"b": {"c": 1}}}'::jsonb, REPLACE '$.a.b.c' = '2');

-- lax mode (the default) unwraps arrays; strict mode errors on them
SELECT JSON_TRANSFORM('{"arr": [{"a": 1}, {"a": 2}]}'::jsonb, REPLACE 'lax $.arr.a' = '9');
SELECT JSON_TRANSFORM('{"arr": [{"a": 1}]}'::jsonb, REPLACE '$.arr.a' = '9');
SELECT JSON_TRANSFORM('{"arr": [{"a": 1}]}'::jsonb, REPLACE 'strict $.arr.a' = '9');
-- lax unwraps one array level only, and skips scalars, like jsonb_path_query()
SELECT JSON_TRANSFORM('{"arr": [[{"a": 1}], 7, {"a": 2}]}'::jsonb, REPLACE '$.arr.a' = '9');
SELECT jsonb_path_query('{"arr": [[{"a": 1}], 7, {"a": 2}]}', 'lax $.arr.a');
-- strict: a member accessor applied to a scalar or an array is an error
SELECT JSON_TRANSFORM('{"a": 1}'::jsonb, REPLACE 'strict $.a.b' = '9');
SELECT JSON_TRANSFORM('{"a": [1]}'::jsonb, REPLACE 'strict $.a.*' = '9');
-- top-level array and top-level scalar documents
SELECT JSON_TRANSFORM('[{"a": 1}, {"b": 2}]'::jsonb, REMOVE '$.a');
SELECT JSON_TRANSFORM('5'::jsonb, REMOVE '$.a');
SELECT JSON_TRANSFORM('5'::jsonb, REMOVE '$.a' ERROR ON MISSING);

-- "= PATH <jsonpath>" source: the value is pulled from the input document
SELECT JSON_TRANSFORM('{"a": 1, "b": 42}'::jsonb, REPLACE '$.a' = PATH '$.b');
SELECT JSON_TRANSFORM('{"a": 1, "b": {"c": [1, 2, 3]}}'::jsonb, INSERT '$.d' = PATH '$.b.c');

-- PASSING variables are visible to a PATH source
SELECT JSON_TRANSFORM('{"a": 1, "b": 42}'::jsonb, REPLACE '$.a' = PATH '$x' PASSING 99 AS x);
SELECT JSON_TRANSFORM('{"a": 1}'::jsonb, REPLACE '$.a' = PATH '$x' PASSING '"hi"'::jsonb AS x);
SELECT JSON_TRANSFORM('{"a": 1}'::jsonb, REPLACE '$.a' = PATH '$x' PASSING 'hello' AS x);
SELECT JSON_TRANSFORM('{"a": 1}'::jsonb, INSERT '$.b' = PATH '$x' PASSING 7 AS x);
SELECT JSON_TRANSFORM('{"a": 1}'::jsonb, REPLACE '$.a' = PATH '$x + 1' PASSING 41 AS x);
SELECT JSON_TRANSFORM('{"a": 1}'::jsonb, REPLACE '$.a' = PATH '$y' PASSING 1 AS x, 2 AS y);
-- PASSING is accepted, but has no effect, without a PATH source
SELECT JSON_TRANSFORM('{"a": 1}'::jsonb, REPLACE '$.a' = '5' PASSING 99 AS x);
SELECT JSON_TRANSFORM('{"a": 1}'::jsonb, REMOVE '$.a' PASSING 99 AS x);

-- Unbound variable in a PATH source is an error
SELECT JSON_TRANSFORM('{"a": 1}'::jsonb, REPLACE '$.a' = PATH '$y');

-- PATH source cardinality routing, per SQL spec: 0 items -> ON EMPTY,
-- >1 items or a structural error -> ON ERROR.
-- Default is NULL ON EMPTY, ERROR ON ERROR.
SELECT JSON_TRANSFORM('{"a": 1}'::jsonb, REPLACE '$.a' = PATH '$.nope');
SELECT JSON_TRANSFORM('{"a": 1}'::jsonb, REPLACE '$.a' = PATH '$.nope' ERROR ON EMPTY);
SELECT JSON_TRANSFORM('{"a": 1}'::jsonb, REPLACE '$.a' = PATH '$.nope' IGNORE ON EMPTY);
SELECT JSON_TRANSFORM('{"a": 1, "arr": [10, 20]}'::jsonb, REPLACE '$.a' = PATH '$.arr[*]');
SELECT JSON_TRANSFORM('{"a": 1, "arr": [10, 20]}'::jsonb, REPLACE '$.a' = PATH '$.arr[*]' NULL ON ERROR);
SELECT JSON_TRANSFORM('{"a": 1, "arr": [10, 20]}'::jsonb, REPLACE '$.a' = PATH '$.arr[*]' IGNORE ON ERROR);
-- a single item that is itself an array is fine
SELECT JSON_TRANSFORM('{"a": 1, "arr": [10, 20]}'::jsonb, REPLACE '$.a' = PATH '$.arr');
SELECT JSON_TRANSFORM('{"a": 1}'::jsonb, REPLACE '$.a' = PATH 'strict $.nope');
SELECT JSON_TRANSFORM('{"a": 1}'::jsonb, REPLACE '$.a' = PATH 'strict $.nope' NULL ON ERROR);

-- ON EMPTY vs ON ERROR are independent knobs (cross test)
SELECT JSON_TRANSFORM('{"a": 1}'::jsonb, REPLACE '$.a' = PATH '$.nope' IGNORE ON EMPTY ERROR ON ERROR);
SELECT JSON_TRANSFORM('{"a": 1, "arr": [10, 20]}'::jsonb, REPLACE '$.a' = PATH '$.arr[*]' ERROR ON EMPTY IGNORE ON ERROR);

-- ON NULL for a literal (non-PATH) source
SELECT JSON_TRANSFORM('{"a": 1}'::jsonb, REPLACE '$.a' = NULL);
SELECT JSON_TRANSFORM('{"a": 1}'::jsonb, REPLACE '$.a' = NULL NULL ON NULL);
SELECT JSON_TRANSFORM('{"a": 1}'::jsonb, REPLACE '$.a' = NULL ERROR ON NULL);
SELECT JSON_TRANSFORM('{"a": 1}'::jsonb, REPLACE '$.a' = NULL IGNORE ON NULL);
SELECT JSON_TRANSFORM('{"a": 1, "b": 2}'::jsonb, REPLACE '$.a' = NULL REMOVE ON NULL);

-- Behavior clauses that do not apply to the action are rejected
SELECT JSON_TRANSFORM('{"a": 1}'::jsonb, REPLACE '$.a' = '2' IGNORE ON EXISTING);
SELECT JSON_TRANSFORM('{"a": 1}'::jsonb, INSERT '$.b' = '2' IGNORE ON MISSING);
SELECT JSON_TRANSFORM('{"a": 1}'::jsonb, INSERT '$.a' = '2' NULL ON EXISTING);
SELECT JSON_TRANSFORM('{"a": 1}'::jsonb, INSERT '$.b' = NULL REMOVE ON NULL);
SELECT JSON_TRANSFORM('{"a": 1}'::jsonb, REPLACE '$.b' = '2' NULL ON MISSING);
SELECT JSON_TRANSFORM('{"a": 1}'::jsonb, REMOVE '$.a' NULL ON NULL);
SELECT JSON_TRANSFORM('{"a": 1}'::jsonb, REMOVE '$.a' ERROR ON EMPTY);
SELECT JSON_TRANSFORM('{"a": 1}'::jsonb, REPLACE '$.a' = PATH '$.b' REMOVE ON EMPTY);
-- ON EMPTY / ON ERROR are accepted with a non-PATH source, but only the
-- PATH source rules ever consult them
SELECT JSON_TRANSFORM('{"a": 1}'::jsonb, REPLACE '$.a' = '2' IGNORE ON ERROR);

-- The SQLSTATEs required by the SQL standard
\set VERBOSITY sqlstate
SELECT JSON_TRANSFORM('{"a": 1}'::jsonb, INSERT '$.a' = '2');
SELECT JSON_TRANSFORM('{"a": 1}'::jsonb, REPLACE '$.a' = NULL ERROR ON NULL);
SELECT JSON_TRANSFORM('{"a": 1}'::jsonb, REMOVE '$.b' ERROR ON MISSING);
SELECT JSON_TRANSFORM('{"a": 1, "b": 2}'::jsonb, RENAME '$.a' = 'b');
SELECT JSON_TRANSFORM('{"a": 1}'::jsonb, REPLACE '$.a' = PATH '$.nope' ERROR ON EMPTY);
SELECT JSON_TRANSFORM('{"a": 1, "arr": [10, 20]}'::jsonb, REPLACE '$.a' = PATH '$.arr[*]');
SELECT JSON_TRANSFORM('{"a": 1}'::jsonb, REPLACE '$.a' = PATH 'strict $.nope');
\set VERBOSITY default

-- Target-path validation: must start with $, only member/wildcard accessors
SELECT JSON_TRANSFORM('{"a": 1}'::jsonb, REMOVE 'lax @.a');
SELECT JSON_TRANSFORM('{"a": [1, 2]}'::jsonb, REMOVE '$.a[0]');
SELECT JSON_TRANSFORM('{"a": 1}'::jsonb, REMOVE '$.a ? (@ == 1)');
SELECT JSON_TRANSFORM('{"a": 1}'::jsonb, REMOVE '$.a.type()');
SELECT JSON_TRANSFORM('{"a": 1}'::jsonb, REMOVE '$');
-- A variable cannot be referenced in the target path, not even as its start
SELECT JSON_TRANSFORM('{"a": 1}'::jsonb, REMOVE '$.a ? (@ == $x)' PASSING 1 AS x);
SELECT JSON_TRANSFORM('{"a": 1}'::jsonb, REMOVE '$x.a' PASSING '{"a": 1}'::jsonb AS x);
-- The target path must be a jsonpath
SELECT JSON_TRANSFORM('{"a": 1}'::jsonb, REMOVE 42);
-- Deep paths (more steps than the initial step array holds)
SELECT JSON_TRANSFORM('{"a":{"b":{"c":{"d":{"e":{"f":{"g":{"h":{"i":{"j":1}}}}}}}}}}'::jsonb,
                      REPLACE '$.a.b.c.d.e.f.g.h.i.j' = '2');
-- The last accessor of INSERT/RENAME may not be a wildcard
SELECT JSON_TRANSFORM('{"a": 1}'::jsonb, INSERT '$.*' = '1');
SELECT JSON_TRANSFORM('{"a": 1}'::jsonb, RENAME '$.*' = 'z');

-- NULL input document returns NULL
SELECT JSON_TRANSFORM(NULL::jsonb, REMOVE '$.a');

-- Unquoted (text) input is accepted and treated as JSON
SELECT JSON_TRANSFORM('{"a": 1}', REPLACE '$.a' = '2');

-- Non-constant arguments: column references and sub-selects as the value
-- (a sub-select used to crash), and a column as the target path.  These are
-- not folded at plan time, so they also run the executor (and JIT) path.
CREATE TABLE jt_tab (id int, j jsonb, v jsonb, p jsonpath);
INSERT INTO jt_tab VALUES
  (1, '{"a": 1, "b": 2}', '"x"', '$.a'),
  (2, '{"a": {"c": 3}}', NULL, '$.a.c'),
  (3, NULL, '1', '$.b');
SELECT id, JSON_TRANSFORM(j, REPLACE '$.a' = v) FROM jt_tab ORDER BY id;
SELECT id, JSON_TRANSFORM(j, REPLACE '$.a' = (SELECT v)) FROM jt_tab ORDER BY id;
SELECT JSON_TRANSFORM('{"a": 1}'::jsonb, REPLACE '$.a' = (SELECT '[1, 2]'::jsonb));
SELECT id, JSON_TRANSFORM(j, REPLACE p = '0') FROM jt_tab ORDER BY id;
SELECT id, JSON_TRANSFORM(j, REPLACE '$.a' = PATH '$x' PASSING id AS x) FROM jt_tab ORDER BY id;
SELECT id, JSON_TRANSFORM(j, INSERT '$.b' = v IGNORE ON EXISTING) FROM jt_tab ORDER BY id;

-- A function call followed by IGNORE ON ... is read as the start of IGNORE
-- NULLS (one token of lookahead cannot tell them apart), so it must be
-- parenthesized
SELECT JSON_TRANSFORM('{"a": 1}'::jsonb, INSERT '$.b' = to_jsonb(1) IGNORE ON EXISTING);
SELECT JSON_TRANSFORM('{"a": 1}'::jsonb, INSERT '$.b' = (to_jsonb(1)) IGNORE ON EXISTING);

-- Deparse: EXPLAIN VERBOSE and stored views must round-trip.  Clauses equal
-- to their default are not printed.
EXPLAIN (VERBOSE, COSTS OFF)
SELECT JSON_TRANSFORM('{"a": 1}'::jsonb, REMOVE '$.a');
EXPLAIN (VERBOSE, COSTS OFF)
SELECT JSON_TRANSFORM(j, REPLACE '$.a' = v ERROR ON MISSING) FROM jt_tab;
-- jt_view is left in place so that pg_upgrade's dump/restore test exercises it
CREATE VIEW jt_view AS
SELECT id,
       JSON_TRANSFORM(j, REPLACE '$.a' = PATH '$x' ERROR ON ERROR PASSING 5 AS x) AS r1,
       JSON_TRANSFORM(j, REPLACE '$.a' = PATH '$.b' IGNORE ON EMPTY NULL ON ERROR) AS r2,
       JSON_TRANSFORM(j, INSERT '$.n' = (to_jsonb(id)) IGNORE ON EXISTING) AS r3,
       JSON_TRANSFORM(j, REMOVE p ERROR ON MISSING) AS r4,
       JSON_TRANSFORM(j, RENAME '$.a' = 'z') AS r5,
       JSON_TRANSFORM(j, REPLACE '$.a' = v REMOVE ON NULL) AS r6,
       JSON_TRANSFORM(j, REPLACE '$.b' = '"k"') AS r7
FROM jt_tab;
SELECT pg_get_viewdef('jt_view', true);
-- the deparsed text must be accepted by the parser again
DO $$
BEGIN
  EXECUTE 'CREATE VIEW jt_view2 AS ' || pg_get_viewdef('jt_view');
END
$$;
SELECT pg_get_viewdef('jt_view') = pg_get_viewdef('jt_view2') AS same;
DROP VIEW jt_view2;
SELECT * FROM jt_view ORDER BY id;

-- JSON_TRANSFORM is immutable, so it may be used in a functional index;
-- jt_idx is left in place for the dump/restore test as well
CREATE INDEX jt_idx ON jt_tab ((JSON_TRANSFORM(j, REMOVE '$.a')));
CREATE INDEX jt_idx2 ON jt_tab ((JSON_TRANSFORM(j, REPLACE '$.a' = PATH '$.b')));
INSERT INTO jt_tab VALUES (4, '{"a": 1, "b": 2}', NULL, '$.b');
DROP INDEX jt_idx2;
-- ... but not if any part of it is not: the target path, the value, or a
-- mutable PATH source
CREATE INDEX ON jt_tab ((JSON_TRANSFORM(j, REMOVE (CASE WHEN random() > 2 THEN '$.x' ELSE '$.a' END)::jsonpath)));
CREATE INDEX ON jt_tab ((JSON_TRANSFORM(j, REPLACE '$.a' = to_jsonb(random()))));
CREATE INDEX ON jt_tab ((JSON_TRANSFORM(j, REPLACE '$.a' = PATH '$.b.datetime("HH:MI TZH") < $.b.datetime("HH:MI")')));

-- jt_idx3, with a non-default clause, is also left in place
CREATE INDEX jt_idx3 ON jt_tab ((JSON_TRANSFORM(j, INSERT '$.n' = '1' IGNORE ON EXISTING)));
SELECT pg_get_indexdef('jt_idx3'::regclass);

-- An invalid constant target path is rejected when an index, view, or
-- generated column is defined, even on an empty table where nothing gets
-- evaluated; otherwise every later INSERT would fail
CREATE TABLE jt_empty (j jsonb, p jsonpath);
CREATE INDEX ON jt_empty ((JSON_TRANSFORM(j, REMOVE '$x.a' PASSING 1 AS x)));
CREATE INDEX ON jt_empty ((JSON_TRANSFORM(j, REMOVE '$[0]')));
CREATE INDEX ON jt_empty ((JSON_TRANSFORM(j, REMOVE '$.a ? (@ > 1)')));
CREATE INDEX ON jt_empty ((JSON_TRANSFORM(j, REMOVE '$.**')));
CREATE INDEX ON jt_empty ((JSON_TRANSFORM(j, REMOVE '$')));
CREATE INDEX ON jt_empty ((JSON_TRANSFORM(j, INSERT '$.*' = '1')));
CREATE INDEX ON jt_empty ((JSON_TRANSFORM(j, RENAME '$.*' = 'z')));
CREATE VIEW jt_bad_view AS SELECT JSON_TRANSFORM(j, REMOVE '$[0]') FROM jt_empty;
ALTER TABLE jt_empty ADD COLUMN g jsonb
  GENERATED ALWAYS AS (JSON_TRANSFORM(j, REMOVE '$[0]')) STORED;
-- ... also when the path only becomes a constant during planning
CREATE INDEX ON jt_empty ((JSON_TRANSFORM(j, REMOVE '$[0]'::text)));
ALTER TABLE jt_empty ADD COLUMN g jsonb
  GENERATED ALWAYS AS (JSON_TRANSFORM(j, REMOVE '$[0]'::text)) STORED;
-- ... and when a NULL input means the executor would never look at it
SELECT JSON_TRANSFORM(NULL::jsonb, REMOVE '$[0]');
-- a valid path folded during planning is fine
CREATE INDEX ON jt_empty ((JSON_TRANSFORM(j, REMOVE '$.a'::text)));
INSERT INTO jt_empty VALUES ('{"a": 1, "b": 2}');
-- a non-constant target path makes the expression mutable, and can only be
-- checked at run time
CREATE INDEX ON jt_empty ((JSON_TRANSFORM(j, REMOVE p)));
SELECT JSON_TRANSFORM('{"a": 1}', REMOVE p) FROM (VALUES ('$[0]'::jsonpath)) v(p);
-- mutable through a PASSING argument: a volatile value, or a timestamptz
-- compared with a datetime of unknown type (time zone dependent, as for
-- JSON_QUERY); an immutable PASSING argument is fine
CREATE INDEX ON jt_empty ((JSON_TRANSFORM(j, INSERT '$.r' = PATH '$.a + $x' PASSING random() AS x)));
CREATE INDEX ON jt_empty ((JSON_TRANSFORM(j, INSERT '$.r' = PATH '$.d.datetime() < $x'
  PASSING '2020-01-01 00:00'::timestamptz AS x)));
CREATE INDEX ON jt_empty ((JSON_TRANSFORM(j, INSERT '$.r' = PATH '$.a + $x' PASSING 1 AS x)));
-- a data-dependent error is still raised while building the index
CREATE INDEX ON jt_empty ((JSON_TRANSFORM(j, INSERT '$.b' = '0')));
CREATE INDEX ON jt_empty ((JSON_TRANSFORM(j, INSERT '$.b' = '0' IGNORE ON EXISTING)));
-- the planner matches the index however the query orders its clauses or
-- spells out a default, but not with a different behavior
CREATE INDEX jt_empty_ins ON jt_empty ((JSON_TRANSFORM(j, INSERT '$.n' = '1' IGNORE ON EXISTING)));
SET enable_seqscan = off;
EXPLAIN (COSTS OFF)
SELECT j FROM jt_empty
WHERE JSON_TRANSFORM(j, INSERT '$.n' = '1' IGNORE ON EXISTING NULL ON NULL) = '{"a": 1, "b": 2, "n": 1}';
SELECT j FROM jt_empty
WHERE JSON_TRANSFORM(j, INSERT '$.n' = '1' IGNORE ON EXISTING NULL ON NULL) = '{"a": 1, "b": 2, "n": 1}';
EXPLAIN (COSTS OFF)
SELECT j FROM jt_empty
WHERE JSON_TRANSFORM(j, INSERT '$.n' = '1') = '{"a": 1, "b": 2, "n": 1}';
RESET enable_seqscan;
DROP TABLE jt_empty;

-- Unlike the target path, the PATH source must be a string literal
SELECT JSON_TRANSFORM(j, REPLACE '$.a' = PATH p) FROM jt_tab;

-- Behavior clauses: each may appear at most once, in the standard's order
SELECT JSON_TRANSFORM('{}', INSERT '$.x' = '1' ERROR ON EXISTING IGNORE ON EXISTING);
SELECT JSON_TRANSFORM('{}', REMOVE '$.x' IGNORE ON MISSING ERROR ON MISSING);
SELECT JSON_TRANSFORM('{}', INSERT '$.x' = '1' NULL ON NULL IGNORE ON EXISTING);
SELECT JSON_TRANSFORM('{}', REPLACE '$.x' = '1' IGNORE ON NULL ERROR ON MISSING);
SELECT JSON_TRANSFORM('{}', REPLACE '$.x' = PATH '$.y' NULL ON ERROR NULL ON EMPTY);
-- clauses may be skipped
SELECT JSON_TRANSFORM('{"x": 1}', REPLACE '$.x' = PATH '$.y' ERROR ON MISSING IGNORE ON EMPTY);
-- a clause that is invalid for the action is reported as such
SELECT JSON_TRANSFORM('{"a": 1}', REMOVE '$.a' ERROR ON MISSING IGNORE ON NULL);

-- The target path is evaluated first, and its errors are raised whatever
-- the behavior clauses say.  In strict mode, that includes an accessor
-- naming a missing key (the last one too) or applied to a non-object.
SELECT JSON_TRANSFORM('{"a": 1}', REPLACE 'strict $.a.b' = NULL IGNORE ON NULL);
SELECT JSON_TRANSFORM('{"a": 1}', REPLACE 'strict $.a.b' = '2');
SELECT JSON_TRANSFORM('{}', REPLACE 'strict $.x' = '1' IGNORE ON MISSING);
SELECT JSON_TRANSFORM('{}', REMOVE 'strict $.x');
SELECT JSON_TRANSFORM('{"a": 1}', RENAME 'strict $.b' = 'c');
SELECT JSON_TRANSFORM('3', REMOVE 'strict $.x');
SELECT JSON_TRANSFORM('[1]', REMOVE 'strict $.x');
SELECT JSON_TRANSFORM('{"a": {"b": 1}, "c": 2}', REMOVE 'strict $.*.b');
SELECT JSON_TRANSFORM('{}', INSERT 'strict $.parent.x' = '1');
SELECT JSON_TRANSFORM('{"parent": {}}', INSERT 'strict $.parent.x' = '1');
SELECT JSON_TRANSFORM('{"parent": {"x": 0}}', INSERT 'strict $.parent.x' = '1' IGNORE ON EXISTING);
SELECT JSON_TRANSFORM('{"a": {"b": 1}}', REPLACE 'strict $.a.b' = '2');

-- ON EXISTING and ON MISSING are applied before the value is examined
SELECT JSON_TRANSFORM('{}', REPLACE '$.nope' = NULL ERROR ON NULL);
SELECT JSON_TRANSFORM('{}', REPLACE '$.nope' = PATH '$.zz' ERROR ON EMPTY);
SELECT JSON_TRANSFORM('{}', REPLACE '$.nope' = PATH 'strict $.zz');
SELECT JSON_TRANSFORM('{}', REPLACE '$.nope' = NULL ERROR ON MISSING IGNORE ON NULL);
SELECT JSON_TRANSFORM('{"a": 1}', INSERT '$.a' = NULL IGNORE ON NULL);
SELECT JSON_TRANSFORM('{"a": 1}', INSERT '$.a' = PATH '$.zz' IGNORE ON EMPTY);
-- INSERT without an object to insert into leaves the document unchanged,
-- without examining the value
SELECT JSON_TRANSFORM('{}', INSERT '$.b.c' = NULL ERROR ON NULL);
SELECT JSON_TRANSFORM('{"b": 1}', INSERT '$.b.c' = PATH '$.zz' ERROR ON EMPTY);
SELECT JSON_TRANSFORM('"s"', INSERT '$.b' = PATH 'strict $.zz');
-- with one, the value is examined
SELECT JSON_TRANSFORM('{"b": {}}', INSERT '$.b.c' = NULL ERROR ON NULL);
SELECT JSON_TRANSFORM('{"b": {}}', INSERT '$.b.c' = PATH 'strict $.zz' IGNORE ON ERROR);
-- IGNORE ON EXISTING leaves the whole document unchanged if any target exists
SELECT JSON_TRANSFORM('{"a": {"x": 1}, "b": {}}', INSERT '$.*.x' = '2' IGNORE ON EXISTING);
SELECT JSON_TRANSFORM('{"a": {}, "b": {}}', INSERT '$.*.x' = '2');
-- INSERT's parent path does not unwrap an array it ends at
SELECT jsonb_path_query('{"a": [{}, {}]}', '$.a');
SELECT JSON_TRANSFORM('{"a": [{}, {}]}', INSERT '$.a.x' = '1');
SELECT JSON_TRANSFORM('{"a": [{"b": {}}]}', INSERT '$.a.b.x' = '1');

-- Deparsing: the result must parse back into the same expression.  jt_rt_v
-- and jt_rt_idx are left in place for pg_upgrade's dump/restore test.
CREATE TABLE jt_rt (j jsonb, s text, b bytea);
CREATE VIEW jt_rt_v AS SELECT
  JSON_TRANSFORM(j, INSERT '$.x' = s FORMAT JSON IGNORE ON EXISTING) AS c1,
  JSON_TRANSFORM(j, REPLACE '$.x' = upper(s) FORMAT JSON ERROR ON MISSING) AS c2,
  JSON_TRANSFORM(j, INSERT '$.x' = b FORMAT JSON ENCODING UTF8) AS c3,
  JSON_TRANSFORM(j, INSERT '$.x' = '[1]' FORMAT JSON) AS c4,
  JSON_TRANSFORM(j, INSERT '$.x' = '1' IGNORE ON ERROR) AS c5,
  JSON_TRANSFORM(j, REPLACE '$.x' = s NULL ON EMPTY IGNORE ON ERROR) AS c6,
  JSON_TRANSFORM(j, INSERT '$.x' = PATH '$.y' IGNORE ON EXISTING IGNORE ON EMPTY NULL ON ERROR) AS c7,
  JSON_TRANSFORM(j, REPLACE '$.x' = NULL REMOVE ON NULL) AS c8
FROM jt_rt;
SELECT pg_get_viewdef('jt_rt_v'::regclass);
DO $$
BEGIN
  EXECUTE 'CREATE VIEW jt_rt_v2 AS ' || pg_get_viewdef('jt_rt_v'::regclass);
END $$;
SELECT
  (SELECT regexp_replace(ev_action::text, ':location -?\d+', '', 'g')
     FROM pg_rewrite WHERE ev_class = 'jt_rt_v'::regclass) =
  (SELECT regexp_replace(ev_action::text, ':location -?\d+', '', 'g')
     FROM pg_rewrite WHERE ev_class = 'jt_rt_v2'::regclass) AS same_tree;
DROP VIEW jt_rt_v2;
CREATE INDEX jt_rt_idx ON jt_rt ((JSON_TRANSFORM(j, INSERT '$.x' = '1' IGNORE ON ERROR)));
SELECT pg_get_indexdef('jt_rt_idx'::regclass);
DO $$
BEGIN
  EXECUTE replace(pg_get_indexdef('jt_rt_idx'::regclass), 'jt_rt_idx', 'jt_rt_idx2');
END $$;
SELECT
  (SELECT regexp_replace(indexprs::text, ':location -?\d+', '', 'g')
     FROM pg_index WHERE indexrelid = 'jt_rt_idx'::regclass) =
  (SELECT regexp_replace(indexprs::text, ':location -?\d+', '', 'g')
     FROM pg_index WHERE indexrelid = 'jt_rt_idx2'::regclass) AS same_tree;
DROP INDEX jt_rt_idx2;
