# Isolation tests for postgres_fdw's use_read_committed server option.
#
# When use_read_committed is enabled and the local transaction runs at
# READ COMMITTED isolation level, postgres_fdw opens a remote READ COMMITTED
# transaction and pins per-query snapshots via the pinned snapshot protocol.
# This file verifies cross-statement READ COMMITTED visibility, intra-query
# and cursor snapshot consistency, concurrent DML handling, savepoint
# rollback, and isolation-level / option boundaries.

setup
{
    -- Create two loopback servers: one with use_read_committed enabled and one
    -- with the default REPEATABLE READ behavior for side-by-side comparison.
    DO $d$
        BEGIN
            EXECUTE $$CREATE SERVER loopback FOREIGN DATA WRAPPER postgres_fdw
                OPTIONS (dbname '$$||current_database()||$$',
                         port '$$||current_setting('port')||$$',
                         use_read_committed 'true'
                )$$;
            EXECUTE $$CREATE SERVER loopback_default FOREIGN DATA WRAPPER postgres_fdw
                OPTIONS (dbname '$$||current_database()||$$',
                         port '$$||current_setting('port')||$$'
                )$$;
        END;
    $d$;
    CREATE USER MAPPING FOR PUBLIC SERVER loopback;
    CREATE USER MAPPING FOR PUBLIC SERVER loopback_default;

    -- Remote target table and foreign tables referencing it.
    CREATE TABLE r_t (id int PRIMARY KEY, val int);
    INSERT INTO r_t VALUES (1, 100), (2, 200);

    CREATE FOREIGN TABLE ft (id int, val int)
        SERVER loopback OPTIONS (table_name 'r_t');
    CREATE FOREIGN TABLE ft2 (id int, val int)
        SERVER loopback OPTIONS (table_name 'r_t');
    CREATE FOREIGN TABLE ft_default (id int, val int)
        SERVER loopback_default OPTIONS (table_name 'r_t');

    -- Local table joined with ft to force a non-direct (ctid-based) UPDATE.
    CREATE TABLE l_t (id int PRIMARY KEY, delta int);
    INSERT INTO l_t VALUES (1, 7);

    -- Blocks on an advisory lock held by s2 so that s2 can commit an update
    -- between two remote scans belonging to the same local query.
    CREATE FUNCTION wait_after_scan(int) RETURNS int
        LANGUAGE plpgsql VOLATILE AS $$
        BEGIN
            PERFORM pg_advisory_xact_lock(1, 2);
            RETURN $1;
        END;
        $$;
}

teardown
{
    DROP SERVER loopback_default CASCADE;
    DROP SERVER loopback CASCADE;
    DROP FUNCTION wait_after_scan(int);
    DROP TABLE l_t;
    DROP TABLE r_t;
}

# s1: main READ COMMITTED client accessing foreign tables.
session s1
step s1_begin { BEGIN ISOLATION LEVEL READ COMMITTED; }
step s1_select_1 { SELECT id, val FROM ft WHERE id = 1; }
step s1_select_default { SELECT id, val FROM ft_default WHERE id = 1; }
step s1_direct_upd_1 { UPDATE ft SET val = val + 5 WHERE id = 1 RETURNING id, val; }
# Joining with a local table prevents direct modify, exercising the
# ctid-based prepared UPDATE path (fresh remote snapshot).
step s1_nondirect_upd_join {
    UPDATE ft SET val = ft.val + l_t.delta
    FROM l_t
    WHERE ft.id = l_t.id AND ft.id = 1
    RETURNING ft.id, ft.val;
}
step s1_savepoint_rollback {
    SAVEPOINT sp1;
    UPDATE ft SET val = 555 WHERE id = 1 RETURNING id, val;
    ROLLBACK TO SAVEPOINT sp1;
}
# Two separate foreign scans in one query; wait_after_scan() pauses between
# the first and second scan so s2 can commit a concurrent update.
step s1_two_scans {
    SELECT id, val, wait_after_scan(id) FROM ft WHERE id = 1
    UNION ALL
    SELECT id, val, id FROM ft2 WHERE id = 1;
}
step s1_declare_c1 {
    DECLARE c1 CURSOR FOR
    SELECT id, val FROM ft WHERE id = 1
    UNION ALL
    SELECT id, val FROM ft2 WHERE id = 1;
}
step s1_declare_c2 {
    DECLARE c2 CURSOR FOR
    SELECT id, val FROM ft WHERE id = 1
    UNION ALL
    SELECT id, val FROM ft2 WHERE id = 1;
}
step s1_fetch_c1 { FETCH 1 FROM c1; }
step s1_fetch_c2 { FETCH 1 FROM c2; }
step s1_close_c1 { CLOSE c1; }
step s1_reject_pinned_snapshots_option {
    CREATE SERVER bad_qs FOREIGN DATA WRAPPER postgres_fdw
        OPTIONS (pinned_snapshots 'on');
}
step s1_commit { COMMIT; }

