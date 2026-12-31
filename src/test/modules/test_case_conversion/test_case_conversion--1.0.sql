/* src/test/modules/test_case_conversion/test_case_conversion--1.0.sql */

-- complain if script is sourced in psql, rather than via CREATE EXTENSION
\echo Use "CREATE EXTENSION test_case_conversion" to load this file. \quit

CREATE FUNCTION test_case_conversion_buffers(text, text, text)
RETURNS void
STRICT
AS 'MODULE_PATHNAME' LANGUAGE C;
