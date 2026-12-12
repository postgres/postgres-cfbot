-- Test maintenance commands that visit every eligible relation.  Run as a
-- non-superuser, to skip other users' tables.

CREATE ROLE regress_maintain;
SET ROLE regress_maintain;

-- Test database-wide ANALYZE ("use_own_xacts" mode) setting relhassubclass=f
-- for non-partitioning inheritance, w/ ON COMMIT DELETE ROWS building an
-- empty index.
CREATE TEMP TABLE past_inh_db_other (); -- need 2 tables for "use_own_xacts"
CREATE TEMP TABLE past_inh_db_parent () ON COMMIT DELETE ROWS;
CREATE TEMP TABLE past_inh_db_child () INHERITS (past_inh_db_parent);
CREATE INDEX ON past_inh_db_parent ((1));
ANALYZE past_inh_db_parent;
SELECT reltuples, relhassubclass
  FROM pg_class WHERE oid = 'past_inh_db_parent'::regclass;
DROP TABLE past_inh_db_child;
SET client_min_messages = error; -- hide WARNINGs for other users' tables
ANALYZE;
RESET client_min_messages;
SELECT reltuples, relhassubclass
  FROM pg_class WHERE oid = 'past_inh_db_parent'::regclass;
DROP TABLE past_inh_db_parent, past_inh_db_other;

-- Test database-wide ANALYZE building the join statistics whose tables the
-- user may all analyze, and skipping the others.
RESET ROLE;
GRANT CREATE ON SCHEMA public TO regress_maintain;
CREATE TABLE maintain_join_other (id int PRIMARY KEY, grp int);
INSERT INTO maintain_join_other SELECT g, g % 2 FROM generate_series(1, 10) g;
SET ROLE regress_maintain;
CREATE TABLE maintain_join_fact (dim_id int);
CREATE TABLE maintain_join_dim (id int PRIMARY KEY, label text);
INSERT INTO maintain_join_dim SELECT g, 'label ' || g % 3 FROM generate_series(1, 10) g;
INSERT INTO maintain_join_fact SELECT 1 + g % 10 FROM generate_series(1, 100) g;
CREATE STATISTICS maintain_join_stats (mcv) ON d.label
FROM maintain_join_fact f JOIN maintain_join_dim d ON (f.dim_id = d.id);
RESET ROLE;
-- regress_maintain lacks MAINTAIN on maintain_join_other
CREATE STATISTICS maintain_join_other_stats (mcv) ON o.grp
FROM maintain_join_fact f JOIN maintain_join_other o ON (f.dim_id = o.id);
SELECT s.stxname, d.stxdmcv IS NOT NULL AS has_mcv
FROM pg_statistic_ext s LEFT JOIN pg_statistic_ext_data d ON (s.oid = d.stxoid)
WHERE s.stxname LIKE 'maintain_join%' ORDER BY 1;
SET ROLE regress_maintain;
-- hide WARNINGs for other users' tables and statistics
SET client_min_messages = error;
ANALYZE;
RESET client_min_messages;
RESET ROLE;
SELECT s.stxname, d.stxdmcv IS NOT NULL AS has_mcv
FROM pg_statistic_ext s LEFT JOIN pg_statistic_ext_data d ON (s.oid = d.stxoid)
WHERE s.stxname LIKE 'maintain_join%' ORDER BY 1;
DROP TABLE maintain_join_fact, maintain_join_dim, maintain_join_other;
REVOKE CREATE ON SCHEMA public FROM regress_maintain;

DROP ROLE regress_maintain;
