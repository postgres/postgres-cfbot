# Test that the NOTIFY queue tail can advance past the notifications of a
# transaction once that transaction is shown as committed, even though the
# rest of its commit is still in progress.
#
# Session n1 sends a notification and is then held after its commit has
# become visible, but before it has cleaned up after it, by the
# "notify-at-commit" injection point.  In real life that cleanup can take a
# while, for example to remove the files of many dropped tables.  Meanwhile,
# with nobody listening, session n2 sends more notifications than fit in the
# queue, each in a transaction of its own.  They must all succeed: n1's
# notification no longer needs to be kept for anyone.

setup
{
	CREATE EXTENSION injection_points;
	CREATE PROCEDURE notify_many(n int) LANGUAGE plpgsql AS $$
	BEGIN
		FOR i IN 1..n LOOP
			PERFORM pg_notify('ch_b',
				lpad(i::text, current_setting('block_size')::int * 3 / 4, 'x'));
			COMMIT;
		END LOOP;
	END $$;
}

teardown
{
	DROP PROCEDURE notify_many(int);
	DROP EXTENSION injection_points;
}

session n1
setup
{
	SELECT injection_points_set_local();
	SELECT injection_points_attach('notify-at-commit', 'wait');
}
step n1_notify	{ NOTIFY ch_a, 'from n1'; }
step n1_notify_unordered	{ SELECT pg_notify('ch_a', 'from n1', false); }
# Empty step, run right after the wakeup: it can't start until n1's commit
# has completed.
step n1_noop	{ }
teardown
{
	SELECT injection_points_detach('notify-at-commit');
}

# With max_notify_queue_pages = 64, 100 notifications of three quarters of a
# page each, one per page, only fit if the tail keeps advancing.
session n2
step n2_fill	{ CALL notify_many(100); }

session wakeup
step w_wakeup	{ SELECT injection_points_wakeup('notify-at-commit'); }

permutation n1_notify n2_fill w_wakeup n1_noop

# The same for a transaction that sent its notification unordered, and so
# didn't take the heavyweight lock that serializes the others.
permutation n1_notify_unordered n2_fill w_wakeup n1_noop
