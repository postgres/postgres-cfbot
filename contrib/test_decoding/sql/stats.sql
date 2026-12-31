-- predictability
SET synchronous_commit = on;

SELECT 'init' FROM
    pg_create_logical_replication_slot('regression_slot_stats1', 'test_decoding') s1,
    pg_create_logical_replication_slot('regression_slot_stats2', 'test_decoding') s2,
    pg_create_logical_replication_slot('regression_slot_stats3', 'test_decoding') s3;

CREATE TABLE stats_test(data text);

-- non-spilled xact
SET logical_decoding_work_mem to '64MB';
INSERT INTO stats_test values(1);
SELECT count(*) FROM pg_logical_slot_get_changes('regression_slot_stats1', NULL, NULL, 'skip-empty-xacts', '1');
SELECT count(*) FROM pg_logical_slot_get_changes('regression_slot_stats2', NULL, NULL, 'skip-empty-xacts', '1');
SELECT count(*) FROM pg_logical_slot_get_changes('regression_slot_stats3', NULL, NULL, 'skip-empty-xacts', '1');
SELECT pg_stat_force_next_flush();
SELECT slot_name, spill_txns = 0 AS spill_txns, spill_count = 0 AS spill_count, total_txns > 0 AS total_txns, total_bytes > 0 AS total_bytes, mem_exceeded_count = 0 AS mem_exceeded_count, aborted_txns = 0 AS aborted_txns, aborted_bytes = 0 AS aborted_bytes FROM pg_stat_replication_slots ORDER BY slot_name;
RESET logical_decoding_work_mem;

-- reset stats for one slot, others should be unaffected
SELECT pg_stat_reset_replication_slot('regression_slot_stats1');
SELECT slot_name, spill_txns = 0 AS spill_txns, spill_count = 0 AS spill_count, total_txns > 0 AS total_txns, total_bytes > 0 AS total_bytes, mem_exceeded_count = 0 AS mem_exceeded_count, aborted_txns = 0 AS aborted_txns, aborted_bytes = 0 AS aborted_bytes FROM pg_stat_replication_slots ORDER BY slot_name;

-- reset stats for all slots
SELECT pg_stat_reset_replication_slot(NULL);
SELECT slot_name, spill_txns = 0 AS spill_txns, spill_count = 0 AS spill_count, total_txns > 0 AS total_txns, total_bytes > 0 AS total_bytes, mem_exceeded_count = 0 AS mem_exceeded_count, aborted_txns = 0 AS aborted_txns, aborted_bytes = 0 AS aborted_bytes FROM pg_stat_replication_slots ORDER BY slot_name;

-- verify accessing/resetting stats for non-existent slot does something reasonable
SELECT * FROM pg_stat_get_replication_slot('do-not-exist');
SELECT pg_stat_reset_replication_slot('do-not-exist');
SELECT * FROM pg_stat_get_replication_slot('do-not-exist');

-- spilling the xact
BEGIN;
INSERT INTO stats_test SELECT 'serialize-topbig--1:'||g.i FROM generate_series(1, 5000) g(i);
COMMIT;
SELECT count(*) FROM pg_logical_slot_peek_changes('regression_slot_stats1', NULL, NULL, 'skip-empty-xacts', '1');

-- Check stats. We can't test the exact stats count as that can vary if any
-- background transaction (say by autovacuum) happens in parallel to the main
-- transaction.
SELECT pg_stat_force_next_flush();
SELECT slot_name, spill_txns > 0 AS spill_txns, spill_count > 0 AS spill_count, mem_exceeded_count > 0 AS mem_exceeded_count FROM pg_stat_replication_slots;

-- Ensure stats can be repeatedly accessed using the same stats snapshot. See
-- https://postgr.es/m/20210317230447.c7uc4g3vbs4wi32i%40alap3.anarazel.de
BEGIN;
SELECT slot_name FROM pg_stat_replication_slots;
SELECT slot_name FROM pg_stat_replication_slots;
COMMIT;


SELECT 'init' FROM pg_create_logical_replication_slot('regression_slot_stats4_twophase', 'test_decoding', false, true) s4;

