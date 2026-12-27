SET extra_float_digits = 0;
SET lc_monetary TO "C";

-- CAST DEFAULT ON CONVERSION ERROR
VALUES (CAST('error' AS integer ERROR ON CONVERSION ERROR)); -- error

-- The DEFAULT expression can contain aggreagte/window function or subquery
SELECT CAST('a' as int DEFAULT sum(1) ON CONVERSION ERROR);
SELECT CAST('a' as int DEFAULT sum(1) over() ON CONVERSION ERROR);
SELECT CAST('a' as int DEFAULT (SELECT NULL) ON CONVERSION ERROR);
SELECT CAST('a' as int DEFAULT (SELECT 1 where false) ON CONVERSION ERROR);

-- The DEFAULT expression cannot contain set expression
SELECT CAST('a' as int DEFAULT generate_series(1, 1) ON CONVERSION ERROR);

-- error. the explicit collations of the source and the DEFAULT conflict
SELECT pg_collation_for(
    CAST((a || 'x' COLLATE "POSIX") AS text
    DEFAULT 'b' COLLATE "C" ON CONVERSION ERROR ))
FROM (VALUES ('a'::text)) t(a);

-- error. the explicit collations of the source and the DEFAULT conflict
SELECT pg_collation_for(
  CAST(ARRAY[a COLLATE "POSIX"] AS text[]
  DEFAULT ARRAY['b' COLLATE "C"] ON CONVERSION ERROR)
) FROM (VALUES ('a'::text)) t(a);

VALUES (CAST('error' AS text DEFAULT '1' COLLATE "C" ON CONVERSION ERROR));

-- an explicit COLLATE on the source or the DEFAULT gives the result's collation
SELECT pg_collation_for(CAST(a COLLATE "C" AS text DEFAULT 'b' ON CONVERSION ERROR))
FROM (VALUES ('a'::text)) t(a);
SELECT pg_collation_for(CAST(a AS text DEFAULT 'b' COLLATE "C" ON CONVERSION ERROR))
FROM (VALUES ('a'::text)) t(a);
SELECT pg_collation_for(CAST(concat(a COLLATE "C") AS varchar DEFAULT 'b' ON CONVERSION ERROR))
FROM (VALUES ('a'::text)) t(a);

-- an implicit collation of the source is not used
SELECT pg_collation_for(CAST(a AS text DEFAULT 'b' ON CONVERSION ERROR))
FROM (VALUES ('a' COLLATE "C")) t(a);

-- error. the DEFAULT's implicit collation must be the target type's
SELECT CAST(a AS text DEFAULT b ON CONVERSION ERROR)
FROM (VALUES ('a', 'b' COLLATE "C")) t(a, b);
SELECT CAST('a' as int DEFAULT 'b' ON CONVERSION ERROR);
SELECT CAST(1 AS int DEFAULT 70000::int2::int4 ON CONVERSION ERROR);
SELECT CAST('70000' AS int2 DEFAULT -1 ON CONVERSION ERROR);
SELECT CAST(B'01' AS date DEFAULT NULL ON CONVERSION ERROR);
SELECT CAST(BIT'01' AS date DEFAULT NULL ON CONVERSION ERROR);
SELECT CAST(TRUE AS date DEFAULT NULL ON CONVERSION ERROR);
SELECT CAST(1.1 AS date DEFAULT NULL ON CONVERSION ERROR);
SELECT CAST(1 AS date DEFAULT NULL ON CONVERSION ERROR);
SELECT CAST(1111 AS "char" DEFAULT 'A' ON CONVERSION ERROR);
SELECT CAST('def'::text AS integer DEFAULT NULL ON CONVERSION ERROR);
SELECT CAST('2'::jsonb AS text DEFAULT 'fallback' ON CONVERSION ERROR);
SELECT CAST('1' COLLATE "C" || 'h' AS text DEFAULT 'fallback' ON CONVERSION ERROR);
SELECT CAST(concat('1' collate "C", 'h') AS int DEFAULT NULL ON CONVERSION ERROR);
SELECT CAST(65536 AS int2 DEFAULT NULL ON CONVERSION ERROR);
SELECT CAST(int8(65536) AS int2 DEFAULT NULL ON CONVERSION ERROR);
SELECT CAST(12.111 as numeric(10,1) DEFAULT NULL ON CONVERSION ERROR) as to_numeric_scale;
SELECT CAST('\x01'::bytea as uuid DEFAULT NULL ON CONVERSION ERROR);
SELECT CAST(CAST('{2020-01-01}'::text[] AS date[]) AS int[] DEFAULT '{7}' ON CONVERSION ERROR);
SELECT (CAST('error' AS int2vector DEFAULT '1 3' ON CONVERSION ERROR));
SELECT (CAST('error' AS int2vector[] DEFAULT '{1 3}' ON CONVERSION ERROR));
SELECT CAST ('b' AS integer
            DEFAULT CAST('c' AS INTEGER DEFAULT 0 ON CONVERSION ERROR)
            ON CONVERSION ERROR);

-- Expression: '(1,1)'::point cannot cast to int, so fallback to DEFAULT
-- expression directly
SELECT a, b, CAST(ARRAY[a, '(1,1)'::point, (10/b)::text] AS int[]
                  DEFAULT '{}' ON CONVERSION ERROR)
