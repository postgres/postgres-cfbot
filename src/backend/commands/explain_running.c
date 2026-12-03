/*-------------------------------------------------------------------------
 *
 * explain_running.c
 *	  Explain query plans during execution
 *
 * Portions Copyright (c) 1996-2026, PostgreSQL Global Development Group
 * Portions Copyright (c) 1994-5, Regents of the University of California
 *
 * IDENTIFICATION
 *	  src/backend/commands/explain_running.c
 *
 *-------------------------------------------------------------------------
 */
#include "postgres.h"

#include "access/xact.h"
#include "commands/explain.h"
#include "commands/explain_format.h"
#include "commands/explain_running.h"
#include "commands/explain_state.h"
#include "executor/executor.h"
#include "miscadmin.h"
#include "nodes/nodeFuncs.h"
#include "storage/proc.h"
#include "storage/procarray.h"
#include "storage/procsignal.h"
#include "utils/injection_point.h"

/*
 * Unlike other interrupts, a plan logging request is not fulfilled in
 * ProcessInterrupts() itself, because running EXPLAIN code at an arbitrary
 * CHECK_FOR_INTERRUPTS() is unsafe.  Instead, it is handled in two steps:
 * the plan nodes are first wrapped with ExecProcNodeFirst, and the plan is
 * logged later when a wrapped node is entered.  Each step is driven by its
 * own flag:
 *
 * LogQueryPlanPending (declared in miscadmin.h) is set by the signal handler
 * and makes ProcessInterrupts() call ProcessLogQueryPlanInterrupt(), which
 * wraps the plan nodes of the running query with ExecProcNodeFirst.  It is
 * cleared as soon as the wrapping starts, so that reentering
 * ProcessInterrupts() before the plan is actually logged does not wrap the
 * whole plan tree again for nothing.  Note that, despite its name, it does
 * not stay set until the plan is logged: like other XxxPending flags, it only
 * means that the interrupt is waiting to be processed by ProcessInterrupts().
 *
 * LogQueryPlanAtNodeEntry is set once the plan nodes have been wrapped, and
 * makes ExecProcNodeFirst call LogQueryPlan() on the next entry into a plan
 * node, where the executor state is consistent enough to run EXPLAIN code.
 * It is cleared at the beginning of LogQueryPlan(), since the request is
 * being fulfilled from that point on.
 */
bool		LogQueryPlanAtNodeEntry = false;

static bool wrapExecProcNode(PlanState *ps, void *context);

/*
 * Wrap all the underlying ExecProcNode with ExecProcNodeFirst.
 */
static bool
wrapExecProcNode(PlanState *ps, void *context)
{
	if (ps == NULL)
		return false;

	ExecSetExecProcNode(ps, ps->ExecProcNodeReal);

	return planstate_tree_walker(ps, wrapExecProcNode, context);
}

/*
 * Handle receipt of an interrupt indicating logging the plan of the currently
 * running query.
 *
 * All the actual work is deferred to ProcessLogQueryPlanInterrupt(),
 * because we cannot safely emit a log message inside the signal handler.
 */
void
HandleLogQueryPlanInterrupt(void)
{
	InterruptPending = true;
	LogQueryPlanPending = true;
	/* latch will be set by procsignal_sigusr1_handler */
}

/*
 * Actual plan logging function.
 */
void
LogQueryPlan(void)
{
	ExplainState *es;
	MemoryContext cxt;
	MemoryContext old_cxt;
	QueryDesc  *queryDesc;

	LogQueryPlanAtNodeEntry = false;

	queryDesc = GetCurrentQueryDesc();

	if (queryDesc == NULL)
		return;

	cxt = AllocSetContextCreate(CurrentMemoryContext,
								"log_query_plan temporary context",
								ALLOCSET_DEFAULT_SIZES);
	old_cxt = MemoryContextSwitchTo(cxt);

	es = NewExplainState();
	es->running = true;

	ExplainStringAssemble(es, queryDesc, false, -1);

	/*
	 * Use LOG_SERVER_ONLY to prevent the plan from being sent to the
	 * connected client.  The statement is not attached since it is already
	 * included in the plan output as the query text.
	 */
	if (queryDesc->plannedstmt->queryId != INT64CONST(0))
		ereport(LOG_SERVER_ONLY,
				errhidestmt(true),
				errmsg("query and its plan for queryid %" PRId64 " running on backend with PID %d are:\n%s",
					   queryDesc->plannedstmt->queryId, MyProcPid,
					   es->str->data));
	else
		ereport(LOG_SERVER_ONLY,
				errhidestmt(true),
				errmsg("query and its plan running on backend with PID %d are:\n%s",
					   MyProcPid, es->str->data));

	MemoryContextSwitchTo(old_cxt);
	MemoryContextDelete(cxt);
}

