# Test progress reporting of subcommands.
setup
{
        CREATE EXTENSION injection_points;
        CREATE TABLE progress_test(i int primary key);
}

teardown
{
        DROP TABLE progress_test;
        DROP EXTENSION injection_points;
}

session s1
setup
{
        SELECT injection_points_set_local();
}
# REINDEX is suitable because it reports progress itself and it also runs
# another progress reporting command (CREATE INDEX).
step reindex_wait
{
        SELECT injection_points_attach('progress-end-command-nested', 'wait');
        REINDEX TABLE progress_test;
}

session s2
step check
{
        SELECT command FROM pg_stat_progress_create_index;
        SELECT command FROM pg_stat_progress_reindex_table;
}
step wakeup
{
        SELECT injection_points_wakeup('progress-end-command-nested');
}

session s3
setup
{
        SELECT injection_points_set_local();
}
step reindex_error
{
        SELECT injection_points_attach('progress-update-param-nested', 'error');
        REINDEX TABLE progress_test;
}

session s4
step check_error
{
        SELECT command FROM pg_stat_progress_create_index;
        SELECT command FROM pg_stat_progress_reindex_table;
}


# Wait just before ending the subcommand's progress reporting and check that
# it's the index creation. Also check that the parent command is visible.
permutation
reindex_wait
check
wakeup

# If a subcommand ends up with ERROR, the backend's progress reporting state
# must be cleaned up properly.
permutation
reindex_error
check_error