FROM (VALUES ('1', 0)) t(a, b);

SELECT a, b, CAST(ARRAY[a, '(1,1)'::point, (10/b)::text] AS int[]
                  DEFAULT '{}' ON CONVERSION ERROR)
FROM (VALUES ('y', 1), ('1', 0)) t(a, b);

-- Unknown type will coerce to any other type at parse time
SELECT CAST(ARRAY['x', (1/(g-g))::text] AS date[] DEFAULT NULL ON CONVERSION ERROR)
FROM generate_series(1,1) g;
-- Error. text to date is not immutable, 'x'::text fails only at run time
SELECT CAST(ARRAY['x'::text, (1/(g-g))::text] AS date[] DEFAULT NULL ON CONVERSION ERROR)
FROM generate_series(1,1) g;
-- text to integer is immutable, so constant folding will apply to 'x'::text
SELECT CAST(ARRAY['x'::text, (1/(g-g))::text] AS int[] DEFAULT NULL ON CONVERSION ERROR)
FROM generate_series(1,1) g;

-- source expression contain subquery
SELECT CAST((SELECT b FROM generate_series(1, 1), (VALUES('H')) s(b))
            AS int2vector[] DEFAULT '{1 3}'  ON CONVERSION ERROR);
SELECT CAST((SELECT ARRAY((SELECT b FROM generate_series(1, 2) g, (VALUES('H')) s(b))))
            AS INT[]
            DEFAULT NULL ON CONVERSION ERROR);

CREATE FUNCTION ret_int8() RETURNS BIGINT AS $$ BEGIN RETURN 2147483648; END; $$ LANGUAGE plpgsql IMMUTABLE;
SELECT CAST('a' as int DEFAULT ret_int8() ON CONVERSION ERROR); -- error
SELECT CAST('a' as date DEFAULT ret_int8() ON CONVERSION ERROR); -- error

-- Test JIT: run the same cast with JIT forced on, then interpreted
SET jit_above_cost = 0;
SELECT CAST(a AS int2 DEFAULT NULL ON CONVERSION ERROR) FROM (VALUES (1), (65536)) t(a);
RESET jit_above_cost;
SELECT CAST(a AS int2 DEFAULT NULL ON CONVERSION ERROR) FROM (VALUES (1), (65536)) t(a);

CREATE TABLE tcast1(a int DEFAULT CAST('x' AS int DEFAULT a ON CONVERSION ERROR)); -- error
CREATE DOMAIN d_nota AS text CHECK (VALUE <> 'a');
CREATE TABLE tcast1(a text, b text[], c int, d int8, e int8[]);
ALTER TABLE tcast1 ADD COLUMN f int
  DEFAULT CAST('x' AS int DEFAULT a ON CONVERSION ERROR); -- error
INSERT INTO tcast1(a, b, d, e) values('a', '{a}', 2147483648, '{2147483648}');

-- domain constraints must not be checked once the conversion to the base type
-- has failed softly
CREATE DOMAIN dint AS int CHECK ((1 / coalesce(VALUE::int2, 0)) IS NOT NULL);
CREATE DOMAIN dintnn AS int NOT NULL CHECK ((1 / coalesce(VALUE::int2, 0)) IS NOT NULL);
SELECT CAST(nullif(concat('a'), 'a') AS dintnn DEFAULT 2 ON CONVERSION ERROR);
SELECT CAST(ARRAY[concat('a')] AS dint[] DEFAULT '{2}' ON CONVERSION ERROR);
SELECT CAST(concat('{a}')::text[] AS dint[] DEFAULT '{2}' ON CONVERSION ERROR);
SELECT CAST(65536 AS dint DEFAULT 2 ON CONVERSION ERROR);
SELECT CAST(65536 AS dintnn DEFAULT 2 ON CONVERSION ERROR);
SELECT CAST(65536 AS dintnn DEFAULT NULL ON CONVERSION ERROR); -- error
SELECT CAST(concat('a') AS dint DEFAULT 2 ON CONVERSION ERROR);
SELECT CAST(concat('0') AS dint DEFAULT 2 ON CONVERSION ERROR); -- error

-- errors raised softly inside the CHECK expression also return the DEFAULT
CREATE DOMAIN d_mul AS numeric CHECK ((VALUE * 1e131071::numeric) > 0);
SELECT CAST(10::numeric AS d_mul DEFAULT 1 ON CONVERSION ERROR);

-- Only the conversion itself is evaluated in an error-safe manner.  The source
-- expression is evaluated normally, so errors raised inside it are not caught.

