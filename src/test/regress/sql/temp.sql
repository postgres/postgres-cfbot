--
-- TEMP
-- Test temp relations and indexes
--

-- test temp table/index masking

CREATE TABLE temptest(col int);

CREATE INDEX i_temptest ON temptest(col);

CREATE TEMP TABLE temptest(tcol int);

CREATE INDEX i_temptest ON temptest(tcol);

SELECT * FROM temptest;

DROP INDEX i_temptest;

DROP TABLE temptest;

SELECT * FROM temptest;

DROP INDEX i_temptest;

DROP TABLE temptest;

-- test temp table selects

CREATE TABLE temptest(col int);

INSERT INTO temptest VALUES (1);

CREATE TEMP TABLE temptest(tcol float);

INSERT INTO temptest VALUES (2.1);

SELECT * FROM temptest;

DROP TABLE temptest;

SELECT * FROM temptest;

DROP TABLE temptest;

-- test temp table deletion

CREATE TEMP TABLE temptest(col int);

\c

SELECT * FROM temptest;

-- Test ON COMMIT DELETE ROWS

CREATE TEMP TABLE temptest(col int) ON COMMIT DELETE ROWS;

-- while we're here, verify successful truncation of index with SQL function
CREATE INDEX ON temptest(bit_length(''));

BEGIN;
INSERT INTO temptest VALUES (1);
INSERT INTO temptest VALUES (2);

SELECT * FROM temptest;
COMMIT;

SELECT * FROM temptest;

DROP TABLE temptest;

BEGIN;
CREATE TEMP TABLE temptest(col) ON COMMIT DELETE ROWS AS SELECT 1;

SELECT * FROM temptest;
COMMIT;

SELECT * FROM temptest;

DROP TABLE temptest;

-- Test ON COMMIT DROP

BEGIN;

CREATE TEMP TABLE temptest(col int) ON COMMIT DROP;

INSERT INTO temptest VALUES (1);
INSERT INTO temptest VALUES (2);

SELECT * FROM temptest;
COMMIT;

SELECT * FROM temptest;

BEGIN;
CREATE TEMP TABLE temptest(col) ON COMMIT DROP AS SELECT 1;

SELECT * FROM temptest;
COMMIT;

SELECT * FROM temptest;

-- Test it with a CHECK condition that produces a toasted pg_constraint entry
BEGIN;
do $$
begin
  execute format($cmd$
    CREATE TEMP TABLE temptest (col text CHECK (col < %L)) ON COMMIT DROP
  $cmd$,
    (SELECT string_agg(g.i::text || ':' || random()::text, '|')
     FROM generate_series(1, 100) g(i)));
end$$;

SELECT * FROM temptest;
COMMIT;

SELECT * FROM temptest;

-- ON COMMIT is only allowed for TEMP

CREATE TABLE temptest(col int) ON COMMIT DELETE ROWS;
CREATE TABLE temptest(col) ON COMMIT DELETE ROWS AS SELECT 1;

-- Test foreign keys
BEGIN;
CREATE TEMP TABLE temptest1(col int PRIMARY KEY);
CREATE TEMP TABLE temptest2(col int REFERENCES temptest1)
  ON COMMIT DELETE ROWS;
INSERT INTO temptest1 VALUES (1);
INSERT INTO temptest2 VALUES (1);
COMMIT;
SELECT * FROM temptest1;
SELECT * FROM temptest2;

BEGIN;
CREATE TEMP TABLE temptest3(col int PRIMARY KEY) ON COMMIT DELETE ROWS;
CREATE TEMP TABLE temptest4(col int REFERENCES temptest3);
COMMIT;

-- Test manipulation of temp schema's placement in search path

create table public.whereami (f1 text);
insert into public.whereami values ('public');

create temp table whereami (f1 text);
insert into whereami values ('temp');

create function public.whoami() returns text
  as $$select 'public'::text$$ language sql;

create function pg_temp.whoami() returns text
  as $$select 'temp'::text$$ language sql;

-- default should have pg_temp implicitly first, but only for tables
select * from whereami;
select whoami();

-- can list temp first explicitly, but it still doesn't affect functions
set search_path = pg_temp, public;
select * from whereami;
select whoami();

