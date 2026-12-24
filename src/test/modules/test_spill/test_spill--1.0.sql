/* src/test/modules/test_spill/test_spill--1.0.sql */

-- complain if script is sourced in psql, rather than via CREATE EXTENSION
\echo Use "CREATE EXTENSION test_spill" to load this file. \quit

CREATE FUNCTION test_spill_buffile_stress(seed int8, nops int4, kind int4,
										  boundary bool)
RETURNS text
AS 'MODULE_PATHNAME' LANGUAGE C STRICT;

CREATE FUNCTION test_spill_buffile_semantics(segments bool,
											 OUT property text,
											 OUT holds bool)
RETURNS SETOF record
AS 'MODULE_PATHNAME' LANGUAGE C STRICT;

CREATE FUNCTION test_spill_tuplestore_stress(seed int8, nops int4,
											 maxwidth int4)
RETURNS text
AS 'MODULE_PATHNAME' LANGUAGE C STRICT;

CREATE FUNCTION test_spill_tuplestore_failed_put(spilled bool, trimmed bool,
												 backward bool DEFAULT true)
RETURNS bool
AS 'MODULE_PATHNAME' LANGUAGE C STRICT;

CREATE FUNCTION test_spill_tuplestore_buffers(OUT property text,
											  OUT holds bool)
RETURNS SETOF record
AS 'MODULE_PATHNAME' LANGUAGE C STRICT;
