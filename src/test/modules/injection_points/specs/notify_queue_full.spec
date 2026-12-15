# The NOTIFY queue's global tail is only advanced every few pages of queue
# writes, so it can lag behind.  Once the queue is full, nobody can write to
# it anymore, so a transaction that finds the queue full must advance the tail
# itself.  Otherwise the queue stays full even after the listener that held
# the tail back has stopped listening.
#
# This relies on max_notify_queue_pages = 64, see extra.conf.  It doesn't use
# injection points, but needs a small queue like notify_tail_commit does.

# A listener that stays inside a transaction can't read its notifications, so
# it holds the tail back.  Its notifications are never printed: it stops
# listening in the same transaction.
session listener
step l_listen	{ LISTEN ch_fill; }
step l_begin	{ BEGIN; }
step l_unlisten	{ UNLISTEN *; COMMIT; }
teardown		{ UNLISTEN *; }

session notifier
setup
{
	-- suppress the queue fill warning, whose detail shows a PID
	SET client_min_messages = error;
}
step n_fill
{
	DO $$
	BEGIN
		FOR i IN 1..1000 LOOP
			PERFORM pg_notify('ch_fill',
				repeat('x', current_setting('block_size')::int * 3 / 4));
			COMMIT;
		END LOOP;
	END
	$$;
}
# 66 notifications of three quarters of a page each take 66 pages, more than
# the whole queue.
step n_big
{
	SELECT count(pg_notify('ch_big',
							lpad(g::text, current_setting('block_size')::int * 3 / 4, 'x')))
	  FROM generate_series(1, 66) g;
}
# A small notification still fits in what is left of the last page.  Three
# quarters of a page doesn't, so n_notify needs a new page.
step n_small	{ NOTIFY ch_other, 'small'; }
step n_notify
{
	DO $$
	BEGIN
		PERFORM pg_notify('ch_other',
			repeat('x', current_setting('block_size')::int * 3 / 4));
	END
	$$;
}
step n_usage	{ SELECT pg_notification_queue_usage() < 0.1 AS mostly_empty; }

# The queue fills up while the listener holds the tail back, and stays full
# for as long as it does.  After the listener stops listening, notifying
# works again.
permutation l_listen l_begin n_fill n_small n_notify l_unlisten n_notify n_usage

# A transaction that needs more room than the whole queue fails, even though
# nobody listens.  It fails before adding any of its entries, so notifying
# works again right away.
permutation n_big n_notify n_usage
