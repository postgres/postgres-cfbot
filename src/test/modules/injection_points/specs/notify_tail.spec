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
# Empty step, run right after the wakeup: it can't start until n1's commit
# has completed, so n1 has signaled the listener before l_check runs.
step n1_noop	{ }
teardown
{
	SELECT injection_points_detach('commit-before-clog-update');
}

session n2
step n2_usage	{ SELECT pg_notification_queue_usage() >= 0 AS ok; }

session wakeup
step w_wakeup	{ SELECT injection_points_wakeup('commit-before-clog-update'); }

permutation n1_notify n2_usage l_listen w_wakeup n1_noop l_check