-- The INSERT changes are large enough to be spilled but will not be, because
-- the transaction is aborted. The logical decoding skips collecting further
-- changes too. The transaction is prepared to make sure the decoding processes
-- the aborted transaction.
BEGIN;
INSERT INTO stats_test SELECT 'serialize-toobig--1:'||g.i FROM generate_series(1, 5000) g(i);
PREPARE TRANSACTION 'test1_abort';
ROLLBACK PREPARED 'test1_abort';
SELECT count(*) FROM pg_logical_slot_get_changes('regression_slot_stats4_twophase', NULL, NULL, 'include-xids', '0', 'skip-empty-xacts', '1');

-- Verify that the decoding doesn't spill already-aborted transaction's changes.
-- Given that there is no concurrent activities that are capturable by logical decoding,
-- mem_exceeded_count should theoretically be 1 but we check if >0 here since it's
-- more flexible for potential future changes and adequate for the testing purpose.
SELECT pg_stat_force_next_flush();
SELECT slot_name, spill_txns, spill_count, mem_exceeded_count > 0 AS mem_exceeded_count, aborted_txns > 0 AS aborted_txns, aborted_bytes > 0 AS aborted_bytes FROM pg_stat_replication_slots WHERE slot_name = 'regression_slot_stats4_twophase';

-- aborted transaction stats (reuse regression_slot_stats3)
SET logical_decoding_work_mem = '64MB';
SELECT count(*) > 0 FROM pg_logical_slot_get_changes('regression_slot_stats3', NULL, NULL, 'skip-empty-xacts', '1');
SELECT pg_stat_reset_replication_slot('regression_slot_stats3');

-- rollback with no decodable changes (DDL only) should not bump aborted stats
BEGIN;
CREATE TABLE stats_ddl_abort(data text);
ROLLBACK;
INSERT INTO stats_test VALUES ('flush-ddl-abort');
SELECT count(*) FROM pg_logical_slot_get_changes('regression_slot_stats3', NULL, NULL, 'skip-empty-xacts', '1');
SELECT pg_stat_force_next_flush();
SELECT slot_name, aborted_txns = 0 AS aborted_txns, aborted_bytes = 0 AS aborted_bytes FROM pg_stat_replication_slots WHERE slot_name = 'regression_slot_stats3';

-- in-memory rollback (CHECKPOINT flushes the ABORT record without a committed xact)
SELECT pg_stat_reset_replication_slot('regression_slot_stats3');
BEGIN;
INSERT INTO stats_test VALUES ('abort-in-mem');
ROLLBACK;
CHECKPOINT;
SELECT count(*) FROM pg_logical_slot_get_changes('regression_slot_stats3', NULL, NULL, 'skip-empty-xacts', '1');
SELECT pg_stat_force_next_flush();
SELECT slot_name, spill_txns = 0 AS spill_txns, total_txns = 0 AS total_txns, aborted_txns, aborted_bytes > 0 AS aborted_bytes FROM pg_stat_replication_slots WHERE slot_name = 'regression_slot_stats3';

-- reset clears aborted stats
SELECT pg_stat_reset_replication_slot('regression_slot_stats3');
SELECT slot_name, aborted_txns = 0 AS aborted_txns, aborted_bytes = 0 AS aborted_bytes FROM pg_stat_replication_slots WHERE slot_name = 'regression_slot_stats3';

-- savepoint rollback inside committed xact bumps both total and aborted stats
BEGIN;
INSERT INTO stats_test VALUES ('top-commit');
SAVEPOINT s1;
INSERT INTO stats_test VALUES ('sub-abort');
ROLLBACK TO SAVEPOINT s1;
COMMIT;
SELECT count(*) FROM pg_logical_slot_get_changes('regression_slot_stats3', NULL, NULL, 'skip-empty-xacts', '1');
SELECT pg_stat_force_next_flush();
SELECT slot_name, total_txns > 0 AS total_txns, aborted_txns, aborted_bytes > 0 AS aborted_bytes FROM pg_stat_replication_slots WHERE slot_name = 'regression_slot_stats3';