-- none of the following should be accepted
SELECT CAST (CAST(a AS int) AS text DEFAULT NULL ON CONVERSION ERROR) FROM tcast1;
SELECT CAST (CAST(a AS d_nota) AS text DEFAULT NULL ON CONVERSION ERROR) FROM tcast1;
SELECT CAST (CAST(b AS d_nota[]) AS text[] DEFAULT NULL ON CONVERSION ERROR) FROM tcast1;
SELECT CAST (CAST(b AS int[]) AS text[] DEFAULT NULL ON CONVERSION ERROR) FROM tcast1;
SELECT CAST (CAST(d AS int) AS text DEFAULT NULL ON CONVERSION ERROR) FROM tcast1;
SELECT CAST(ARRAY[a::int, concat('x')] AS int[] DEFAULT '{0}' ON CONVERSION ERROR) FROM tcast1;
SELECT CAST(ARRAY['x', a::int] AS text[] DEFAULT NULL ON CONVERSION ERROR) FROM tcast1;
SELECT CAST(ARRAY[a::int] AS text[] DEFAULT NULL ON CONVERSION ERROR) FROM tcast1;
SELECT CAST(ARRAY['x', a::int] AS text DEFAULT '{0}' ON CONVERSION ERROR) FROM tcast1;
SELECT CAST(ARRAY['x', a::int] AS date DEFAULT NULL ON CONVERSION ERROR) FROM tcast1;
SELECT CAST (CAST('{a}'::text[] AS int[]) AS text[] DEFAULT NULL ON CONVERSION ERROR) FROM tcast1;
SELECT CAST(ARRAY[['1', '2'], ['three'::int, 'a']] AS int[] DEFAULT '{21,22}' ON CONVERSION ERROR);
SELECT CAST('70000'::int2 AS int2 DEFAULT -1 ON CONVERSION ERROR);
SELECT CAST(1 + '70000'::int2::int4 AS int DEFAULT -1 ON CONVERSION ERROR);
SELECT CAST('\x01'::bytea::uuid AS text DEFAULT 'x1' ON CONVERSION ERROR);
SELECT CAST(ARRAY[int4pl(1, 'x')] AS int[] DEFAULT NULL ON CONVERSION ERROR);
SELECT CAST(ARRAY[1 + 'x'] AS int[] DEFAULT NULL ON CONVERSION ERROR);
-- none of the above should be accepted

-- Test ARRAY constructor and target type is ARRAY type
SELECT CAST(ARRAY[e] as int[] DEFAULT NULL ON CONVERSION ERROR) FROM tcast1;

-- all of the following should be accepted. For an ARRAY[] argument, each
-- element is converted to the target element type
SELECT CAST(ARRAY['x', a::int] AS int[] DEFAULT NULL ON CONVERSION ERROR) FROM tcast1;
SELECT CAST(ARRAY[1,2] || 3 AS boolean DEFAULT false ON CONVERSION ERROR);
SELECT CAST(ARRAY[] AS int[] DEFAULT NULL ON CONVERSION ERROR);
SELECT CAST(ARRAY[['abc'],[456]] AS int[] DEFAULT NULL ON CONVERSION ERROR);
SELECT CAST(ARRAY[1, 'x'] AS point[] DEFAULT NULL ON CONVERSION ERROR);
SELECT CAST(ARRAY[11.12] AS date[] DEFAULT NULL ON CONVERSION ERROR);
SELECT CAST(ARRAY[11111111111111111] AS int[] DEFAULT NULL ON CONVERSION ERROR);
SELECT CAST(ARRAY['a'::text] AS int[] DEFAULT NULL ON CONVERSION ERROR);
SELECT CAST(ARRAY[['1'], ['three'],['a']] AS int[] DEFAULT '{1,2}' ON CONVERSION ERROR);
SELECT CAST(ARRAY[['1', '2'], ['three', 'a']] AS int[] DEFAULT '{21,22}' ON CONVERSION ERROR);
SELECT CAST(e as int4[] DEFAULT NULL ON CONVERSION ERROR) FROM tcast1;
SELECT CAST('{123,abc,def}' AS int[] DEFAULT '{-789}' ON CONVERSION ERROR);
SELECT CAST('{234,def,567}'::text[] AS integer[] DEFAULT '{-1011}' ON CONVERSION ERROR);
-- all of the above should be accepted

-- test with user-defined type, domain, ARRAY over domain, domain over ARRAY
CREATE DOMAIN d_int42 as int check (value = 42) NOT NULL;
CREATE DOMAIN d_int42arr as d_int42[];
CREATE DOMAIN d_int42arr1 as d_int42arr;
CREATE DOMAIN d_int8 as int8 check (value > 0);
CREATE DOMAIN d_int8arr as d_int8[];
CREATE DOMAIN d_char3_not_null as char(3) NOT NULL;
CREATE DOMAIN d_varchar as varchar(3) NOT NULL;
CREATE DOMAIN d_int_arr as int[] check (value = '{41, 43}') NOT NULL;
CREATE TYPE comp_domain_with_typmod AS (a d_char3_not_null, b int);
CREATE TYPE comp2 AS (a d_varchar);
CREATE DOMAIN d_numeric as numeric(4,4);

SELECT CAST(1.0::float4 AS d_numeric DEFAULT NULL ON CONVERSION ERROR);
SELECT CAST('{1.0}' AS numeric(4,1)[] DEFAULT NULL ON CONVERSION ERROR);
SELECT CAST('{0.1, 1.0}' AS d_numeric[] DEFAULT NULL ON CONVERSION ERROR);

SELECT CAST(11 AS d_int42 DEFAULT 41 ON CONVERSION ERROR); -- error
SELECT CAST(NULL AS d_int42 DEFAULT NULL ON CONVERSION ERROR); -- error
SELECT CAST(11 AS d_int42 DEFAULT 42 ON CONVERSION ERROR);
SELECT CAST(NULL AS d_int42 DEFAULT 42 ON CONVERSION ERROR);

