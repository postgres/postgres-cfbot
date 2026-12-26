# Runtime partition pruning must not affect tuple routing while a
# destination partition is pending detach.

# Keep two scannable partitions after p1 is marked pending detach, so
# the subquery form can still generate a plan with runtime pruning.
setup
{
  CREATE TABLE detach_route (a int) PARTITION BY LIST (a);
  CREATE TABLE detach_route_p0 PARTITION OF detach_route FOR VALUES IN (0);
  CREATE TABLE detach_route_p1 PARTITION OF detach_route FOR VALUES IN (1);
  CREATE TABLE detach_route_p2 PARTITION OF detach_route FOR VALUES IN (2);
  INSERT INTO detach_route VALUES (0);
}

teardown
{
  DROP TABLE detach_route;
  DROP TABLE detach_route_p1;
}

session locker
step lock_parent { BEGIN; LOCK TABLE ONLY detach_route IN ACCESS SHARE MODE; }
step unlock_parent { COMMIT; }

session detacher
step detach { ALTER TABLE detach_route DETACH PARTITION detach_route_p1 CONCURRENTLY; }

session writer
setup { SET default_transaction_isolation TO 'read committed'; }
# Both updates match the row in p0 and try to move it to p1.
# The constant is available at plan time.  The subquery uses an InitPlan
# parameter and exercises runtime pruning.  Both should fail at routing.
step update_const { UPDATE detach_route SET a = 1 WHERE a = 0 RETURNING tableoid::regclass, a; }
step update_subquery { UPDATE detach_route SET a = 1 WHERE a = (SELECT 0) RETURNING tableoid::regclass, a; }
# Verify that the failed updates left the source row in p0 and p1 empty.
step check_rows { SELECT a FROM detach_route_p0; SELECT a FROM detach_route_p1; }

# The parent lock is compatible with the first detach transaction.
# After that transaction commits, the detacher waits for the locker.
# Run the updates in a separate session while p1 is still pending detach.
permutation lock_parent detach update_const update_subquery check_rows unlock_parent