-- or put it last for security
set search_path = public, pg_temp;
select * from whereami;
select whoami();

-- you can invoke a temp function explicitly, though
select pg_temp.whoami();

drop table public.whereami;

-- types in temp schema
set search_path = pg_temp, public;
create domain pg_temp.nonempty as text check (value <> '');
-- function-syntax invocation of types matches rules for functions
select nonempty('');
select pg_temp.nonempty('');
-- other syntax matches rules for tables
select ''::nonempty;

reset search_path;

-- Columns of permanent relations and composite types cannot depend on
-- temporary objects, through their type or their collation, since dropping
-- those at session exit would silently drop the column and its data, or, for
-- a stored composite type, change the stored values.
create temp table temp_tab (x int);
create domain pg_temp.temp_dom as int;
create type pg_temp.temp_comp as (x int);
create type pg_temp.temp_rng as range (subtype = int8);
create table perm_tab (a int, b temp_tab);  -- fail
create table perm_tab (a int, b temp_dom);  -- fail
create table perm_tab (a int, b temp_dom[]);  -- fail
create table perm_tab (a int, b temp_rng);  -- fail
create table perm_tab (a int, b temp_rng_multirange);  -- fail
create unlogged table perm_tab (a int, b temp_dom);  -- fail
create table perm_tab (a int, b temp_dom) partition by list (a);  -- fail
-- through permanent types built on temporary ones, at any depth
create domain perm_dom as temp_dom;
create domain perm_dom2 as perm_dom;
create type perm_rng as range (subtype = temp_dom);
create domain perm_dom_arr as temp_comp[];
create table perm_tab (a int, b perm_dom2);  -- fail
create table perm_tab (a int, b perm_rng);  -- fail
create table perm_tab (a int, b perm_rng_multirange);  -- fail
create table perm_tab (a int, b perm_rng[]);  -- fail
create table perm_tab (a int, b perm_dom_arr);  -- fail
-- typed tables, CREATE TABLE AS and SELECT INTO
create table perm_tab of temp_comp;  -- fail
create table perm_tab as select 1 as a, row(1)::temp_tab as b;  -- fail
select 1 as a, 2::temp_dom as b into perm_tab;  -- fail
-- composite types
create type perm_comp as (a int, b temp_tab);  -- fail
create type perm_comp as (a int, b int);
alter type perm_comp add attribute c temp_dom;  -- fail
alter type perm_comp alter attribute b type perm_dom2;  -- fail
-- columns added or changed later
create table perm_tab (a int, b int);
alter table perm_tab add column c temp_dom;  -- fail
alter table perm_tab alter column b type temp_dom;  -- fail
create table perm_tab2 (x int);
alter table perm_tab2 of temp_comp;  -- fail
create table perm_parted (a int) partition by list (a);
create table perm_part1 partition of perm_parted for values in (1);
alter table perm_parted add column b temp_dom;  -- fail
-- collations, and objects a type depends on other than types
create collation pg_temp.temp_coll (provider = libc, locale = 'C');
create function pg_temp.temp_diff(int4, int4) returns float8
  language sql immutable return $1 - $2;
create domain perm_dom_coll as text collate pg_temp.temp_coll;
create type perm_rng_coll as range (subtype = text, collation = pg_temp.temp_coll);
create type perm_rng_diff as range (subtype = int4, subtype_diff = pg_temp.temp_diff);
\set VERBOSITY terse
create table perm_tab3 (a text collate pg_temp.temp_coll);  -- fail
create table perm_tab3 (a perm_dom_coll);  -- fail
create table perm_tab3 (a perm_rng_coll);  -- fail
create table perm_tab3 (a perm_rng_diff);  -- fail
create table perm_tab3 as select 'x'::text collate pg_temp.temp_coll as a;  -- fail
create type perm_comp3 as (a text collate pg_temp.temp_coll);  -- fail
alter table perm_tab add column d text collate pg_temp.temp_coll;  -- fail
alter table perm_tab alter column a type text collate pg_temp.temp_coll;  -- fail
\set VERBOSITY default
-- through objects of any kind that depend on a temporary object: a function
-- whose SQL body reads a temporary table is dropped along with it, and so is
-- everything that depends on the function
create function perm_eff_f() returns int language sql
  begin atomic select count(*)::int from temp_tab; end;