SELECT CAST(ARRAY[42]::d_int42arr1 AS d_int8 DEFAULT '1' ON CONVERSION ERROR);
SELECT CAST(ARRAY[42]::d_int42arr1 AS d_int8[] DEFAULT '{1}' ON CONVERSION ERROR);
SELECT CAST(ARRAY[42]::d_int42arr1 AS d_int8arr DEFAULT '{1}' ON CONVERSION ERROR);
SELECT CAST(ARRAY[42]::d_int42arr1 AS d_int8arr[] DEFAULT NULL ON CONVERSION ERROR);

SELECT CAST(ARRAY[42,41] AS d_int42[] DEFAULT '{42, 42}' ON CONVERSION ERROR);
SELECT CAST(ARRAY[42,41] AS d_int_arr DEFAULT '{41, 43}' ON CONVERSION ERROR);
-- error. ARRAY[42, 41]::d_int42arr1 is the source expression, so it is not
-- evaluated in an error-safe manner
SELECT CAST(ARRAY[42, 41]::d_int42arr1 AS d_int8arr
        DEFAULT '{1,2,3}' ON CONVERSION ERROR);
SELECT CAST(ARRAY[42, 41] AS d_int8arr DEFAULT '{1,2,3}' ON CONVERSION ERROR);
SELECT CAST(ARRAY[42, 41] AS d_int42arr1 DEFAULT '{42, 42}' ON CONVERSION ERROR);
SELECT CAST(CAST(ARRAY[CAST(ARRAY[42, 42] AS d_int42arr)] AS d_int42arr1[])
            AS d_int8arr[]
            DEFAULT NULL ON CONVERSION ERROR);

SELECT CAST('(NULL)' AS comp2 DEFAULT '(1232)' ON CONVERSION ERROR); -- error
SELECT CAST('(NULL)' AS comp2 DEFAULT '(123)' ON CONVERSION ERROR);
SELECT CAST('(,42)' AS comp_domain_with_typmod DEFAULT NULL ON CONVERSION ERROR);
SELECT CAST('(NULL,42)' AS comp_domain_with_typmod DEFAULT '(1,2)' ON CONVERSION ERROR);
SELECT CAST(A AS comp_domain_with_typmod DEFAULT '(1,2)' ON CONVERSION ERROR)
FROM (VALUES('(NULL,42)'::text), ('(,42)')) sub(a);
SELECT CAST('(NULL,42)' AS comp_domain_with_typmod DEFAULT '(1234,2)' ON CONVERSION ERROR); -- error
SELECT CAST(ROW(NULL,42) AS comp_domain_with_typmod DEFAULT NULL ON CONVERSION ERROR); -- error

-- safe cast with geometry data type
SELECT CAST('(1,2)'::point AS box DEFAULT NULL ON CONVERSION ERROR);
SELECT CAST('[(NaN,1),(NaN,infinity)]'::lseg AS point DEFAULT NULL ON CONVERSION ERROR);
SELECT CAST('[(1e+300,Infinity),(1e+300,Infinity)]'::lseg AS point DEFAULT NULL ON CONVERSION ERROR);
SELECT CAST('[(1,2),(3,4)]'::path as polygon DEFAULT NULL ON CONVERSION ERROR);
SELECT CAST('(NaN,1.0,NaN,infinity)'::box AS point DEFAULT NULL ON CONVERSION ERROR);
SELECT CAST('(2.0,2.0,0.0,0.0)'::box AS lseg DEFAULT NULL ON CONVERSION ERROR);
SELECT CAST('(2.0,2.0,0.0,0.0)'::box AS polygon DEFAULT NULL ON CONVERSION ERROR);
SELECT CAST('(2.0,2.0,0.0,0.0)'::box AS path DEFAULT NULL ON CONVERSION ERROR);
SELECT CAST('(2.0,infinity,NaN,infinity)'::box AS circle DEFAULT NULL ON CONVERSION ERROR);
SELECT CAST('(NaN,0.0),(2.0,4.0),(0.0,infinity)'::polygon AS point DEFAULT NULL ON CONVERSION ERROR);
SELECT CAST('(2.0,0.0),(2.0,4.0),(0.0,0.0)'::polygon AS path DEFAULT NULL ON CONVERSION ERROR);
SELECT CAST('(2.0,0.0),(2.0,4.0),(0.0,0.0)'::polygon AS box DEFAULT NULL ON CONVERSION ERROR);
SELECT CAST('(NaN,infinity),(2.0,4.0),(0.0,infinity)'::polygon AS circle DEFAULT NULL ON CONVERSION ERROR);
SELECT CAST('<(5,1),3>'::circle AS point DEFAULT NULL ON CONVERSION ERROR);
SELECT CAST('<(3,5),0>'::circle as box DEFAULT NULL ON CONVERSION ERROR);
SELECT CAST('<(3,5),0>'::circle as polygon DEFAULT NULL ON CONVERSION ERROR);

