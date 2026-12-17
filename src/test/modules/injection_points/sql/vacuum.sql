-- Tests for VACUUM

CREATE EXTENSION injection_points;

SELECT injection_points_set_local();
SELECT injection_points_attach('vacuum-index-cleanup-auto', 'notice');
SELECT injection_points_attach('vacuum-index-cleanup-disabled', 'notice');
SELECT injection_points_attach('vacuum-index-cleanup-enabled', 'notice');
SELECT injection_points_attach('vacuum-truncate-auto', 'notice');
SELECT injection_points_attach('vacuum-truncate-disabled', 'notice');
SELECT injection_points_attach('vacuum-truncate-enabled', 'notice');

-- Check state of index_cleanup and truncate in VACUUM.
CREATE TABLE vac_tab_on_toast_off(i int, j text) WITH
  (autovacuum_enabled=false,
   vacuum_index_cleanup=true, toast.vacuum_index_cleanup=false,
   vacuum_truncate=true, toast.vacuum_truncate=false);
CREATE TABLE vac_tab_off_toast_on(i int, j text) WITH
  (autovacuum_enabled=false,
   vacuum_index_cleanup=false, toast.vacuum_index_cleanup=true,
   vacuum_truncate=false, toast.vacuum_truncate=true);
-- Multiple relations should use their options in isolation.
VACUUM vac_tab_on_toast_off, vac_tab_off_toast_on;

-- Check "auto" case of index_cleanup and "truncate" controlled by
-- its GUC.
CREATE TABLE vac_tab_auto(i int, j text) WITH
  (autovacuum_enabled=false,
   vacuum_index_cleanup=auto, toast.vacuum_index_cleanup=auto);
SET vacuum_truncate = false;
VACUUM vac_tab_auto;
SET vacuum_truncate = true;
VACUUM vac_tab_auto;
RESET vacuum_truncate;

-- A TOAST table inherits what it does not set from its main table.
CREATE TABLE vac_tab_toast_inherit(i int, j text) WITH
  (autovacuum_enabled=false,
   vacuum_index_cleanup=false,
   vacuum_truncate=false, toast.vacuum_truncate=true);
VACUUM vac_tab_toast_inherit;

DROP TABLE vac_tab_auto;
DROP TABLE vac_tab_on_toast_off;
DROP TABLE vac_tab_off_toast_on;
DROP TABLE vac_tab_toast_inherit;

-- Cleanup
SELECT injection_points_detach('vacuum-index-cleanup-auto');
SELECT injection_points_detach('vacuum-index-cleanup-disabled');
SELECT injection_points_detach('vacuum-index-cleanup-enabled');
SELECT injection_points_detach('vacuum-truncate-auto');
SELECT injection_points_detach('vacuum-truncate-disabled');
SELECT injection_points_detach('vacuum-truncate-enabled');

-- Check error context of leader in parallel VACUUM.
CREATE TABLE vac_tab_parallel(i int) WITH (autovacuum_enabled=false);
CREATE INDEX vac_tab_parallel_idx1 ON vac_tab_parallel(i);
CREATE INDEX vac_tab_parallel_idx2 ON vac_tab_parallel(i);
-- Leave dead rows for VACUUM to delete index pages.
BEGIN;
INSERT INTO vac_tab_parallel SELECT generate_series(1, 10000);
ROLLBACK;
SET min_parallel_index_scan_size = 0;
SET max_parallel_workers = 0;
SELECT injection_points_attach('nbtree-leave-page-half-dead', 'error');
VACUUM vac_tab_parallel;
SELECT injection_points_detach('nbtree-leave-page-half-dead');
DROP TABLE vac_tab_parallel;

DROP EXTENSION injection_points;