create function perm_eff_imm() returns int language sql immutable
  begin atomic select count(*)::int from temp_tab; end;
create function perm_eff_diff(int8, int8) returns float8 language sql immutable
  begin atomic select ($1 - $2)::float8 + 0 * (select count(*) from temp_tab); end;
\set VERBOSITY terse
create domain perm_dom_def as int default perm_eff_f();
create type perm_rng_eff as range (subtype = int8, subtype_diff = perm_eff_diff);
create view perm_view_eff as select perm_eff_f() as c;
create table perm_gen (k int, g int generated always as (k + perm_eff_imm()) stored);
create function perm_gen_k() returns int language sql
  begin atomic select max(k) from perm_gen; end;
create function perm_gen_g() returns int language sql
  begin atomic select max(g) from perm_gen; end;
create domain perm_dom_k as int default perm_gen_k();
create domain perm_dom_g as int default perm_gen_g();
create function perm_eff_chk(int) returns bool language sql immutable
  begin atomic select $1 >= (select count(*)::int from temp_tab); end;
create domain perm_dom_chk as int check (perm_eff_chk(value));
\set VERBOSITY default
create table perm_tab4 (a int, b perm_dom_def);  -- fail
create table perm_tab4 (a int, b perm_dom_def[]);  -- fail
create type perm_comp4 as (a int, b perm_dom_def);  -- fail
\set VERBOSITY terse
create table perm_tab4 (a int, b perm_rng_eff);  -- fail
create table perm_tab4 (a int, b perm_rng_eff_multirange);  -- fail
-- the rule of the view calls the function, and the view goes with its rule
create table perm_tab4 (a int, b perm_view_eff);  -- fail
-- a stored row of perm_gen would lose g
create table perm_tab4 (a int, b perm_gen);  -- fail
create table perm_tab4 (a int, b perm_gen[]);  -- fail
-- perm_gen_g() goes with the column g
create table perm_tab4 (a int, b perm_dom_g);  -- fail
\set VERBOSITY default
-- but perm_gen_k() does not use g, and stays; and the CHECK constraint of
-- perm_dom_chk goes, but not the domain
create table perm_tab4 (a int, b perm_dom_k, c perm_dom_chk);
drop table perm_tab4;
drop domain perm_dom_def, perm_dom_k, perm_dom_g, perm_dom_chk;
drop type perm_rng_eff;
drop view perm_view_eff;
drop function perm_gen_k(), perm_gen_g();
drop table perm_gen;
drop function perm_eff_f(), perm_eff_imm(), perm_eff_diff(int8, int8),
  perm_eff_chk(int);
-- still allowed: temporary relations and types, views, functions
create temp table temp_tab2 (a temp_dom, b temp_tab, c perm_dom2, d perm_rng);
alter table temp_tab2 add column e temp_comp;
create type pg_temp.temp_comp2 as (a temp_dom, b temp_tab);
create view perm_view as select row(1)::temp_tab as r;  -- becomes temporary
create function perm_func(temp_tab) returns int language sql as 'select 1';
-- materialized views keep their own error
create materialized view perm_mv as select row(1)::temp_tab as r;  -- fail
select relname, relpersistence from pg_class
  where relname in ('perm_tab', 'perm_tab2', 'perm_parted', 'perm_part1',
                    'perm_comp', 'perm_view', 'temp_tab2', 'temp_comp2')
  order by relname;
drop table perm_tab, perm_tab2, perm_parted, temp_tab2;
drop view perm_view;
drop function perm_func(temp_tab);
drop type temp_comp2, perm_comp, perm_dom_arr, perm_rng, perm_dom2, perm_dom,
  perm_dom_coll, perm_rng_coll, perm_rng_diff;
drop table temp_tab;
drop type temp_comp, temp_rng, temp_dom;
drop collation pg_temp.temp_coll;
drop function pg_temp.temp_diff(int4, int4);

-- For partitioned temp tables, ON COMMIT actions ignore storage-less
-- partitioned tables.
begin;
create temp table temp_parted_oncommit (a int)
  partition by list (a) on commit delete rows;
create temp table temp_parted_oncommit_1
  partition of temp_parted_oncommit
  for values in (1) on commit delete rows;