-- safe cast with money data type
-- cast from money to other type is not error safe
SELECT CAST('123456789012345678'::numeric AS MONEY DEFAULT NULL ON CONVERSION ERROR);
SELECT CAST('123456789012345678'::int8 AS MONEY DEFAULT NULL ON CONVERSION ERROR);
SELECT CAST('2147483647'::int4 AS MONEY DEFAULT NULL ON CONVERSION ERROR);
SELECT CAST('-2147483648'::int4 AS MONEY DEFAULT NULL ON CONVERSION ERROR);
SELECT CAST('-0'::int4 AS MONEY DEFAULT NULL ON CONVERSION ERROR);
SELECT CAST(NULL::money AS numeric DEFAULT NULL ON CONVERSION ERROR);
SELECT CAST(NULL::money[] AS numeric[] DEFAULT NULL ON CONVERSION ERROR);

-- safe cast from boolean type to other data types
SELECT CAST(true AS numeric DEFAULT NULL ON CONVERSION ERROR);
SELECT CAST(false AS int DEFAULT NULL ON CONVERSION ERROR);
SELECT CAST(false AS text DEFAULT NULL ON CONVERSION ERROR);

-- safe cast from bytea type to other data types
SELECT CAST ('\x112233445566778899'::bytea AS int8 DEFAULT 19 ON CONVERSION ERROR);
SELECT CAST('\x123456789A'::bytea AS int4 DEFAULT 20 ON CONVERSION ERROR);
SELECT CAST('\x123456'::bytea AS int2 DEFAULT 21 ON CONVERSION ERROR);
SELECT CAST('\x1234567890abcdef'::bytea AS uuid DEFAULT NULL ON CONVERSION ERROR);

-- safe cast from uuid type to other data types
SELECT CAST('5b35380a-7143-4912-9b55-f322699c6770'::uuid AS bytea DEFAULT NULL ON CONVERSION ERROR);

-- safe cast related to network address data type
SELECT CAST('192.168.1.x' as inet DEFAULT NULL ON CONVERSION ERROR);
SELECT CAST('192.168.1.2/30' as cidr DEFAULT NULL ON CONVERSION ERROR);
SELECT CAST('22:00:5c:08:55:08:01:02'::macaddr8 as macaddr DEFAULT NULL ON CONVERSION ERROR);

-- safe cast from bit type to other data types
SELECT CAST('111111111100001'::bit(100) AS INT DEFAULT 22 ON CONVERSION ERROR);
SELECT CAST ('111111111100001'::bit(100) AS INT8 DEFAULT 23 ON CONVERSION ERROR);

-- safe cast related to oid data type
SELECT CAST(12345678901::bigint AS oid DEFAULT NULL ON CONVERSION ERROR);
SELECT CAST(12345678901::bigint AS regproc DEFAULT NULL ON CONVERSION ERROR);
SELECT CAST(12345678901::bigint AS regprocedure DEFAULT NULL ON CONVERSION ERROR);
SELECT CAST(12345678901::bigint AS regclass DEFAULT NULL ON CONVERSION ERROR);
SELECT CAST(1234567890::bigint AS oid DEFAULT NULL ON CONVERSION ERROR);
SELECT CAST(1234567890::bigint AS regrole DEFAULT NULL ON CONVERSION ERROR);
SELECT CAST(1234567890::bigint AS regnamespace DEFAULT NULL ON CONVERSION ERROR);
SELECT CAST(1234567890::bigint AS regdatabase DEFAULT NULL ON CONVERSION ERROR);

-- safe cast from text type to other data types
SELECT CAST('pg_temp_1.foo'::text AS regclass DEFAULT NULL ON CONVERSION ERROR);
SELECT CAST('a.b.c.d'::text as regclass DEFAULT NULL ON CONVERSION ERROR);
CREATE TABLE test_safecast0(col0 text, col1 jsonb);
INSERT INTO test_safecast0 VALUES ('<value>one</value', '"test"');

SELECT col0 as text,
       CAST(col0 AS regclass DEFAULT NULL ON CONVERSION ERROR) as to_regclass,
       CAST(col0 AS regclass DEFAULT NULL ON CONVERSION ERROR) IS NULL as expect_true,
       CAST(col0 AS "char"  DEFAULT NULL ON CONVERSION ERROR) as to_char,
       CAST(col0 AS name DEFAULT NULL ON CONVERSION ERROR) as to_name
FROM test_safecast0;

-- safe type cast for jsonb data type
SELECT col1 as jsonb,
       CAST(col1 AS integer DEFAULT NULL ON CONVERSION ERROR) as to_integer,
       CAST(col1 AS numeric DEFAULT NULL ON CONVERSION ERROR) as to_numeric,
       CAST(col1 AS bigint DEFAULT NULL ON CONVERSION ERROR) as to_int8,
       CAST(col1 AS float4 DEFAULT NULL ON CONVERSION ERROR) as to_float4,
       CAST(col1 AS float8 DEFAULT NULL ON CONVERSION ERROR) as to_float8,
       CAST(col1 AS boolean DEFAULT NULL ON CONVERSION ERROR) as to_bool,
       CAST(col1 AS smallint DEFAULT NULL ON CONVERSION ERROR) as to_smallint
FROM test_safecast0;

