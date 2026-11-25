# Test that a backend that starts listening while another transaction is
# committing a notification on the same channel receives it.
#
# LISTEN starts reading the queue at its global tail, relying on the tail
# not having advanced past the notifications of transactions that have not
# committed yet.  Listening backends don't hold the tail back here: in this
# test nobody is listening yet when the tail is advanced.
#
# Session n1 sends a notification and is then held in the middle of its
# commit, after its WAL record is flushed but before it is marked committed
# in CLOG, by the "commit-before-clog-update" injection point.  Meanwhile
# session n2 advances the tail with pg_notification_queue_usage(), and the
# listener starts listening.  The listener's LISTEN has committed before
# n1's commit completes, so it must receive n1's notification.
#
# A writer that commits enough notifications advances the tail too.  With
# pg_notify(..., false) it doesn't wait for n1 to finish committing, so it
# can do that while n1 is held.  It can even fill the queue up, since n1's
# notification holds the tail back.  Once n1 has committed, the next writer
# that finds the queue full must advance the tail and succeed.

setup
{
	CREATE EXTENSION injection_points;
	CREATE TABLE notify_tail_tab (i int);
}

teardown
{
	DROP TABLE notify_tail_tab;
	DROP EXTENSION injection_points;
}

session listener
step l_listen	{ LISTEN ch_a; }
step l_check	{ SELECT 1 AS x; }
teardown		{ UNLISTEN *; }

# n1 writes to a table so that its commit has to flush WAL, which is where
# the injection point is.
session n1
setup
{
	SELECT injection_points_set_local();
	SELECT injection_points_attach('commit-before-clog-update', 'wait');
}
step n1_notify
{
	INSERT INTO notify_tail_tab VALUES (1);
	NOTIFY ch_a, 'from n1';
}
step n1_unordered
{
	INSERT INTO notify_tail_tab VALUES (1);
	SELECT pg_notify('ch_a', 'from n1', false);
}
# Empty step, run right after the wakeup: it can't start until n1's commit
# has completed, so n1 has signaled the listener before l_check runs.
step n1_noop	{ }
teardown
{
	SELECT injection_points_detach('commit-before-clog-update');
}

session n2
setup
{
	-- suppress the queue fill warning
	SET client_min_messages = error;
}
step n2_usage	{ SELECT pg_notification_queue_usage() >= 0 AS ok; }
# More than QUEUE_CLEANUP_DELAY pages, so n2's commit advances the tail.
step n2_large
{
	SELECT count(pg_notify('ch_b', lpad(g::text, 7000, 'x'), false))
	  FROM generate_series(1, 8) g;
}
# One notification per page, until the queue is full.
step n2_fill
{
	DO $$
	BEGIN
		FOR i IN 1..1000 LOOP
			PERFORM pg_notify('ch_b', repeat('x', 7000), false);
			COMMIT;
		END LOOP;
	END
	$$;
}
step n2_notify	{ NOTIFY ch_b, 'after'; }

session wakeup
step w_wakeup	{ SELECT injection_points_wakeup('commit-before-clog-update'); }

permutation n1_notify n2_usage l_listen w_wakeup n1_noop l_check
permutation n1_unordered n2_large l_listen w_wakeup n1_noop l_check
permutation n1_notify n2_fill w_wakeup n1_noop n2_notify n2_usage
