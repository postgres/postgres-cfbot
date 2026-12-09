# Test that catalog cache invalidation messages are distributed to ongoing
# transactions, ensuring they can access the updated catalog content after
# processing these messages.
setup
{
    SELECT 'init' FROM pg_create_logical_replication_slot('isolation_slot', 'pgoutput');
    CREATE TABLE tbl1(val1 integer, val2 integer);
    CREATE PUBLICATION pub;
}

teardown
{
    DROP TABLE tbl1;
    DROP PUBLICATION pub;
    SELECT 'stop' FROM pg_drop_replication_slot('isolation_slot');
}

session "s1"
setup { SET synchronous_commit=on; }

step "s1_begin" { BEGIN; }
step "s1_txid" { SELECT pg_current_xact_id() IS NULL; }
step "s1_insert_tbl1" { INSERT INTO tbl1 (val1, val2) VALUES (1, 1); }
step "s1_subxact_insert_tbl1" { SAVEPOINT sp1; INSERT INTO tbl1 (val1, val2) VALUES (1, 1); RELEASE SAVEPOINT sp1; }
step "s1_insert_many_tbl1" { INSERT INTO tbl1 (val1, val2) SELECT g, g FROM generate_series(1, 1500) g; }
step "s1_alter_pub_add_tbl" { ALTER PUBLICATION pub ADD TABLE tbl1; }
step "s1_commit" { COMMIT; }
step "s1_prepare" { PREPARE TRANSACTION 'inval_dist_prep'; }
step "s1_commit_prepared" { COMMIT PREPARED 'inval_dist_prep'; }

session "s2"
setup { SET synchronous_commit=on; }

step "s2_recreate_twophase_slot" { SELECT 'drop' FROM pg_drop_replication_slot('isolation_slot'); }
step "s2_init_twophase_slot" { SELECT 'init' FROM pg_create_logical_replication_slot('isolation_slot', 'pgoutput', false, true); }
step "s2_alter_pub_add_tbl" { ALTER PUBLICATION pub ADD TABLE tbl1; }
step "s2_alter_pub_drop_tbl" { ALTER PUBLICATION pub DROP TABLE tbl1; }
step "s2_get_binary_changes" { SELECT count(data) FROM pg_logical_slot_get_binary_changes('isolation_slot', NULL, NULL, 'proto_version', '4', 'publication_names', 'pub') WHERE get_byte(data, 0) = 73; }
step "s2_get_stream_changes" { SELECT count(data) FROM pg_logical_slot_get_binary_changes('isolation_slot', NULL, NULL, 'proto_version', '4', 'publication_names', 'pub', 'streaming', 'on') WHERE get_byte(data, 0) = 73; }

session "s3"
setup { SET synchronous_commit=on; }
step "s3_begin" { BEGIN; }
step "s3_txid" { SELECT pg_current_xact_id() IS NULL; }
step "s3_insert_tbl1" { INSERT INTO tbl1 (val1, val2) VALUES (2, 2); }
step "s3_commit" { COMMIT; }

# Expect to get one insert change. LOGICAL_REP_MSG_INSERT = 'I'
permutation "s1_insert_tbl1" "s1_begin" "s1_insert_tbl1" "s2_alter_pub_add_tbl" "s1_commit" "s1_insert_tbl1" "s2_get_binary_changes"

# Expect to get one insert change with LOGICAL_REP_MSG_INSERT = 'I' from
# the second "s1_insert_tbl1" executed after adding the table tbl1 to the
# publication in "s2_alter_pub_add_tbl".
permutation "s1_begin" "s1_insert_tbl1" "s3_begin" "s3_insert_tbl1" "s2_alter_pub_add_tbl" "s1_insert_tbl1" "s1_commit" "s3_commit" "s2_get_binary_changes"

# Intervening commit s3 after ALTER PUBLICATION ADD TABLE must not cause s1's
# earlier pre-ALTER insert to be published. Expect count = 1 (s3 only).
permutation "s1_begin" "s1_insert_tbl1" "s2_alter_pub_add_tbl" "s3_insert_tbl1" "s1_commit" "s2_get_binary_changes"

# Intervening commit s3 after ALTER PUBLICATION DROP TABLE must not cause s1's
# earlier pre-ALTER insert to be dropped. Expect count = 1 (s1 only).
permutation "s2_alter_pub_add_tbl" "s1_begin" "s1_insert_tbl1" "s2_alter_pub_drop_tbl" "s3_insert_tbl1" "s1_commit" "s2_get_binary_changes"

# Same when s1's only pre-ALTER change happened inside a subtransaction.
# Expect count = 1 (s1's subtransaction insert only).
permutation "s2_alter_pub_add_tbl" "s1_begin" "s1_subxact_insert_tbl1" "s2_alter_pub_drop_tbl" "s3_insert_tbl1" "s1_commit" "s2_get_binary_changes"

# Same for a prepared transaction decoded at COMMIT PREPARED (two_phase = off).
# Expect count = 1 (s1 only).
permutation "s2_alter_pub_add_tbl" "s1_begin" "s1_insert_tbl1" "s1_prepare" "s2_alter_pub_drop_tbl" "s3_insert_tbl1" "s1_commit_prepared" "s2_get_binary_changes"

# Same when decoding of a prepared transaction was skipped at prepare time
# (two_phase = on, prepared before snapshot became consistent), verifying both
# that an intervening s3 commit does not hide s1's insert and that s1's replay
# does not expose a subsequent post-DROP insert from s3. Expect count = 1.
permutation "s2_alter_pub_add_tbl" "s2_recreate_twophase_slot" "s1_begin" "s1_txid" "s2_init_twophase_slot" "s3_begin" "s3_txid" "s1_commit" "s1_begin" "s1_insert_tbl1" "s1_prepare" "s3_commit" "s2_alter_pub_drop_tbl" "s3_insert_tbl1" "s1_commit_prepared" "s3_insert_tbl1" "s2_get_binary_changes"

# Streaming transaction spanning ALTER PUBLICATION DROP TABLE with an
# intervening commit s3; all 1500 pre-DROP inserts must be streamed and the
# post-DROP insert excluded. Expect count = 1500.
permutation "s2_alter_pub_add_tbl" "s1_begin" "s1_insert_many_tbl1" "s2_alter_pub_drop_tbl" "s3_insert_tbl1" "s1_insert_tbl1" "s1_commit" "s2_get_stream_changes"

# Streaming transaction executing its own ALTER PUBLICATION ADD TABLE with an
# intervening commit s3 before s1's final insert; all 1501 inserts of s1 must
# be streamed (and s3's excluded). Expect count = 1501.
permutation "s1_begin" "s1_alter_pub_add_tbl" "s1_insert_many_tbl1" "s3_insert_tbl1" "s1_insert_tbl1" "s1_commit" "s2_get_stream_changes"