-- test CAST DEFAULT expression mutability
CREATE INDEX cast_error_idx ON test_safecast0((CAST(col1 as int DEFAULT random(min=>1, max=>1) ON CONVERSION ERROR))); -- error
CREATE INDEX cast_error_idx ON test_safecast0((CAST(col1 as xid DEFAULT NULL ON CONVERSION ERROR))); -- error
CREATE INDEX cast_error_idx ON test_safecast0((CAST(col1 as int DEFAULT NULL ON CONVERSION ERROR))); -- ok
CREATE INDEX cast_error_idx ON test_safecast0((CAST(col1 as int DEFAULT (SELECT NULL) ON CONVERSION ERROR))); -- error
SELECT pg_get_indexdef('cast_error_idx'::regclass);

-- safe cast betweeen range data types
SELECT CAST('[1,2]'::int4range AS int4multirange DEFAULT NULL ON CONVERSION ERROR);
SELECT CAST('[1,2]'::int8range AS int8multirange DEFAULT NULL ON CONVERSION ERROR);
SELECT CAST('[1,2]'::numrange  AS nummultirange DEFAULT NULL ON CONVERSION ERROR);
SELECT CAST('[-infinity,infinity]'::daterange AS datemultirange DEFAULT NULL ON CONVERSION ERROR);
SELECT CAST('[-infinity,infinity]'::tsrange AS tsmultirange DEFAULT NULL ON CONVERSION ERROR);
SELECT CAST('[-infinity,infinity]'::tstzrange AS tstzmultirange DEFAULT NULL ON CONVERSION ERROR);

-- safe cast betweeen numeric data types
CREATE TABLE test_safecast1(
  col1 float4, col2 float8, col3 numeric, col4 numeric[],
  col5 int2 default 32767,
  col6 int4 default 32768,
  col7 int8 default 4294967296);
INSERT INTO test_safecast1 VALUES('11.1234', '11.1234', '9223372036854775808', '{11.1234}'::numeric[]);
INSERT INTO test_safecast1 VALUES('inf', 'inf', 'inf', '{11.1234, 12, inf, NaN}'::numeric[]);
INSERT INTO test_safecast1 VALUES('-inf', '-inf', '-inf', '{11.1234, 12, -inf, NaN}'::numeric[]);
INSERT INTO test_safecast1 VALUES('NaN', 'NaN', 'NaN', '{11.1234, 12, -inf, NaN}'::numeric[]);

SELECT col5 as int2,
       CAST(col5 AS int2 DEFAULT NULL ON CONVERSION ERROR) as to_int2,
       CAST(col5 AS int4 DEFAULT NULL ON CONVERSION ERROR) as to_int4,
       CAST(col5 AS oid DEFAULT NULL ON CONVERSION ERROR) as to_oid,
       CAST(col5 as int8 DEFAULT NULL ON CONVERSION ERROR) as to_int8,
       CAST(col5 as float4 DEFAULT NULL ON CONVERSION ERROR) as to_float4,
       CAST(col5 as float8 DEFAULT NULL ON CONVERSION ERROR) as to_float8,
       CAST(col5 as numeric DEFAULT NULL ON CONVERSION ERROR) as to_numeric,
       CAST(col5 as numeric(10,1) DEFAULT NULL ON CONVERSION ERROR) as to_numeric_scale
FROM test_safecast1;

SELECT col6 as int4,
       CAST(col6 AS int2 DEFAULT NULL ON CONVERSION ERROR) as to_int2,
       CAST(col6 AS int4 DEFAULT NULL ON CONVERSION ERROR) as to_int4,
       CAST(col6 AS oid DEFAULT NULL ON CONVERSION ERROR) as to_oid,
       CAST(col6 as int8 DEFAULT NULL ON CONVERSION ERROR) as to_int8,
       CAST(col6 as float4 DEFAULT NULL ON CONVERSION ERROR) as to_float4,
       CAST(col6 as float8 DEFAULT NULL ON CONVERSION ERROR) as to_float8,
       CAST(col6 as numeric DEFAULT NULL ON CONVERSION ERROR) as to_numeric,
       CAST(col6 as numeric(10,1) DEFAULT NULL ON CONVERSION ERROR) as to_numeric_scale
FROM test_safecast1;

SELECT col7 as int8,
       CAST(col7 AS int2 DEFAULT NULL ON CONVERSION ERROR) as to_int2,
       CAST(col7 AS int4 DEFAULT NULL ON CONVERSION ERROR) as to_int4,
       CAST(col7 AS oid DEFAULT NULL ON CONVERSION ERROR) as to_oid,
       CAST(col7 as int8 DEFAULT NULL ON CONVERSION ERROR) as to_int8,
       CAST(col7 as float4 DEFAULT NULL ON CONVERSION ERROR) as to_float4,
       CAST(col7 as float8 DEFAULT NULL ON CONVERSION ERROR) as to_float8,
       CAST(col7 as numeric DEFAULT NULL ON CONVERSION ERROR) as to_numeric,
       CAST(col7 as numeric(10,1) DEFAULT NULL ON CONVERSION ERROR) as to_numeric_scale
FROM test_safecast1;

