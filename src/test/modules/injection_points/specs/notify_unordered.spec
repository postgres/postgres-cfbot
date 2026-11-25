# Test LISTEN/NOTIFY with notifications sent without commit ordering, that
# is, with pg_notify(channel, payload, false).
#
# Session n1 sends a notification on channel ch_a and is then held in the
# middle of its commit, after its WAL record is flushed but before it is
# marked committed in CLOG, by the "commit-before-clog-update" injection
# point.  Meanwhile session n2 sends a notification on channel ch_b.  The
# listener listens only on ch_b.
#
# Ordered writers serialize on a lock that n1 holds until its commit is
# done, so with ordered notifications on both sides n2 has to wait for n1.
# If either side is unordered, n2 does not wait, and its entry lands in the
# queue after n1's uncommitted one.  The listener is woken by n2 but stops
# reading at n1's entry, so it can't deliver n2's notification until n1 has
# committed.  When n1 commits, it must wake the listener again, rather than
# just moving its queue position past n1's entries (which the listener is
# not interested in), or n2's notification would never be delivered.
#
# The same applies when n1 aborts after its entries are in the queue, which
# happens when its serializable transaction fails the serialization check
# at commit.  The "notify-after-queue-insert" injection point holds n1
# after its entries are queued but before that check.  And it applies
# when n1 finishes while the listener is still reading, after it took the
# snapshot that shows n1 as running: the "notify-read-after-snapshot"
# injection point holds the listener there.

setup
{
	CREATE EXTENSION injection_points;
	CREATE TABLE notify_unordered_tab (i int);
	CREATE TABLE notify_unordered_ssi (k int PRIMARY KEY, v int);
	INSERT INTO notify_unordered_ssi VALUES (1, 0), (2, 0);
}

teardown
{
	DROP TABLE notify_unordered_tab;
	DROP TABLE notify_unordered_ssi;
	DROP EXTENSION injection_points;
}

session listener
step l_listen	{ LISTEN ch_b; }
step l_check	{ SELECT 1 AS x; }
# Hold the listener's next read of the queue right after it has taken its
# snapshot.  The listener reads while it is idle, so the wakeup session
# waits for it to get there, and later releases it.
step l_hold_read
{
	SELECT injection_points_set_local();
	SELECT injection_points_attach('notify-read-after-snapshot', 'wait');
}
teardown		{ UNLISTEN *; }

# n1 writes to a table so that its commit has to flush WAL, which is where
# the injection point is.
session n1
setup
{
	SELECT injection_points_set_local();
	SELECT injection_points_attach('commit-before-clog-update', 'wait');
}
step n1_unordered
{
	INSERT INTO notify_unordered_tab VALUES (1);
	SELECT pg_notify('ch_a', 'from n1', false);
}
step n1_ordered
{
	INSERT INTO notify_unordered_tab VALUES (1);
	NOTIFY ch_a, 'from n1';
}
# Empty step, run right after the wakeup: it can't start until n1's commit
# has completed, and the next step can't start until it has run.  So n1 has
# finished committing, and signaled the listener, before l_check runs.
# Hold n1's commit right after its entries are queued.  Only some
# permutations use this, so the wakeup session detaches it again.
step n1_hold_queued
{
	SELECT injection_points_attach('notify-after-queue-insert', 'wait');
}
# n1_ssi and n3_ssi form a write skew: n3 commits first, so n1 fails the
# serialization check when it commits, after its entries are in the queue.
step n1_ssi
{
	BEGIN ISOLATION LEVEL SERIALIZABLE;
	UPDATE notify_unordered_ssi
	  SET v = (SELECT v FROM notify_unordered_ssi WHERE k = 1) + 1 WHERE k = 2;
	SELECT pg_notify('ch_a', 'from n1', false);
}
step n1_commit	{ COMMIT; }
step n1_noop	{ }
teardown
{
	SELECT injection_points_detach('commit-before-clog-update');
}

session n2
step n2_unordered	{ SELECT pg_notify('ch_b', 'from n2', false); }
step n2_ordered		{ NOTIFY ch_b, 'from n2'; }
# Same idea as n1_noop, for when n2 is the step that waits for n1.
step n2_noop		{ }

session n3
step n3_ssi
{
	BEGIN ISOLATION LEVEL SERIALIZABLE;
	UPDATE notify_unordered_ssi
	  SET v = (SELECT v FROM notify_unordered_ssi WHERE k = 2) + 1 WHERE k = 1;
	COMMIT;
}

session wakeup
step w_wakeup	{ SELECT injection_points_wakeup('commit-before-clog-update'); }
step w_wakeup_queued
{
	SELECT injection_points_detach('notify-after-queue-insert');
	SELECT injection_points_wakeup('notify-after-queue-insert');
}
step w_wait_read
{
	DO $$
	BEGIN
		WHILE NOT EXISTS (SELECT 1 FROM pg_stat_activity
						  WHERE wait_event_type = 'InjectionPoint' AND
								wait_event = 'notify-read-after-snapshot')
		LOOP
			PERFORM pg_sleep(0.01);
			PERFORM pg_stat_clear_snapshot();
		END LOOP;
	END
	$$;
}
# Detach first, so that the listener isn't held again on its next read.
# Then wait until it has left the injection point, so that its next step
# isn't reported as waiting.
step w_release_read
{
	SELECT injection_points_detach('notify-read-after-snapshot');
	SELECT injection_points_wakeup('notify-read-after-snapshot');
	DO $$
	BEGIN
		WHILE EXISTS (SELECT 1 FROM pg_stat_activity
					  WHERE wait_event_type = 'InjectionPoint' AND
							wait_event = 'notify-read-after-snapshot')
		LOOP
			PERFORM pg_sleep(0.01);
			PERFORM pg_stat_clear_snapshot();
		END LOOP;
	END
	$$;
}

# Both unordered: n2 doesn't wait for n1.  Nothing can be delivered until n1
# has committed; after that, n2's notification must arrive.
permutation l_listen n1_unordered n2_unordered l_check w_wakeup n1_noop l_check

# Both ordered: n2 waits for n1, as before.  n2 can get the lock before n1
# has finished committing, so the marker keeps their completions in order.
permutation l_listen n1_ordered n2_ordered(n1_ordered) w_wakeup n2_noop l_check

# Unordered n2 doesn't wait for ordered n1.
permutation l_listen n1_ordered n2_unordered l_check w_wakeup n1_noop l_check

# Ordered n2 doesn't wait for unordered n1, which doesn't take the lock.
permutation l_listen n1_unordered n2_ordered l_check w_wakeup n1_noop l_check

# n1 aborts after the listener has stopped at its entries.  The abort must
# wake the listener, so that it reads past n1's entries to n2's.
permutation l_listen n1_hold_queued n1_ssi n3_ssi n1_commit n2_unordered l_check w_wakeup_queued n1_noop l_check

# n1 commits while the listener is reading with a snapshot that shows n1 as
# running.  The listener will stop at n1's entries, so n1 must wake it.
permutation l_listen l_hold_read n1_unordered n2_unordered w_wait_read w_wakeup n1_noop w_release_read l_check

# The same with n1 aborting while the listener is reading.
permutation l_listen l_hold_read n1_hold_queued n1_ssi n3_ssi n1_commit n2_unordered w_wait_read w_wakeup_queued n1_noop w_release_read l_check