/*
 * Process the request for logging query plan at CHECK_FOR_INTERRUPTS().
 *
 * Since executing EXPLAIN-related code at an arbitrary CHECK_FOR_INTERRUPTS()
 * point is potentially unsafe, this function just wraps the nodes of
 * ExecProcNode with ExecProcNodeFirst, which logs query plan if requested.
 * This way ensures that EXPLAIN-related code is executed only during
 * ExecProcNodeFirst, where it is considered safe.
 */
void
ProcessLogQueryPlanInterrupt(void)
{
	QueryDesc  *querydesc;

	LogQueryPlanPending = false;

	/* Ignore requests when no query is executing. */
	querydesc = GetCurrentQueryDesc();
	if (querydesc == NULL)
		return;

	INJECTION_POINT("log-query-interrupt", NULL);

	/*
	 * Wrap ExecProcNodes with ExecProcNodeFirst, which logs query plan when
	 * LogQueryPlanAtNodeEntry is true.
	 */
	(void) wrapExecProcNode(querydesc->planstate, NULL);

	LogQueryPlanAtNodeEntry = true;
}

/*
 * Clean up any unfulfilled plan logging request when leaving an executor
 * level (ExecutorRun or ExecutorFinish).  On error, this is called from
 * (sub)transaction abort instead.
 *
 * outerQueryDesc is the QueryDesc of the enclosing query level that becomes
 * current again, or NULL if no query is executing any longer.
 */
void
LogQueryPlanAtExecutorExit(QueryDesc *outerQueryDesc)
{
	if (!LogQueryPlanPending && !LogQueryPlanAtNodeEntry)
		return;

	if (outerQueryDesc == NULL)
	{
		/*
		 * No query remains whose plan could be logged.  Discard the request
		 * so that it does not carry over to the next query.
		 */
		LogQueryPlanAtNodeEntry = false;
		LogQueryPlanPending = false;
	}
	else
	{
		/*
		 * An outer query level is still executing, so let it fulfill the
		 * request instead.  Only the nodes of the query level we are leaving
		 * may have been wrapped by ProcessLogQueryPlanInterrupt(), so turn
		 * the request back into a pending one and re-arm InterruptPending, so
		 * that the next CHECK_FOR_INTERRUPTS() wraps the nodes of the
		 * now-current query.
		 */
		LogQueryPlanAtNodeEntry = false;
		LogQueryPlanPending = true;
		InterruptPending = true;
	}
}

/*
 * Signal a backend process to log the query plan of the running query.
 *
 * By default, only superusers are allowed to signal a backend to log its
 * plan because the output is written to the server log, which in many cases
 * can only be read by superusers.
 * Additional roles can be permitted with GRANT.
 */
Datum
pg_log_query_plan(PG_FUNCTION_ARGS)
{
	int			pid = PG_GETARG_INT32(0);
	PGPROC	   *proc;

	/*
	 * BackendPidGetProc() returns NULL if the pid isn't valid; but by the
	 * time we reach kill(), a process for which we get a valid proc here
	 * might have terminated on its own.  There's no way to acquire a lock on
	 * an arbitrary process to prevent that.  But since this mechanism is
	 * usually used to investigate a long-running query, that it might end on
	 * its own first and its plan is not logged is not a problem.
	 */
	proc = BackendPidGetProc(pid);

	if (proc == NULL)
	{
		/*
		 * This is just a warning so a loop-through-resultset will not abort
		 * if one backend terminated on its own during the run.
		 */
		ereport(WARNING,
				(errmsg("PID %d is not a PostgreSQL backend process", pid)));
		PG_RETURN_BOOL(false);
	}

	if (proc->backendType != B_BACKEND)
	{
		ereport(WARNING,
				(errmsg("PID %d is not a PostgreSQL client backend process", pid)));
		PG_RETURN_BOOL(false);
	}

	if (SendProcSignal(pid, PROCSIG_LOG_QUERY_PLAN, GetNumberFromPGProc(proc)) < 0)
	{
		ereport(WARNING,
				(errmsg("could not send signal to process %d: %m", pid)));
		PG_RETURN_BOOL(false);
	}

	PG_RETURN_BOOL(true);
}
