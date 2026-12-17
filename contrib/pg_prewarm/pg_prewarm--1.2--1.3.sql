/* contrib/pg_prewarm/pg_prewarm--1.2--1.3.sql */

-- complain if script is sourced in psql, rather than via ALTER EXTENSION
\echo Use "ALTER EXTENSION pg_prewarm UPDATE TO '1.3'" to load this file. \quit

CREATE FUNCTION autoprewarm_startup_status(
    OUT status text,
    OUT prewarmed_blocks int8,
    OUT total_blocks int8
)
RETURNS record
AS 'MODULE_PATHNAME', 'autoprewarm_startup_status'
LANGUAGE C STRICT VOLATILE PARALLEL SAFE;

REVOKE ALL ON FUNCTION autoprewarm_startup_status() FROM PUBLIC;
GRANT EXECUTE ON FUNCTION autoprewarm_startup_status() TO pg_read_all_stats;