SELECT col3 as numeric,
       CAST(col3 AS int2 DEFAULT NULL ON CONVERSION ERROR) as to_int2,
       CAST(col3 AS int4 DEFAULT NULL ON CONVERSION ERROR) as to_int4,
       CAST(col3 AS oid DEFAULT NULL ON CONVERSION ERROR) as to_oid,
       CAST(col3 as int8 DEFAULT NULL ON CONVERSION ERROR) as to_int8,
       CAST(col3 as float4 DEFAULT NULL ON CONVERSION ERROR) as to_float4,
       CAST(col3 as float8 DEFAULT NULL ON CONVERSION ERROR) as to_float8,
       CAST(col3 as numeric DEFAULT NULL ON CONVERSION ERROR) as to_numeric,
       CAST(col3 as numeric(10,1) DEFAULT NULL ON CONVERSION ERROR) as to_numeric_scale
FROM test_safecast1;

SELECT col4 as num_arr,
       CAST(col4 AS int2[] DEFAULT NULL ON CONVERSION ERROR) as int2arr,
       CAST(col4 AS int4[] DEFAULT NULL ON CONVERSION ERROR) as int4arr,
       CAST(col4 as int8[] DEFAULT NULL ON CONVERSION ERROR) as int8arr,
       CAST(col4 as float4[] DEFAULT NULL ON CONVERSION ERROR) as f4arr,
       CAST(col4 as float8[] DEFAULT NULL ON CONVERSION ERROR) as f8arr,
       CAST(col4 as numeric(10,1)[] DEFAULT NULL ON CONVERSION ERROR) as numarr
FROM test_safecast1;

SELECT col1 as float4,
       CAST(col1 AS int2 DEFAULT NULL ON CONVERSION ERROR) as to_int2,
       CAST(col1 AS int4 DEFAULT NULL ON CONVERSION ERROR) as to_int4,
       CAST(col1 AS oid DEFAULT NULL ON CONVERSION ERROR) as to_oid,
       CAST(col1 as int8 DEFAULT NULL ON CONVERSION ERROR) as to_int8,
       CAST(col1 as float4 DEFAULT NULL ON CONVERSION ERROR) as to_float4,
       CAST(col1 as float8 DEFAULT NULL ON CONVERSION ERROR) as to_float8,
       CAST(col1 as numeric DEFAULT NULL ON CONVERSION ERROR) as to_numeric,
       CAST(col1 as numeric(10,1) DEFAULT NULL ON CONVERSION ERROR) as to_numeric_scale
FROM test_safecast1;

SELECT col2 as float8,
       CAST(col2 AS int2 DEFAULT NULL ON CONVERSION ERROR) as to_int2,
       CAST(col2 AS int4 DEFAULT NULL ON CONVERSION ERROR) as to_int4,
       CAST(col2 AS oid DEFAULT NULL ON CONVERSION ERROR) as to_oid,
       CAST(col2 as int8 DEFAULT NULL ON CONVERSION ERROR) as to_int8,
       CAST(col2 as float4 DEFAULT NULL ON CONVERSION ERROR) as to_float4,
       CAST(col2 as float8 DEFAULT NULL ON CONVERSION ERROR) as to_float8,
       CAST(col2 as numeric DEFAULT NULL ON CONVERSION ERROR) as to_numeric,
       CAST(col2 as numeric(10,1) DEFAULT NULL ON CONVERSION ERROR) as to_numeric_scale
FROM test_safecast1;

-- safe type cast for type date/timestamp/timestamptz/interval
CREATE TABLE test_safecast2(
  col0 date, col1 timestamp, col2 timestamptz,
  col3 interval, col4 time, col5 timetz);
INSERT INTO test_safecast2 VALUES
('-infinity', '-infinity', '-infinity', '-infinity',
  '2003-03-07 15:36:39 America/New_York', '2003-07-07 15:36:39 America/New_York'),
('-infinity', 'infinity', 'infinity', 'infinity', '11:59:59.99 PM', '11:59:59.99 PM PDT');

SELECT col0 as date,
       CAST(col0 AS timestamptz DEFAULT NULL ON CONVERSION ERROR) as to_timestamptz,
       CAST(col0 AS date DEFAULT NULL ON CONVERSION ERROR) as to_date,
       CAST(col0 AS time DEFAULT NULL ON CONVERSION ERROR) as to_times,
       CAST(col0 AS timetz DEFAULT NULL ON CONVERSION ERROR) as to_timetz,
       CAST(col0 AS timestamp(2) DEFAULT NULL ON CONVERSION ERROR) as to_timestamp_scale
FROM test_safecast2;

SELECT col1 as timestamp,
       CAST(col1 AS timestamptz DEFAULT NULL ON CONVERSION ERROR) as to_timestamptz,
       CAST(col1 AS date DEFAULT NULL ON CONVERSION ERROR) as to_date,
       CAST(col1 AS time DEFAULT NULL ON CONVERSION ERROR) as to_times,
       CAST(col1 AS timetz DEFAULT NULL ON CONVERSION ERROR) as to_timetz,
       CAST(col1 AS timestamp(2) DEFAULT NULL ON CONVERSION ERROR) as to_timestamp_scale
FROM test_safecast2;