insert into temp_parted_oncommit values (1);
commit;
-- partitions are emptied by the previous commit
select * from temp_parted_oncommit;
drop table temp_parted_oncommit;

-- Check dependencies between ON COMMIT actions with a partitioned
-- table and its partitions.  Using ON COMMIT DROP on a parent removes
-- the whole set.
begin;
create temp table temp_parted_oncommit_test (a int)
  partition by list (a) on commit drop;
create temp table temp_parted_oncommit_test1
  partition of temp_parted_oncommit_test
  for values in (1) on commit delete rows;
create temp table temp_parted_oncommit_test2
  partition of temp_parted_oncommit_test
  for values in (2) on commit drop;
insert into temp_parted_oncommit_test values (1), (2);
commit;
-- no relations remain in this case.
select relname from pg_class where relname ~ '^temp_parted_oncommit_test';
-- Using ON COMMIT DELETE on a partitioned table does not remove
-- all rows if partitions preserve their data.
begin;
create temp table temp_parted_oncommit_test (a int)
  partition by list (a) on commit delete rows;
create temp table temp_parted_oncommit_test1
  partition of temp_parted_oncommit_test
  for values in (1) on commit preserve rows;
create temp table temp_parted_oncommit_test2
  partition of temp_parted_oncommit_test
  for values in (2) on commit drop;
insert into temp_parted_oncommit_test values (1), (2);
commit;
-- Data from the remaining partition is still here as its rows are
-- preserved.
select * from temp_parted_oncommit_test;
-- two relations remain in this case.
select relname from pg_class where relname ~ '^temp_parted_oncommit_test'
  order by relname;
drop table temp_parted_oncommit_test;

-- Check dependencies between ON COMMIT actions with inheritance trees.
-- Using ON COMMIT DROP on a parent removes the whole set.
begin;
create temp table temp_inh_oncommit_test (a int) on commit drop;
create temp table temp_inh_oncommit_test1 ()
  inherits(temp_inh_oncommit_test) on commit delete rows;
insert into temp_inh_oncommit_test1 values (1);
commit;
-- no relations remain in this case
select relname from pg_class where relname ~ '^temp_inh_oncommit_test';
-- Data on the parent is removed, and the child goes away.
begin;
create temp table temp_inh_oncommit_test (a int) on commit delete rows;
create temp table temp_inh_oncommit_test1 ()
  inherits(temp_inh_oncommit_test) on commit drop;
insert into temp_inh_oncommit_test1 values (1);
insert into temp_inh_oncommit_test values (1);
commit;
select * from temp_inh_oncommit_test;
-- one relation remains
select relname from pg_class where relname ~ '^temp_inh_oncommit_test';
drop table temp_inh_oncommit_test;

-- Tests with two-phase commit
-- Transactions creating objects in a temporary namespace cannot be used
-- with two-phase commit.

-- These cases generate errors about temporary namespace.
-- Function creation
begin;
create function pg_temp.twophase_func() returns void as
  $$ select '2pc_func'::text $$ language sql;
prepare transaction 'twophase_func';
-- Function drop
create function pg_temp.twophase_func() returns void as
  $$ select '2pc_func'::text $$ language sql;
begin;
drop function pg_temp.twophase_func();
prepare transaction 'twophase_func';
-- Operator creation
begin;
create operator pg_temp.@@ (leftarg = int4, rightarg = int4, procedure = int4mi);
prepare transaction 'twophase_operator';

-- These generate errors about temporary tables.
begin;
create type pg_temp.twophase_type as (a int);
prepare transaction 'twophase_type';
begin;
create view pg_temp.twophase_view as select 1;
prepare transaction 'twophase_view';
begin;
create sequence pg_temp.twophase_seq;
prepare transaction 'twophase_sequence';

-- Temporary tables cannot be used with two-phase commit.
create temp table twophase_tab (a int);
begin;
select a from twophase_tab;
prepare transaction 'twophase_tab';
begin;
insert into twophase_tab values (1);
prepare transaction 'twophase_tab';
begin;
lock twophase_tab in access exclusive mode;
prepare transaction 'twophase_tab';
begin;
drop table twophase_tab;
prepare transaction 'twophase_tab';

