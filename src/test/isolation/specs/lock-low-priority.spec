setup		{ CREATE TABLE lptab (); }
teardown	{ DROP TABLE lptab; }

session h
step h_lock	{ BEGIN; LOCK TABLE lptab IN ACCESS SHARE MODE; }
step h_commit	{ COMMIT; }

session l1
step l1_lock	{ BEGIN; LOCK TABLE lptab LOW PRIORITY; }
step l1_commit	{ COMMIT; }

session w
step w_lock	{ BEGIN; LOCK TABLE lptab; }
step w_commit	{ COMMIT; }

session n
step n_lock	{ BEGIN; LOCK TABLE lptab IN ACCESS SHARE MODE; }
step n_commit	{ COMMIT; }

permutation h_lock l1_lock n_lock n_commit w_lock n_lock h_commit w_commit n_commit l1_commit