SELECT col2 as timestamptz,
       CAST(col2 AS timestamptz DEFAULT NULL ON CONVERSION ERROR) as to_timestamptz,
       CAST(col2 AS date DEFAULT NULL ON CONVERSION ERROR) as to_date,
       CAST(col2 AS time DEFAULT NULL ON CONVERSION ERROR) as to_times,
       CAST(col2 AS timetz DEFAULT NULL ON CONVERSION ERROR) as to_timetz,
       CAST(col2 AS timestamp(2) DEFAULT NULL ON CONVERSION ERROR) as to_timestamp_scale
FROM test_safecast2;

SELECT col3 as interval,
       CAST(col3 AS timestamptz DEFAULT NULL ON CONVERSION ERROR) as to_timestamptz,
       CAST(col3 AS date DEFAULT NULL ON CONVERSION ERROR) as to_date,
       CAST(col3 AS time DEFAULT NULL ON CONVERSION ERROR) as to_times,
       CAST(col3 AS timetz DEFAULT NULL ON CONVERSION ERROR) as to_timetz,
       CAST(col3 AS timestamp(2) DEFAULT NULL ON CONVERSION ERROR) as to_timestamp_scale,
       CAST(col3 AS interval(2) DEFAULT NULL ON CONVERSION ERROR) as to_interval_scale
FROM test_safecast2;

SELECT col4 as time,
       CAST(col4 AS time(2) DEFAULT NULL ON CONVERSION ERROR) as to_times,
       CAST(col4 AS timetz DEFAULT NULL ON CONVERSION ERROR) IS NOT NULL as to_timetz,
       CAST(col4 AS interval(2) DEFAULT NULL ON CONVERSION ERROR) as to_interval,
       CAST(col4 AS interval(2) DEFAULT NULL ON CONVERSION ERROR) as to_interval_scale
FROM test_safecast2;

SELECT col5 as timetz,
       CAST(col5 AS time DEFAULT NULL ON CONVERSION ERROR) as to_time,
       CAST(col5 AS time(2) DEFAULT NULL ON CONVERSION ERROR) as to_time_scale,
       CAST(col5 AS timetz DEFAULT NULL ON CONVERSION ERROR) as to_timetz,
       CAST(col5 AS timetz(6) DEFAULT NULL ON CONVERSION ERROR) as to_timetz_scale,
       CAST(col5 AS interval DEFAULT NULL ON CONVERSION ERROR) as to_interval,
       CAST(col5 AS interval(2) DEFAULT NULL ON CONVERSION ERROR) as to_interval_scale
FROM test_safecast2;

-- test deparse
SET datestyle TO ISO, YMD;
CREATE VIEW safecastview AS
SELECT
      CAST('2022-01-01' COLLATE "C" COLLATE "POSIX" as DATE DEFAULT NULL ON CONVERSION ERROR) as cast,
      CAST('1234' as char(3) DEFAULT -1111 ON CONVERSION ERROR) as cast0,
      CAST(1 as date DEFAULT (('2025-Dec-06'::date + random(min=>1, max=>1::int))) ON CONVERSION ERROR) as cast1,
      CAST(ARRAY[['1'], ['three'],['a']] AS int[] DEFAULT '{1,2}' ON CONVERSION ERROR) as cast2,
      CAST(ARRAY[['1', '2'], ['three', 'a']] AS date[] DEFAULT NULL ON CONVERSION ERROR) as cast3,
      CAST(ARRAY['three'] AS INT[] DEFAULT '{1,2}' ON CONVERSION ERROR) as cast4,
      CAST(CAST(1 AS int DEFAULT 0 ON CONVERSION ERROR) + 70000::int4 AS int DEFAULT -1 ON CONVERSION ERROR) as cast5;
\sv safecastview
SELECT * FROM safecastview;

CREATE VIEW safecastview1 AS
SELECT CAST(ARRAY[['1'], ['three'],['a']] AS d_int_arr
            DEFAULT '{41,43}' ON CONVERSION ERROR) as cast1,
       CAST(ARRAY[['1', '2', 1.1], ['three', true, B'01']] AS d_int_arr
            DEFAULT '{41,43}' ON CONVERSION ERROR) as cast2,
       CAST('a'::text AS int DEFAULT 3 ON CONVERSION ERROR) AS cast3;
\sv safecastview1
SELECT * FROM safecastview1;

CREATE VIEW safecastview2 AS
SELECT CAST(ARRAY[b] AS int[] DEFAULT NULL ON CONVERSION ERROR) FROM (values ('1'), ('a'::text)) t(b);
\sv safecastview2
SELECT * FROM safecastview2;

RESET datestyle;

DROP VIEW safecastview;
DROP VIEW safecastview1;
DROP TABLE test_safecast0;
DROP TABLE test_safecast1;
DROP TABLE test_safecast2;
DROP TABLE tcast1;
DROP FUNCTION ret_int8;
DROP TYPE comp_domain_with_typmod;
DROP TYPE comp2;
DROP DOMAIN d_nota;
DROP DOMAIN d_varchar;
DROP DOMAIN d_int8arr;
DROP DOMAIN d_int8;
DROP DOMAIN d_int42arr1;
DROP DOMAIN d_int42arr;
DROP DOMAIN d_int42;
DROP DOMAIN d_char3_not_null;
DROP DOMAIN d_numeric;
DROP DOMAIN dint;
DROP DOMAIN dintnn;
DROP DOMAIN d_mul;
RESET extra_float_digits;
RESET lc_monetary;