-- Corner case: current_schema may create a temporary schema if namespace
-- creation is pending, so check after that.  First reset the connection
-- to remove the temporary namespace.
\c -
SET search_path TO 'pg_temp';
BEGIN;
SELECT current_schema() ~ 'pg_temp' AS is_temp_schema;
PREPARE TRANSACTION 'twophase_search';


-- Tests to verify we recover correctly from exhausting buffer pins and
-- related matters.

-- use lower possible buffer limit to make the test cheaper
\c
SET temp_buffers = 100;

CREATE TEMPORARY TABLE test_temp(a int not null unique, b TEXT not null, cnt int not null);
INSERT INTO test_temp SELECT generate_series(1, 10000) as id, repeat('a', 200), 0;
-- should be at least 2x as large than temp_buffers
SELECT pg_relation_size('test_temp') / current_setting('block_size')::int8 > 200;

-- Don't want cursor names and plpgsql function lines in the error messages
\set VERBOSITY terse

/* helper function to create cursors for each page in [p_start, p_end] */
CREATE FUNCTION test_temp_pin(p_start int, p_end int)
RETURNS void
LANGUAGE plpgsql
AS $f$
  DECLARE
      cursorname text;
      query text;
  BEGIN
    FOR i IN p_start..p_end LOOP
       cursorname = 'c_'||i;
       query = format($q$DECLARE %I CURSOR FOR SELECT ctid FROM test_temp WHERE ctid >= '( %s, 1)'::tid $q$, cursorname, i);
       EXECUTE query;
       EXECUTE 'FETCH NEXT FROM '||cursorname;
       -- for test development
       -- RAISE NOTICE '%: %', cursorname, query;
    END LOOP;
  END;
$f$;


-- Test overflow of temp table buffers is handled correctly
BEGIN;
-- should work, below max
SELECT test_temp_pin(0, 9);
-- should fail, too many buffers pinned
SELECT test_temp_pin(10, 105);
ROLLBACK;

BEGIN;
-- have some working cursors to test after errors
SELECT test_temp_pin(0, 9);
FETCH NEXT FROM c_3;
-- exhaust buffer pins in subtrans, check things work after
SAVEPOINT rescue_me;
SELECT test_temp_pin(10, 105);
ROLLBACK TO SAVEPOINT rescue_me;
-- pre-subtrans cursors continue to work
FETCH NEXT FROM c_3;

-- new cursors with pins can be created after subtrans rollback
SELECT test_temp_pin(10, 90);

-- Check that read streams deal with lower number of pins available
SELECT count(*), max(a) max_a, min(a) min_a, max(cnt) max_cnt FROM test_temp;

ROLLBACK;


-- Check that temp tables with existing cursors can't be dropped.
BEGIN;
SELECT test_temp_pin(0, 1);
DROP TABLE test_temp;
COMMIT;

-- Check that temp tables with existing cursors can't be dropped.
BEGIN;
SELECT test_temp_pin(0, 1);
TRUNCATE test_temp;
COMMIT;

-- Check that temp tables that are dropped in transaction that's rolled back
-- preserve buffer contents
SELECT count(*), max(a) max_a, min(a) min_a, max(cnt) max_cnt FROM test_temp;
INSERT INTO test_temp(a, b, cnt) VALUES (-1, '', 0);
BEGIN;
INSERT INTO test_temp(a, b, cnt) VALUES (-2, '', 0);
DROP TABLE test_temp;
ROLLBACK;
SELECT count(*), max(a) max_a, min(a) min_a, max(cnt) max_cnt FROM test_temp;

-- Check that temp table drop is transactional and preserves dirty
-- buffer contents
UPDATE test_temp SET cnt = cnt + 1 WHERE a = -1;
BEGIN;
DROP TABLE test_temp;
ROLLBACK;
SELECT count(*), max(a) max_a, min(a) min_a, max(cnt) max_cnt FROM test_temp;

-- Check that temp table truncation is transactional and preserves dirty
-- buffer contents
UPDATE test_temp SET cnt = cnt + 1 WHERE a = -1;
BEGIN;
TRUNCATE test_temp;
ROLLBACK;
SELECT count(*), max(a) max_a, min(a) min_a, max(cnt) max_cnt FROM test_temp;


-- cleanup
DROP FUNCTION test_temp_pin(int, int);
