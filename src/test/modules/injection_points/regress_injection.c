/*--------------------------------------------------------------------------
 *
 * regress_injection.c
 *		Functions supporting test-specific subject matter.
 *
 * Portions Copyright (c) 1996-2026, PostgreSQL Global Development Group
 * Portions Copyright (c) 1994, Regents of the University of California
 *
 * IDENTIFICATION
 *		src/test/modules/injection_points/regress_injection.c
 *
 * -------------------------------------------------------------------------
 */

#include "postgres.h"

#include "access/table.h"
#include "fmgr.h"
#include "miscadmin.h"
#include "postmaster/autovacuum.h"
#include "replication/logicalproto.h"
#include "storage/condition_variable.h"
#include "storage/latch.h"
#include "storage/procarray.h"
#include "utils/rel.h"
#include "utils/timeout.h"
#include "utils/wait_event.h"
#include "utils/xid8.h"

extern PGDLLEXPORT void cv_signal_sleeper(const char *name,
										  const void *private_data,
										  void *arg);
extern PGDLLEXPORT void logicalrep_relation_redirect(const char *name,
													 const void *private_data,
													 void *arg);

/* Used by cv_sleep_interrupted() and cv_signal_sleeper() */
static ConditionVariable interrupted_cv;
static bool interrupted_cv_sleeping = false;

/*
 * Pretend that the publisher asked for a different target relation than it
 * really did, so that relations which must never be replication targets can
 * be reached.  The private data is the new qualified name, as
 * "nspname.relname".
 */
void
logicalrep_relation_redirect(const char *name, const void *private_data,
							 void *arg)
{
	LogicalRepRelation *rel = (LogicalRepRelation *) arg;
	char	   *target = pstrdup((const char *) private_data);
	char	   *sep = strchr(target, '.');

	if (sep == NULL)
		elog(ERROR, "malformed target relation \"%s\"", target);

	*sep = '\0';
	rel->nspname = target;
	rel->relname = sep + 1;
}

/*
 * cv_signal_sleeper - for condition_variable.sql
 *
 * Injection point callback that ends the wait in cv_sleep_interrupted(), as if
 * another process had signaled the condition variable at this point.  This
 * can't use ConditionVariableBroadcast(), which would cancel our own sleep.
 */
void
cv_signal_sleeper(const char *name, const void *private_data, void *arg)
{
	/* Injection points are cluster-wide, so do nothing in other backends */
	if (!interrupted_cv_sleeping)
		return;

	interrupted_cv_sleeping = false;
	ConditionVariableSignal(&interrupted_cv);
}

/*
 * cv_sleep_interrupted - for condition_variable.sql
 *
 * Sleep on a condition variable that is only signaled while this backend
 * processes an interrupt, namely a client connection check, that also resets
 * its latch.  cv_signal_sleeper() has to be attached to the injection point
 * reached by that check, and client_connection_check_interval has to be set.
 *
 * If "pending" is false, the check becomes due while we're sleeping.  If it's
 * true, the check is already due before that, but our latch has been reset in
 * the meantime by another wait, with interrupts held off.
 */
PG_FUNCTION_INFO_V1(cv_sleep_interrupted);
Datum
cv_sleep_interrupted(PG_FUNCTION_ARGS)
{
	bool		pending = PG_GETARG_BOOL(0);

	/*
	 * Make sure that nothing but the check triggered below wakes us up, as
	 * that could hide a lost signal.
	 */
	disable_timeout(IDLE_STATS_UPDATE_TIMEOUT, false);
	disable_timeout(CLIENT_CONNECTION_CHECK_TIMEOUT, false);
	CheckClientConnectionPending = false;

	ConditionVariableInit(&interrupted_cv);
	ConditionVariablePrepareToSleep(&interrupted_cv);
	interrupted_cv_sleeping = true;

	enable_timeout_after(CLIENT_CONNECTION_CHECK_TIMEOUT, 1);

	if (pending)
	{
		HOLD_INTERRUPTS();
		do
		{
			(void) WaitLatch(MyLatch, WL_LATCH_SET | WL_EXIT_ON_PM_DEATH, -1,
							 PG_WAIT_EXTENSION);
			ResetLatch(MyLatch);
		} while (!CheckClientConnectionPending);
		RESUME_INTERRUPTS();
	}

	while (interrupted_cv_sleeping)
		ConditionVariableSleep(&interrupted_cv, PG_WAIT_EXTENSION);
	ConditionVariableCancelSleep();

	PG_RETURN_VOID();
}

/*
 * removable_cutoff - for syscache-update-pruned.spec
 *
 * Wrapper around GetOldestNonRemovableTransactionId().  In general, this can
 * move backward.  runningcheck=false isolation tests can reasonably prevent
 * that.  For the causes of backward movement, see
 * postgr.es/m/CAEze2Wj%2BV0kTx86xB_YbyaqTr5hnE_igdWAwuhSyjXBYscf5-Q%40mail.gmail.com
 * and the header comment for ComputeXidHorizons().  One can assume this
 * doesn't move backward if one (a) passes a shared catalog as the argument
 * and (b) arranges for concurrent activity not to reach AbortTransaction().
 * Non-runningcheck tests can control most concurrent activity, except
 * autovacuum and the isolationtester control connection.  AbortTransaction()
 * in those would justify test failure.  Seeing autoanalyze can allocate an
 * XID in any database, (a) ensures we'll consistently not ignore those XIDs.
 */
PG_FUNCTION_INFO_V1(removable_cutoff);
Datum
removable_cutoff(PG_FUNCTION_ARGS)
{
	Relation	rel = NULL;
	TransactionId xid;
	FullTransactionId next_fxid_before,
				next_fxid;

	/* could take other relkinds callee takes, but we've not yet needed it */
	if (!PG_ARGISNULL(0))
		rel = table_open(PG_GETARG_OID(0), AccessShareLock);

	if (rel != NULL && !rel->rd_rel->relisshared && autovacuum_start_daemon)
		elog(WARNING,
			 "removable_cutoff(non-shared-rel) can move backward under autovacuum=on");

	/*
	 * No lock or snapshot necessarily prevents oldestXid from advancing past
	 * "xid" while this function runs.  That concerns us only in that we must
	 * not ascribe "xid" to the wrong epoch.  (That may never arise in
	 * isolation testing, but let's set a good example.)  As a crude solution,
	 * retry until nextXid doesn't change.
	 */
	next_fxid = ReadNextFullTransactionId();
	do
	{
		CHECK_FOR_INTERRUPTS();
		next_fxid_before = next_fxid;
		xid = GetOldestNonRemovableTransactionId(rel);
		next_fxid = ReadNextFullTransactionId();
	} while (!FullTransactionIdEquals(next_fxid, next_fxid_before));

	if (rel)
		table_close(rel, AccessShareLock);

	PG_RETURN_FULLTRANSACTIONID(FullTransactionIdFromAllowableAt(next_fxid,
																 xid));
}
