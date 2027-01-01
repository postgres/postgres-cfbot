# Test that VACUUM accounts for concurrent dead-tuple stats flushed after the
# heap scan (during final index/heap vacuuming, index cleanup, and truncation),
# while handling pg_stat_reset(), pg_stat_reset_single_table_counters(),
# negative post-scan deltas, missing stats entries, and still resetting
# historical dead_tuples drift on quiet VACUUMs.

setup
{
	CREATE EXTENSION injection_points;

	-- Wait until no background snapshot (e.g., autovacuum worker or control
	-- connection) can hold back the removable cutoff for recent DELETEs.
	-- Adapted from syscache-update-pruned.spec.
	CREATE PROCEDURE vac_stats_wait_prunable() LANGUAGE plpgsql AS $$
	DECLARE
		barrier xid8;
		cutoff xid8;
	BEGIN
		barrier := pg_current_xact_id();
		LOOP
			ROLLBACK;
			cutoff := removable_cutoff('pg_database');
			EXIT WHEN cutoff >= barrier;
			PERFORM pg_sleep(0.05);
		END LOOP;
	END
	$$;

	CREATE TABLE vac_stats_t (
		id int PRIMARY KEY,
		val int NOT NULL
	) WITH (autovacuum_enabled = off);

	INSERT INTO vac_stats_t SELECT g, 0 FROM generate_series(1, 20) g;
	SELECT pg_stat_force_next_flush();
}

setup
{
	CALL vac_stats_wait_prunable();
}

setup
{
	VACUUM (FREEZE) vac_stats_t;
}

setup
{
	-- Create 2 dead tuples so the heap page is not all-visible and VACUUM
	-- has dead items to clean up.
	DELETE FROM vac_stats_t WHERE id IN (1, 2);
	SELECT pg_stat_force_next_flush();
}

setup
{
	CALL vac_stats_wait_prunable();
}

teardown
{
	DROP TABLE IF EXISTS vac_stats_fresh;
	DROP TABLE vac_stats_t;
	DROP PROCEDURE vac_stats_wait_prunable();
	DROP EXTENSION injection_points;
}

session s1
setup
{
	SELECT injection_points_set_local();
}
step s1_attach_after_scan
{
	SELECT injection_points_attach('vacuum-after-heap-scan', 'wait');
}
step s1_del_two
{
	DELETE FROM vac_stats_t WHERE id IN (1, 2);
	SELECT pg_stat_force_next_flush();
}
# FREEZE makes VACUUM wait for a cleanup lock when a page contains XIDs older
# than the freeze cutoff.  Keep the fixture small enough for all rows (including
# aborted inserts) to fit on page 0 alongside the old deletes, even at 1 KiB
# block size.
step s1_vac
{
	VACUUM (FREEZE, INDEX_CLEANUP ON) vac_stats_t;
}
step s1_vac_no_idx
{
	VACUUM (FREEZE, INDEX_CLEANUP OFF) vac_stats_t;
}
step s1_vac_fresh
{
	VACUUM (FREEZE, INDEX_CLEANUP ON) vac_stats_fresh;
}

session s2
setup
{
	SET stats_fetch_consistency = none;
}
step s2_del
{
	DELETE FROM vac_stats_t WHERE id BETWEEN 3 AND 7;
	SELECT pg_stat_force_next_flush();
}
step s2_del_held
{
	DELETE FROM vac_stats_t WHERE id IN (11, 12);
	SELECT pg_stat_force_next_flush();
}
step s2_upd
{
	UPDATE vac_stats_t SET val = val + 1 WHERE id BETWEEN 3 AND 7;
	SELECT pg_stat_force_next_flush();
}
step s2_aborted_ins
{
	BEGIN;
	INSERT INTO vac_stats_t SELECT 100 + g, 0 FROM generate_series(1, 5) g;
	ROLLBACK;
}
step s2_begin_del
{
	BEGIN;
	DELETE FROM vac_stats_t WHERE id BETWEEN 8 AND 10;
}
step s2_begin_aborted_subxact_ins
{
	BEGIN;
	SAVEPOINT sp;
	INSERT INTO vac_stats_t SELECT 200 + g, 0 FROM generate_series(1, 5) g;
	ROLLBACK TO SAVEPOINT sp;
}
step s2_reset_single_and_del
{
	SELECT pg_stat_reset_single_table_counters('vac_stats_t'::regclass);
	DELETE FROM vac_stats_t WHERE id BETWEEN 3 AND 7;
	SELECT pg_stat_force_next_flush();
}
step s2_reset_db_and_del
{
	SELECT pg_stat_reset();
	DELETE FROM vac_stats_t WHERE id BETWEEN 3 AND 7;
	SELECT pg_stat_force_next_flush();
}
step s2_trunc_ins_unflushed
{
	-- Trailing BEGIN keeps the backend inside a transaction so it does not go
	-- idle outside a transaction and flush its pending TRUNCATE stats yet.
	BEGIN;
	TRUNCATE vac_stats_t;
	INSERT INTO vac_stats_t SELECT g, 0 FROM generate_series(1, 10) g;
	COMMIT;
	BEGIN;
}
step s2_create_fresh_unflushed
{
	-- Create an empty table without touching it so no shared stats entry is
	-- allocated before VACUUM pauses; trailing BEGIN suppresses idle flush.
	BEGIN;
	CREATE TABLE vac_stats_fresh (
		id int NOT NULL,
		val int NOT NULL
	) WITH (autovacuum_enabled = off);
	COMMIT;
	BEGIN;
}
step s2_populate_fresh_and_flush
{
	COMMIT;
	INSERT INTO vac_stats_fresh SELECT g, 0 FROM generate_series(1, 5) g;
	DELETE FROM vac_stats_fresh WHERE id <= 3;
	SELECT pg_stat_force_next_flush();
}
step s2_commit_flush
{
	COMMIT;
	SELECT pg_stat_force_next_flush();
}
step s2_flush
{
	SELECT pg_stat_force_next_flush();
}
step s2_wait_prunable
{
	CALL vac_stats_wait_prunable();
}
step s2_wakeup_after_scan
{
	SELECT injection_points_detach('vacuum-after-heap-scan');
	SELECT injection_points_wakeup('vacuum-after-heap-scan');
}
step s2_check
{
	SELECT n_dead_tup
	  FROM pg_stat_user_tables
	 WHERE relname = 'vac_stats_t';
}
step s2_check_fresh
{
	SELECT n_dead_tup
	  FROM pg_stat_user_tables
	 WHERE relname = 'vac_stats_fresh';
}

