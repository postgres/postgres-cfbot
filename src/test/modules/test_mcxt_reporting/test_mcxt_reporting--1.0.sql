/* src/test/modules/test_mcxt_reporting/test_mcxt_reporting--1.0.sql */

-- complain if script is sourced in psql, rather than via CREATE EXTENSION
\echo Use "CREATE EXTENSION test_mcxt_reporting" to load this file. \quit

--
-- create_mcxt()
--
-- Creates a memory context named "test_mcxt_context" under
-- TopMemoryContext, optionally allocating a chunk in it.
--
CREATE FUNCTION create_mcxt(IN allocate boolean)
RETURNS void
AS 'MODULE_PATHNAME', 'create_mcxt'
LANGUAGE C STRICT PARALLEL UNSAFE;

--
-- create_longname_mcxt()
--
-- Same as create_mcxt(), but uses a context name long enough to test
-- truncation/display handling.
--
CREATE FUNCTION create_longname_mcxt(IN allocate boolean)
RETURNS void
AS 'MODULE_PATHNAME', 'create_longname_mcxt'
LANGUAGE C STRICT PARALLEL UNSAFE;