# s2: concurrent session modifying the remote base table r_t directly.
session s2
step s2_begin { BEGIN ISOLATION LEVEL READ COMMITTED; }
step s2_upd_1_200 { UPDATE r_t SET val = 200 WHERE id = 1; }
step s2_upd_1_300 { UPDATE r_t SET val = 300 WHERE id = 1; }
step s2_lock_first_scan { SELECT pg_advisory_xact_lock(1, 2); }
step s2_commit { COMMIT; }
# The (*) markers let isolationtester proceed while postgres_fdw blocks on a
# separate backend.  Wait until that backend is blocked on our transaction lock
# before committing, ensuring the remote UPDATE actually waits and re-evaluates.
step s2_wait_commit {
    DO $$
    BEGIN
        WHILE NOT EXISTS (
            SELECT FROM pg_locks
            WHERE locktype = 'transactionid'
              AND transactionid = pg_current_xact_id()::xid
              AND NOT granted
        ) LOOP
            PERFORM pg_sleep(0.01);
        END LOOP;
    END;
    $$;
    COMMIT;
}

# s_rr: REPEATABLE READ client verifying that use_read_committed does not
# relax isolation when the local transaction uses a transaction snapshot.
session s_rr
step s_rr_begin { BEGIN ISOLATION LEVEL REPEATABLE READ; }
step s_rr_select_1 { SELECT id, val FROM ft WHERE id = 1; }
step s_rr_upd_1 { UPDATE ft SET val = val + 1 WHERE id = 1 RETURNING id, val; }
step s_rr_rollback { ROLLBACK; }

# 1. Cross-statement visibility: after s2 commits val = 200, ft_default
#    still sees 100 (REPEATABLE READ), while ft sees 200 (READ COMMITTED).
permutation s1_begin s1_select_default s1_select_1 s2_upd_1_200 s1_select_default s1_select_1 s1_commit

# 2. Intra-query snapshot consistency: both UNION ALL branches in s1_two_scans
#    reuse the same pinned snapshot and see 100 despite s2 committing 200
#    between the two scans.
permutation s1_begin s2_begin s2_lock_first_scan s1_two_scans s2_upd_1_200 s2_commit s1_commit

# 3. Cursor snapshot retention: a cursor's second FETCH (from the second
#    UNION ALL branch) still sees 100 after s2 commits 200.
permutation s1_begin s1_declare_c1 s1_fetch_c1 s2_upd_1_200 s1_fetch_c1 s1_commit

# 4. Multiple interleaved cursors: c1 (opened before s2's update) and c2
#    (opened after) each retain their own pinned snapshot (100 vs 200).
permutation s1_begin s1_declare_c1 s1_fetch_c1 s2_upd_1_200 s1_declare_c2 s1_fetch_c2 s1_fetch_c1 s1_close_c1 s1_fetch_c2 s1_commit

# 5. Concurrent direct UPDATE: s1 blocks on s2's row lock, then re-evaluates
#    on the newly committed row (200 + 5 = 205) without a serialization error.
permutation s1_begin s1_select_1 s2_begin s2_upd_1_200 s1_direct_upd_1(*) s2_wait_commit s1_commit

# 6. Concurrent non-direct UPDATE (join with local table): s1 blocks on s2's
#    row lock, then updates the newly committed row (300 + 7 = 307).
permutation s1_begin s1_select_1 s2_begin s2_upd_1_300 s1_nondirect_upd_join(*) s2_wait_commit s1_commit

# 7. Savepoint rollback: rolling back a subtransaction preserves READ COMMITTED
#    behavior, so the subsequent UPDATE sees s2's committed 200 (200 + 5 = 205).
permutation s1_begin s1_select_1 s1_savepoint_rollback s2_upd_1_200 s1_direct_upd_1 s1_commit

# 8. Local REPEATABLE READ: even with use_read_committed = true, a local
#    REPEATABLE READ transaction still uses remote REPEATABLE READ and fails
#    with a serialization error on concurrent update.
permutation s_rr_begin s_rr_select_1 s2_upd_1_200 s_rr_upd_1 s_rr_rollback

# 9. Option validation: the internal pinned_snapshots libpq option must not
#    be exposed as a user-configurable foreign server option.
permutation s1_reject_pinned_snapshots_option