session s3
step s3_hold_snapshot
{
	BEGIN TRANSACTION ISOLATION LEVEL REPEATABLE READ;
	SELECT count(*) FROM vac_stats_t;
}
step s3_commit
{
	COMMIT;
}
step s3_check_no_stats_fresh
{
	SELECT pg_stat_have_stats('relation',
							  (SELECT oid FROM pg_database
								WHERE datname = current_database()),
							  'vac_stats_fresh'::regclass::oid::bigint)
		AS has_stats;
}

# 1. Post-scan concurrent DELETE is preserved (n_dead_tup = 5) and a
#    subsequent quiet VACUUM cleans it back to 0.
permutation
	s1_attach_after_scan
	s1_vac
	s2_del
	s2_wakeup_after_scan(s1_vac)
	s2_check
	s2_wait_prunable
	s1_vac
	s2_check

# 2. Post-scan concurrent UPDATE is preserved (n_dead_tup = 5).
permutation
	s1_attach_after_scan
	s1_vac
	s2_upd
	s2_wakeup_after_scan(s1_vac)
	s2_check

# 3. Post-scan aborted INSERT is preserved (n_dead_tup = 5) and cleared by a
#    subsequent quiet VACUUM.
permutation
	s1_attach_after_scan
	s1_vac
	s2_aborted_ins
	s2_flush
	s2_wakeup_after_scan(s1_vac)
	s2_check
	s2_wait_prunable
	s1_vac
	s2_check

# 4. HEAPTUPLE_DELETE_IN_PROGRESS scanned during phase I and committed/flushed
#    after phase I is preserved (n_dead_tup = 3).
permutation
	s2_begin_del
	s1_attach_after_scan
	s1_vac
	s2_commit_flush
	s2_wakeup_after_scan(s1_vac)
	s2_check

# 5. Nonzero VACUUM deadtuples (2 recently dead rows held by s3's snapshot)
#    plus a positive post-scan DELETE delta (+5) sums to 7.
permutation
	s3_hold_snapshot
	s2_del_held
	s1_attach_after_scan
	s1_vac
	s2_del
	s2_wakeup_after_scan(s1_vac)
	s2_check
	s3_commit

# 6. A negative post-scan dead_delta (from a delayed TRUNCATE flush: 4 -> 0)
#    must not reduce dead tuples that VACUUM directly observed (2 recently dead
#    rows).  Also passes without this patch; guards against subtracting negative
#    deltas.
permutation
	s2_trunc_ins_unflushed
	s3_hold_snapshot
	s1_del_two
	s1_attach_after_scan
	s1_vac
	s2_check
	s2_commit_flush
	s2_check
	s2_wakeup_after_scan(s1_vac)
	s2_check
	s3_commit

# 7. Mid-post-scan pg_stat_reset_single_table_counters() followed by DELETE
#    adds post-reset dead_tuples (5) on top of VACUUM's observed deadtuples (2),
#    producing 7 (distinguishing addition from replacement).
permutation
	s3_hold_snapshot
	s2_del_held
	s1_attach_after_scan
	s1_vac
	s2_reset_single_and_del
	s2_wakeup_after_scan(s1_vac)
	s2_check
	s3_commit

# 8. Mid-post-scan database-wide pg_stat_reset() followed by DELETE preserves
#    post-reset dead_tuples (5).
permutation
	s1_attach_after_scan
	s1_vac
	s2_reset_db_and_del
	s2_wakeup_after_scan(s1_vac)
	s2_check

# 9. Historical upward drift in n_dead_tup (aborted subxact flushed after
#    VACUUM already removed the dead rows) is reset cleanly to 0 by the next
#    quiet VACUUM.  Also passes without this patch; guards drift correction.
permutation
	s2_begin_aborted_subxact_ins
	s1_vac
	s2_commit_flush
	s2_check
	s1_vac
	s2_check

# 10. Table verified via pg_stat_have_stats() to have no shared entry while
#     VACUUM is paused at the post-scan boundary still preserves post-scan
#     DELETEs (n_dead_tup = 3).
permutation
	s2_create_fresh_unflushed
	s1_attach_after_scan
	s1_vac_fresh
	s3_check_no_stats_fresh
	s2_populate_fresh_and_flush
	s2_wakeup_after_scan(s1_vac_fresh)
	s2_check_fresh

# 11. VACUUM (INDEX_CLEANUP OFF) still preserves post-scan DELETEs (5).
permutation
	s1_attach_after_scan
	s1_vac_no_idx
	s2_del
	s2_wakeup_after_scan(s1_vac_no_idx)
	s2_check
