# Read-only subtransactions in a read/write serializable transaction
#
# A serializable transaction can take its snapshot inside a subtransaction that
# is READ ONLY, and still write after that subtransaction has ended.  SSI must
# not treat such a transaction as read-only, or the write skew below would be
# missed.

setup
{
	CREATE TABLE account (id int PRIMARY KEY, balance int NOT NULL);
	INSERT INTO account VALUES (1, 10), (2, 10);
}

teardown
{
	DROP TABLE account;
}

session s1
setup		{ BEGIN ISOLATION LEVEL SERIALIZABLE; }
step s1d	{ SET TRANSACTION DEFERRABLE; }
step s1sp	{ SAVEPOINT sp; }
step s1ro	{ SET TRANSACTION READ ONLY; }
step s1r	{ SELECT sum(balance) FROM account; }
step s1rel	{ RELEASE SAVEPOINT sp; }
step s1rb	{ ROLLBACK TO SAVEPOINT sp; }
step s1w	{ UPDATE account SET balance = 0 WHERE id = 1; }
step s1c	{ COMMIT; }

session s2
setup		{ BEGIN ISOLATION LEVEL SERIALIZABLE; }
step s2r	{ SELECT sum(balance) FROM account; }
step s2w	{ UPDATE account SET balance = 0 WHERE id = 2; }
step s2c	{ COMMIT; }

# no other writable serializable transaction when s1 takes its snapshot
permutation s1sp s1ro s1r s1rel s2r s1w s1c s2w s2c
permutation s1sp s1ro s1r s1rb s2r s1w s1c s2w s2c

# s2 is already active when s1 takes its snapshot
permutation s2r s1sp s1ro s1r s1rel s2w s2c s1w s1c

# DEFERRABLE has no effect on a read/write transaction, so s1r must not wait
permutation s2r s1d s1sp s1ro s1r s2w s2c s1rel s1w s1c