-- stopping decoding after early abort discard but before ABORT must not
-- double-count when resumed, and must match an identical in-memory rollback
SELECT pg_stat_reset_replication_slot('regression_slot_stats3');
BEGIN;
INSERT INTO stats_test SELECT repeat('x', 100) FROM generate_series(1, 1000);
ROLLBACK;
CHECKPOINT;
SELECT count(*) FROM pg_logical_slot_get_changes('regression_slot_stats3', NULL, NULL, 'skip-empty-xacts', '1');
SELECT pg_stat_force_next_flush();
SELECT aborted_bytes AS expected_aborted_bytes FROM pg_stat_replication_slots WHERE slot_name = 'regression_slot_stats3' \gset
SELECT slot_name, aborted_txns, aborted_bytes > 0 AS aborted_bytes FROM pg_stat_replication_slots WHERE slot_name = 'regression_slot_stats3';

SELECT pg_stat_reset_replication_slot('regression_slot_stats3');
RESET logical_decoding_work_mem;
BEGIN;
INSERT INTO stats_test SELECT repeat('x', 100) FROM generate_series(1, 1000);
SELECT pg_current_wal_insert_lsn() AS mid_lsn \gset
ROLLBACK;
CHECKPOINT;
SELECT count(*) FROM pg_logical_slot_get_changes('regression_slot_stats3', :'mid_lsn', NULL, 'skip-empty-xacts', '1');
SELECT pg_stat_force_next_flush();
SELECT slot_name, spill_txns, mem_exceeded_count > 0 AS mem_exceeded_count, aborted_txns, aborted_bytes FROM pg_stat_replication_slots WHERE slot_name = 'regression_slot_stats3';
SELECT count(*) FROM pg_logical_slot_get_changes('regression_slot_stats3', NULL, NULL, 'skip-empty-xacts', '1');
SELECT pg_stat_force_next_flush();
SELECT slot_name, spill_txns, aborted_txns, aborted_bytes = :expected_aborted_bytes AS exact_aborted_bytes FROM pg_stat_replication_slots WHERE slot_name = 'regression_slot_stats3';

-- spilled-then-aborted xact (immediate mode forces spilling before abort)
SELECT pg_stat_reset_replication_slot('regression_slot_stats3');
SET debug_logical_replication_streaming = 'immediate';
BEGIN;
INSERT INTO stats_test SELECT 'abort-spill-' || g.i FROM generate_series(1, 50) g(i);
ROLLBACK;
INSERT INTO stats_test VALUES ('flush-abort-spill');
SELECT count(*) FROM pg_logical_slot_get_changes('regression_slot_stats3', NULL, NULL, 'skip-empty-xacts', '1');
SELECT pg_stat_force_next_flush();
SELECT slot_name, spill_txns > 0 AS spill_txns, aborted_txns, aborted_bytes > 0 AS aborted_bytes FROM pg_stat_replication_slots WHERE slot_name = 'regression_slot_stats3';

-- streamed-then-aborted xact
SELECT pg_stat_reset_replication_slot('regression_slot_stats3');
BEGIN;
INSERT INTO stats_test SELECT 'abort-stream-' || g.i FROM generate_series(1, 50) g(i);
ROLLBACK;
INSERT INTO stats_test VALUES ('flush-abort-stream');
SELECT count(*) FROM pg_logical_slot_get_changes('regression_slot_stats3', NULL, NULL, 'stream-changes', '1', 'skip-empty-xacts', '1');
SELECT pg_stat_force_next_flush();
SELECT slot_name, stream_txns > 0 AS stream_txns, aborted_txns, aborted_bytes > 0 AS aborted_bytes FROM pg_stat_replication_slots WHERE slot_name = 'regression_slot_stats3';
RESET debug_logical_replication_streaming;

DROP TABLE stats_test;
SELECT pg_drop_replication_slot('regression_slot_stats1'),
    pg_drop_replication_slot('regression_slot_stats2'),
    pg_drop_replication_slot('regression_slot_stats3'),
    pg_drop_replication_slot('regression_slot_stats4_twophase');
