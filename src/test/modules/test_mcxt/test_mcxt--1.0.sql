/* src/test/modules/test_mcxt/test_mcxt--1.0.sql */

-- complain if script is sourced in psql, rather than via CREATE EXTENSION
\echo Use "CREATE EXTENSION test_mcxt" to load this file. \quit

CREATE FUNCTION test_mcxt_alloc_aligned_size(offset_from_max int4, alignto int4, flags int4)
	RETURNS pg_catalog.void
	AS 'MODULE_PATHNAME' LANGUAGE C STRICT;

CREATE FUNCTION test_mcxt_aligned_realloc_size(offset_from_max int4, alignto int4)
	RETURNS pg_catalog.void
	AS 'MODULE_PATHNAME' LANGUAGE C STRICT;

CREATE FUNCTION test_mcxt_bump_alloc_size(offset_from_max int4, flags int4)
	RETURNS pg_catalog.void
	AS 'MODULE_PATHNAME' LANGUAGE C STRICT;

CREATE FUNCTION test_mcxt_generation_alloc_size(offset_from_max int4, flags int4)
	RETURNS pg_catalog.void
	AS 'MODULE_PATHNAME' LANGUAGE C STRICT;

CREATE FUNCTION test_mcxt_generation_realloc_size(offset_from_max int4)
	RETURNS pg_catalog.void
	AS 'MODULE_PATHNAME' LANGUAGE C STRICT;

CREATE FUNCTION test_mcxt_chunk_limit_boundary()
	RETURNS pg_catalog.void
	AS 'MODULE_PATHNAME' LANGUAGE C STRICT;

CREATE FUNCTION test_mcxt_aligned_valid()
	RETURNS pg_catalog.void
	AS 'MODULE_PATHNAME' LANGUAGE C STRICT;
