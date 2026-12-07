/*-------------------------------------------------------------------------
 *
 * instrument.c
 *	 functions for instrumentation of plan execution
 *
 *
 * Copyright (c) 2001-2026, PostgreSQL Global Development Group
 *
 * IDENTIFICATION
 *	  src/backend/executor/instrument.c
 *
 *-------------------------------------------------------------------------
 */
#include "postgres.h"

#include <unistd.h>

#include "executor/executor.h"
#include "executor/instrument.h"
#include "executor/tuptable.h"
#include "nodes/execnodes.h"
#include "portability/instr_time.h"
#include "utils/guc_hooks.h"
#include "utils/injection_point.h"
#include "utils/memutils.h"
#include "utils/resowner.h"

static MemoryContext InstrQueryGetContext(QueryInstrumentation *qinstr);
static void InstrQueryFinish(QueryInstrumentation *qinstr, bool allow_stopped);
static const ResourceOwnerDesc instrumentation_resowner_desc;

Instrumentation instr_top;
InstrStackState instr_stack = {
	.stack_space = 0,
	.stack_size = 0,
	.entries = NULL,
	.current = &instr_top,
	.current_query = NULL,
};

void
InstrStackGrow(void)
{
	int			space = instr_stack.stack_space;

	Assert(instr_stack.stack_size >= instr_stack.stack_space);

	/*
	 * Growing the stack is the only part of pushing an entry that can fail,
	 * so this allows testing that an entry is cleaned up correctly when it
	 * could not be pushed.
	 */
	INJECTION_POINT("instrumentation-stack-grow", NULL);

	if (instr_stack.entries == NULL)
	{
		space = 10;				/* Allocate sufficient initial space for
								 * typical activity */
		instr_stack.entries = MemoryContextAlloc(TopMemoryContext,
												 sizeof(Instrumentation *) * space);
	}
	else
	{
		space *= 2;
		instr_stack.entries = repalloc_array(instr_stack.entries, Instrumentation *, space);
	}

	/* Update stack space after allocation succeeded to protect against OOMs */
	instr_stack.stack_space = space;
}

/*
 * Child instrumentation handling
 *
 * These are for the stack entries that record what a part of a statement did,
 * i.e. the child entries of a query entry, which go on the instrumentation
 * stack for that if buffer/WAL usage is requested.
 */
static inline bool
InstrNeedStack(int instrument_options)
{
	return (instrument_options & (INSTRUMENT_BUFFERS | INSTRUMENT_WAL)) != 0;
}

static inline void
InstrInitChild(Instrumentation *entry, int instrument_options)
{
	entry->need_timer = (instrument_options & INSTRUMENT_TIMER) != 0;
	entry->need_stack = InstrNeedStack(instrument_options);
}

static inline void
InstrStartTimer(Instrumentation *entry)
{
	if (!INSTR_TIME_IS_ZERO(entry->starttime))
		elog(ERROR, "InstrStart called twice in a row");

	INSTR_TIME_SET_CURRENT_FAST(entry->starttime);
}

static inline void
InstrStopTimer(Instrumentation *entry, instr_time *accum_time)
{
	instr_time	endtime;

	if (INSTR_TIME_IS_ZERO(entry->starttime))
		elog(ERROR, "InstrStop called without start");

	INSTR_TIME_SET_CURRENT_FAST(endtime);
	INSTR_TIME_ACCUM_DIFF(*accum_time, endtime, entry->starttime);

	INSTR_TIME_SET_ZERO(entry->starttime);
}

/*
 * Start the timer, and enter the entry onto the instrumentation stack.  (The
 * specialized ExecProcNode wrappers below don't use this.)
 */
static inline void
InstrStartChild(Instrumentation *entry)
{
	/*
	 * Nothing would take the entry off the stack again after an error, unless
	 * a query entry is running.
	 */
	Assert(!entry->need_stack || instr_stack.current_query != NULL);

	if (entry->need_timer)
		InstrStartTimer(entry);

	if (entry->need_stack)
		InstrPushStack(entry);
}

/*
 * Stop the timer, adding the elapsed time to 'accum_time', and take the entry
 * off the instrumentation stack.
 */
static inline void
InstrStopChild(Instrumentation *entry, instr_time *accum_time)
{
	/* update the time only if the timer was requested */
	if (entry->need_timer)
		InstrStopTimer(entry, accum_time);

	if (entry->need_stack)
		InstrPopStack(entry);
}

/* General purpose instrumentation handling */
void
InstrInitOptions(Instrumentation *instr, int instrument_options)
{
	InstrInitChild(instr, instrument_options);
}

void
InstrStart(Instrumentation *instr)
{
	InstrStartChild(instr);
}

void
InstrStop(Instrumentation *instr)
{
	InstrStopChild(instr, &instr->total);
}

/*
 * Pop the entries above stack position 'idx', innermost first.  These belong
 * to code that has been (or is being) abandoned due to an error.  Running
 * query entries among them pass on their totals right here, while the entry
 * each of them accumulates to is still right below it; other entries are
 * simply popped.
 */
static void
InstrUnwindStack(int idx)
{
	while (instr_stack.stack_size > idx + 1)
	{
		int			top = instr_stack.stack_size - 1;
		QueryInstrumentation *qinstr = instr_stack.current_query;

		if (qinstr != NULL && qinstr->stack_pos == top)
			InstrQueryFinish(qinstr, false);
		else
		{
			instr_stack.stack_size--;
			instr_stack.current = instr_stack.entries[top - 1];
		}
	}
}

/*
 * Workhorse for finalizing a query entry, normally and in the abort cleanup:
 * if it is running, pops it off the stack, along with whatever is still above
 * it, and stops it.  Accumulating it to its parent is left to the caller.
 *
 * If 'allow_stopped' is set, the entry may already have been stopped, as a
 * query entry is between two fetches from a cursor, or popped by unwinding
 * the stack for an outer entry.
 */
static void
InstrStopFinalizeInternal(QueryInstrumentation *qinstr, bool allow_stopped)
{
	Instrumentation *instr = &qinstr->instr;

	if (qinstr->on_stack)
	{
		int			idx = -1;

		for (int i = instr_stack.stack_size - 1; i >= 0; i--)
		{
			if (instr_stack.entries[i] == instr)
			{
				idx = i;
				break;
			}
		}

		if (idx < 0)
			elog(ERROR, "instrumentation entry not found on stack");

		InstrUnwindStack(idx);

		/* Now on top of the stack, with its timer (if any) running */
		InstrStop(instr);
		qinstr->on_stack = false;
	}
	else if (!allow_stopped && instr->need_timer)
	{
		/* Not running; this reports the misuse */
		InstrStopTimer(instr, &instr->total);
	}
}

/*
 * Finalize whatever is still on the stack into instr_top, at process exit.
 * This is for entries a FATAL error left behind.
 */
void
InstrStackFinalizeAll(void)
{
	/*
	 * Finalizing a query entry pops whatever is above it, which can only be
	 * child entries, whose counters are part of its total.
	 */
	while (instr_stack.current_query != NULL)
		InstrQueryFinish(instr_stack.current_query, true);

	/* Nothing else is expected to be left, but make sure of it */
	instr_stack.stack_size = 0;
	instr_stack.current = &instr_top;
}

/*
 * Add the counters of 'src' to those of 'dst' and to 'passed', and, if given,
 * to 'src_passed'; then zero them in 'src' if 'zero' is set.
 */
static void
InstrUsagePassOn(Instrumentation *src, Instrumentation *dst,
				 InstrUsage *passed, InstrUsage *src_passed, bool zero)
{
	BufferUsageAdd(&dst->bufusage, &src->bufusage);
	WalUsageAdd(&dst->walusage, &src->walusage);
	BufferUsageAdd(&passed->bufusage, &src->bufusage);
	WalUsageAdd(&passed->walusage, &src->walusage);
	if (src_passed != NULL)
	{
		BufferUsageAdd(&src_passed->bufusage, &src->bufusage);
		WalUsageAdd(&src_passed->walusage, &src->walusage);
	}
	if (zero)
	{
		memset(&src->bufusage, 0, sizeof(BufferUsage));
		memset(&src->walusage, 0, sizeof(WalUsage));
	}
}

/* Query instrumentation handling */

/*
 * Initialize a query entry.
 *
 * Besides InstrQueryAlloc and InstrQueryAllocInContext, which go on to hand
 * the entry to a resource owner, this is for an entry in caller-provided
 * memory, for measuring a utility statement, which may end the transaction
 * while running and with it any resource owner, or a short unit of work such
 * as planning.  Such an entry has no resource owner and cannot have child
 * entries.  The caller must ensure InstrQueryStopFinalize runs even on error,
 * e.g. from a PG_FINALLY block.
 */
void
InstrQueryInit(QueryInstrumentation *qinstr, int instrument_options)
{
	memset(qinstr, 0, sizeof(QueryInstrumentation));
	InstrInitOptions(&qinstr->instr, instrument_options);

	/*
	 * Query entries always go on the stack, regardless of the options, so
	 * that the statement that is running can always be found (see
	 * InstrQueryCurrent).
	 */
	qinstr->instr.need_stack = true;
}

/*
 * Add what parallel workers did to the worker part of a query entry, which is
 * kept apart from the entry's own counters.
 */
static void
InstrQueryAddToWorkerPart(QueryInstrumentation *qinstr,
						  const BufferUsage *bufusage,
						  const WalUsage *walusage)
{
	BufferUsageAdd(&qinstr->worker_usage.bufusage, bufusage);
	WalUsageAdd(&qinstr->worker_usage.walusage, walusage);
	qinstr->has_worker_usage = true;
}

/*
 * Add what the workers of a nested statement did to the display-only worker
 * part of the entry that ran the statement, if it keeps one (see
 * Instrumentation.nested_worker_usage), allocating it on first use.  'owner'
 * is the query entry the entry is a child of.
 */
static void
InstrAddNestedWorkerUsage(Instrumentation *entry, QueryInstrumentation *owner,
						  const BufferUsage *bufusage,
						  const WalUsage *walusage)
{
	if (!entry->nested_workers)
		return;

	if (entry->nested_worker_usage == NULL)
	{
		Assert(owner != NULL);
		entry->nested_worker_usage =
			MemoryContextAllocZero(InstrQueryGetContext(owner),
								   sizeof(InstrUsage));
	}

	BufferUsageAdd(&entry->nested_worker_usage->bufusage, bufusage);
	WalUsageAdd(&entry->nested_worker_usage->walusage, walusage);
}

static void
InstrAccumStack(Instrumentation *dst, Instrumentation *add)
{
	Assert(dst != NULL);
	Assert(add != NULL);

	if (!add->need_stack)
		return;

	BufferUsageAdd(&dst->bufusage, &add->bufusage);
	WalUsageAdd(&dst->walusage, &add->walusage);
}

/*
 * Pass on the worker part of a query entry, i.e. what parallel workers did on
 * the statement's behalf since it was last passed on: to the worker part of
 * the statement it is nested in (the innermost running query entry), and to
 * the display-only worker part of the entry that ran it.  Without an
 * enclosing statement, nobody is interested in it.  Like the entry's own
 * counters, the worker part is zeroed once passed on, with what was passed on
 * so far kept in worker_passed, see InstrQueryPassOnUsage; unless 'once' is
 * set, for an entry that passes on its usage only once, whose worker part is
 * its total already and stays as it is.
 *
 * The entry must have been popped off the stack, and must no longer be the
 * innermost running query entry.
 */
static void
InstrQueryPassOnWorkerUsage(QueryInstrumentation *qinstr, bool once)
{
	QueryInstrumentation *parent = instr_stack.current_query;

	/* Common case: no parallel workers were involved */
	if (!qinstr->has_worker_usage)
		return;

	if (parent != NULL)
	{
		Assert(parent != qinstr);

		InstrQueryAddToWorkerPart(parent, &qinstr->worker_usage.bufusage,
								  &qinstr->worker_usage.walusage);
		InstrAddNestedWorkerUsage(instr_stack.current, parent,
								  &qinstr->worker_usage.bufusage,
								  &qinstr->worker_usage.walusage);
	}

	if (once)
		return;

	BufferUsageAdd(&qinstr->worker_passed.bufusage, &qinstr->worker_usage.bufusage);
	WalUsageAdd(&qinstr->worker_passed.walusage, &qinstr->worker_usage.walusage);
	memset(&qinstr->worker_usage, 0, sizeof(InstrUsage));
}

/*
 * Pass on what a query entry did since it last passed anything on: its own
 * counters and those of all its children.  It goes to the entry that is now
 * current, and is added to what the entry passed on before.  If the entry
 * passes on usage after each run, the counters are zeroed afterwards, see
 * QueryInstrumentation.passed.
 *
 * Called when the entry is finalized, including in the abort cleanup, with
 * 'final' set, and for an entry that passes on its usage after each run,
 * also each time it is stopped.  The entry must have been popped off the
 * stack, and must no longer be the innermost running query entry.
 */
static void
InstrQueryPassOnRun(QueryInstrumentation *qinstr, bool final)
{
	Instrumentation *cur = instr_stack.current;
	Instrumentation **children = qinstr->children;
	int			nchildren = qinstr->nchildren;
	InstrUsage *child_passed;

	Assert(!qinstr->on_stack);

	/*
	 * When the entry is stopped, set up what's needed to keep track of the
	 * children's counters across runs, before passing anything on, so that an
	 * error here can't make us lose or double count anything.  At
	 * finalization, without this, the children's counters stay as they are,
	 * as their totals.
	 */
	if (!final && qinstr->child_passed == NULL && nchildren > 0)
		qinstr->child_passed = MemoryContextAllocZero(InstrQueryGetContext(qinstr),
													  qinstr->children_space * sizeof(InstrUsage));
	child_passed = qinstr->child_passed;

	/* The entry's own counters */
	InstrUsagePassOn(&qinstr->instr, cur, &qinstr->passed, NULL, true);

	/*
	 * When the entry is stopped, the children that ran; at finalization, all
	 * children, as they may also have done something while not marked as
	 * touched (see InstrStartNodeShutdown).
	 */
	for (int i = 0; i < nchildren; i++)
	{
		if (!final && !children[i]->touched)
			continue;
		children[i]->touched = false;

		if (child_passed != NULL)
			InstrUsagePassOn(children[i], cur, &qinstr->passed,
							 &child_passed[i], true);
		else
			InstrUsagePassOn(children[i], cur, &qinstr->passed, NULL, false);
	}

	InstrQueryPassOnWorkerUsage(qinstr, false);
}

/*
 * Pass on what a query entry that is being finalized has not passed on yet,
 * see InstrQueryPassOnRun.  Afterwards, the entry's counters hold the
 * statement's total, including what its children did, and its worker part
 * the total of that; the child entries hold their own totals.
 *
 * This is only ever done once for an entry, however often it is finalized.
 * The entry must have been popped off the stack, and must no longer be the
 * innermost running query entry.
 */
static void
InstrQueryPassOnUsage(QueryInstrumentation *qinstr)
{
	Assert(!qinstr->on_stack);

	if (qinstr->finalized)
		return;

	/*
	 * An entry that passes on its usage only once has not passed on anything
	 * so far, so its counters and those of its children are their totals
	 * already.  Add up the statement's total in place and pass that on, which
	 * saves the bookkeeping InstrQueryPassOnRun needs for the other case.
	 */
	if (!qinstr->pass_on_each_run)
	{
		for (int i = 0; i < qinstr->nchildren; i++)
		{
			const Instrumentation *child = qinstr->children[i];

			BufferUsageAdd(&qinstr->instr.bufusage, &child->bufusage);
			WalUsageAdd(&qinstr->instr.walusage, &child->walusage);
		}

		/*
		 * A statement that is normally run from the top level is treated as
		 * having no enclosing statement: its usage goes to the session
		 * totals, and its worker part is not passed on, whatever is current
		 * now (see InstrQueryPassOnToSession).
		 */
		if (qinstr->pass_on_to_session)
			InstrAccumStack(&instr_top, &qinstr->instr);
		else
		{
			InstrAccumStack(instr_stack.current, &qinstr->instr);

			/* Likewise for what was imported from parallel workers */
			InstrQueryPassOnWorkerUsage(qinstr, true);
		}

		qinstr->finalized = true;
		return;
	}

	/* Pass on what wasn't passed on when the entry was last stopped */
	InstrQueryPassOnRun(qinstr, true);

	/* From now on, the counters hold the totals again */
	qinstr->instr.bufusage = qinstr->passed.bufusage;
	qinstr->instr.walusage = qinstr->passed.walusage;
	if (qinstr->child_passed != NULL)
	{
		for (int i = 0; i < qinstr->nchildren; i++)
		{
			qinstr->children[i]->bufusage = qinstr->child_passed[i].bufusage;
			qinstr->children[i]->walusage = qinstr->child_passed[i].walusage;
		}
	}
	qinstr->worker_usage = qinstr->worker_passed;
	qinstr->finalized = true;
}

void
InstrQueryStart(QueryInstrumentation *qinstr)
{
	/*
	 * An entry from InstrQueryAllocInContext is handed to the current
	 * ResourceOwner on its first start, which stays responsible for it until
	 * InstrQueryStopFinalize (or abort).
	 */
	if (!qinstr->started)
	{
		if (qinstr->in_context)
		{
			Assert(CurrentResourceOwner != NULL);
			Assert(qinstr->owner == NULL);

			/*
			 * Enlarge first, as that is the only step that can fail; once the
			 * context is under TopMemoryContext we must be sure to register
			 * it.
			 */
			ResourceOwnerEnlarge(CurrentResourceOwner);
			MemoryContextSetParent(qinstr->instr_cxt, TopMemoryContext);

			qinstr->owner = CurrentResourceOwner;
			ResourceOwnerRemember(qinstr->owner, PointerGetDatum(qinstr),
								  &instrumentation_resowner_desc);
		}
		qinstr->started = true;
	}

	/* The children have been added to the totals, so it cannot run again */
	Assert(!qinstr->finalized);

	if (qinstr->instr.need_timer)
		InstrStartTimer(&qinstr->instr);
	InstrPushStack(&qinstr->instr);
	qinstr->on_stack = true;

	/*
	 * Become the innermost running query entry, remembering the previous one
	 * and where we are on the stack (see InstrUnwindStack).
	 */
	qinstr->parent_query = instr_stack.current_query;
	qinstr->stack_pos = instr_stack.stack_size - 1;
	instr_stack.current_query = qinstr;
}

void
InstrQueryStop(QueryInstrumentation *qinstr)
{
	Assert(instr_stack.current_query == qinstr);

	InstrStop(&qinstr->instr);
	qinstr->on_stack = false;
	instr_stack.current_query = qinstr->parent_query;

	/* If requested, pass on what this run (e.g. a FETCH from a cursor) did */
	if (qinstr->pass_on_each_run)
		InstrQueryPassOnRun(qinstr, false);
}

/*
 * Have a query entry pass on its usage each time it is stopped, rather than
 * only when it is finalized.  This is for statements that are run piecemeal
 * by other statements, such as cursors, so that what each run did is
 * attributed to the statement that caused it.  For other statements, passing
 * on usage once at the end has the same result, as the same entry is current
 * when the entry is stopped and when it is finalized, and is cheaper.  (See
 * InstrQueryPassOnToSession for the one case where that is not so.)
 */
void
InstrQueryPassOnEachRun(QueryInstrumentation *qinstr)
{
	/* children registered before this would not be tracked */
	Assert(qinstr->nchildren == 0);
	Assert(!qinstr->pass_on_to_session);
	qinstr->pass_on_each_run = true;
}

/*
 * Have a query entry pass on its usage to the session totals when it is
 * finalized, rather than to the entry that is current at that point.  This is
 * for a statement that is normally run from the top level, but may be
 * finalized while another statement runs: a portal of the extended query
 * protocol that an Execute message left suspended, and that is then dropped
 * by e.g. CLOSE.  The statement that drops it must not be shown with what the
 * portal did.
 *
 * Such a portal can also be run by a statement, as FETCH or a PL/pgSQL cursor
 * variable holding its name can find any portal.  That statement is then not
 * shown with what the run did either.
 */
void
InstrQueryPassOnToSession(QueryInstrumentation *qinstr)
{
	Assert(!qinstr->pass_on_each_run);
	qinstr->pass_on_to_session = true;
}

void
InstrQueryStopFinalize(QueryInstrumentation *qinstr)
{
	InstrQueryFinish(qinstr, false);

	/* Only an entry in a context of its own is released here */
	if (!qinstr->in_context)
		return;

	Assert(qinstr->owner != NULL);
	ResourceOwnerForget(qinstr->owner, PointerGetDatum(qinstr),
						&instrumentation_resowner_desc);
	qinstr->owner = NULL;

	/* From now on, the entry goes away with the current memory context */
	MemoryContextSetParent(qinstr->instr_cxt, CurrentMemoryContext);
}

/*
 * Finalize a query entry: pop it off the stack along with whatever is still
 * above it, if it is running, and pass on its total, unless that was done.
 * See InstrStopFinalizeInternal for 'allow_stopped'.
 */
static void
InstrQueryFinish(QueryInstrumentation *qinstr, bool allow_stopped)
{
	bool		running = qinstr->on_stack;

	InstrStopFinalizeInternal(qinstr, allow_stopped);

	/* Whatever ran within this entry has been popped, see InstrUnwindStack */
	if (running)
	{
		Assert(instr_stack.current_query == qinstr);
		instr_stack.current_query = qinstr->parent_query;
	}

	InstrQueryPassOnUsage(qinstr);
}

/*
 * Buffer/WAL usage of a statement, which is only complete once the
 * statement's entry has been finalized.
 *
 * 'include_workers' says whose activity is wanted: only what this process
 * did itself, or also what parallel workers did on the statement's behalf,
 * which is what a statement's totals are usually understood to be.
 *
 * Either of 'bufusage' and 'walusage' may be NULL, if the caller is not
 * interested in that kind of usage.
 */
void
InstrQueryUsage(const QueryInstrumentation *qinstr,
				BufferUsage *bufusage, WalUsage *walusage,
				bool include_workers)
{
	include_workers = include_workers && qinstr->has_worker_usage;

	if (bufusage)
	{
		*bufusage = qinstr->instr.bufusage;
		if (include_workers)
			BufferUsageAdd(bufusage, &qinstr->worker_usage.bufusage);
	}
	if (walusage)
	{
		*walusage = qinstr->instr.walusage;
		if (include_workers)
			WalUsageAdd(walusage, &qinstr->worker_usage.walusage);
	}
}

/*
 * The innermost running query entry, i.e. the entry of the innermost
 * enclosing statement for which instrumentation was requested, or NULL if
 * there is none.
 */
QueryInstrumentation *
InstrQueryCurrent(void)
{
	return instr_stack.current_query;
}

/* Query entries that can have child entries */
static void ResOwnerReleaseInstrumentation(Datum res);
static const ResourceOwnerDesc instrumentation_resowner_desc =
{
	.name = "instrumentation",
	.release_phase = RESOURCE_RELEASE_AFTER_LOCKS,
	.release_priority = RELEASE_PRIO_INSTRUMENTATION,
	.ReleaseResource = ResOwnerReleaseInstrumentation,
	.DebugPrint = NULL,			/* default message is fine */
};

/* Free a query entry along with all child allocations */
static void
InstrQueryRelease(QueryInstrumentation *qinstr)
{
	MemoryContext instr_cxt = qinstr->instr_cxt;

	/* Unless the entry is part of its context, it is freed on its own */
	if (!qinstr->in_context)
		pfree(qinstr);

	if (instr_cxt != NULL)
		MemoryContextDelete(instr_cxt);
}

static void
ResOwnerReleaseInstrumentation(Datum res)
{
	QueryInstrumentation *qinstr = (QueryInstrumentation *) DatumGetPointer(res);

	/*
	 * Ensure the stack is reset as expected, and pass on the entry's total.
	 * The entry stays registered until it is released, so it may well not be
	 * running at this point, or have been finalized already, e.g. because an
	 * outer entry popped it off the stack (see InstrUnwindStack).
	 */
	InstrQueryFinish(qinstr, true);

	InstrQueryRelease(qinstr);
}

/*
 * Allocate a query entry, to be released with InstrQueryFree.
 *
 * The entry is handed to the current ResourceOwner right away, which releases
 * it on abort.
 */
QueryInstrumentation *
InstrQueryAlloc(int instrument_options)
{
	QueryInstrumentation *qinstr;

	Assert(CurrentResourceOwner != NULL);

	/* Make sure we can't fail between allocating and registering the entry */
	ResourceOwnerEnlarge(CurrentResourceOwner);

	qinstr = MemoryContextAlloc(TopMemoryContext,
								sizeof(QueryInstrumentation));
	InstrQueryInit(qinstr, instrument_options);

	qinstr->owner = CurrentResourceOwner;
	ResourceOwnerRemember(qinstr->owner, PointerGetDatum(qinstr),
						  &instrumentation_resowner_desc);

	return qinstr;
}

/*
 * Release a query entry from InstrQueryAlloc, along with all child
 * allocations, once nobody needs to read them anymore.
 */
void
InstrQueryFree(QueryInstrumentation *qinstr)
{
	Assert(!qinstr->in_context && qinstr->owner != NULL);

	/* Make sure nothing is lost if the caller did not finalize the entry */
	InstrQueryFinish(qinstr, true);

	ResourceOwnerForget(qinstr->owner, PointerGetDatum(qinstr),
						&instrumentation_resowner_desc);
	InstrQueryRelease(qinstr);
}

/*
 * Allocate a query entry in a memory context of its own, which goes away with
 * the current memory context, so that the caller does not have to release it.
 */
QueryInstrumentation *
InstrQueryAllocInContext(int instrument_options)
{
	QueryInstrumentation *qinstr;
	MemoryContext instr_cxt;

	instr_cxt = AllocSetContextCreate(CurrentMemoryContext,
									  "Instrumentation",
									  ALLOCSET_SMALL_SIZES);

	qinstr = MemoryContextAlloc(instr_cxt, sizeof(QueryInstrumentation));
	InstrQueryInit(qinstr, instrument_options);
	qinstr->instr_cxt = instr_cxt;
	qinstr->in_context = true;

	return qinstr;
}

/*
 * The memory context that the child entries of a query entry must be
 * allocated in, which is created on first use.
 */
static MemoryContext
InstrQueryGetContext(QueryInstrumentation *qinstr)
{
	/*
	 * Child entries need a query entry that takes care of their cleanup.  The
	 * executor sets one up in ExecutorStart; code that builds its own EState
	 * with es_instrument set, and initializes plan nodes with it, has none.
	 */
	if (qinstr == NULL)
		elog(ERROR, "instrumentation requires a query instrumentation entry");

	/*
	 * Entries in caller-provided memory, which no resource owner is
	 * responsible for, cannot have children.
	 */
	if (qinstr->owner == NULL && !qinstr->in_context)
		elog(ERROR, "query instrumentation entry cannot have child entries");

	/*
	 * The entry is registered with a resource owner already, so the context
	 * can go below TopMemoryContext right away.
	 */
	if (qinstr->instr_cxt == NULL)
		qinstr->instr_cxt = AllocSetContextCreate(TopMemoryContext,
												  "Instrumentation",
												  ALLOCSET_SMALL_SIZES);

	return qinstr->instr_cxt;
}

/*
 * Register a child entry with its query entry, whose total will include it.
 * The child must be allocated in the query entry's memory context (see
 * InstrQueryGetContext), and describe this process' activity.
 */
static void
InstrQueryRememberChild(QueryInstrumentation *parent, Instrumentation *child)
{
	if (!child->need_stack)
		return;

	if (parent->nchildren >= parent->children_space)
	{
		int			new_space;

		/*
		 * Make room.  children_space is only updated once everything has been
		 * allocated, so that an out of memory error here leaves the entry in
		 * a consistent state, with at least as much room as it says.
		 */
		if (parent->children == NULL)
		{
			new_space = 16;
			parent->children = MemoryContextAlloc(InstrQueryGetContext(parent),
												  new_space * sizeof(Instrumentation *));
		}
		else
		{
			new_space = parent->children_space * 2;
			parent->children = repalloc(parent->children,
										new_space * sizeof(Instrumentation *));
			if (parent->child_passed != NULL)
				parent->child_passed = repalloc0(parent->child_passed,
												 parent->children_space * sizeof(InstrUsage),
												 new_space * sizeof(InstrUsage));
		}

		parent->children_space = new_space;
	}

	/* Only children of such entries need to tell which of them ran */
	child->track_touched = parent->pass_on_each_run;

	parent->children[parent->nchildren++] = child;
}

/* Node instrumentation handling */

/*
 * Allocate a child entry of a query entry, for measuring a part of the
 * statement separately from its plan nodes, e.g. the serialization done by
 * EXPLAIN (SERIALIZE).  The caller pushes it onto the stack around the
 * activity to measure.
 */
Instrumentation *
InstrAllocChild(QueryInstrumentation *qinstr, int instrument_options)
{
	Instrumentation *entry;

	entry = MemoryContextAllocZero(InstrQueryGetContext(qinstr),
								   sizeof(Instrumentation));
	InstrInitChild(entry, instrument_options);
	InstrQueryRememberChild(qinstr, entry);

	return entry;
}

/* Allocate new node instrumentation structure, as a child entry of 'qinstr' */
NodeInstrumentation *
InstrAllocNode(QueryInstrumentation *qinstr, int instrument_options,
			   bool async_mode)
{
	NodeInstrumentation *instr = MemoryContextAlloc(InstrQueryGetContext(qinstr),
													sizeof(NodeInstrumentation));

	InstrInitNode(instr, instrument_options, async_mode);

	/* see Instrumentation.nested_worker_usage */
	instr->instr.nested_workers = instr->instr.need_stack;

	InstrQueryRememberChild(qinstr, &instr->instr);

	return instr;
}

/*
 * Initialize a pre-allocated node instrumentation structure.
 *
 * This is for node entries from InstrAllocNode, and for the copies of them
 * that parallel workers report their statistics in.  With buffer/WAL usage
 * requested, the entry is marked as one that goes on the instrumentation
 * stack, which is only safe for a child entry of a query entry.
 */
void
InstrInitNode(NodeInstrumentation *instr, int instrument_options, bool async_mode)
{
	memset(instr, 0, sizeof(NodeInstrumentation));
	InstrInitChild(&instr->instr, instrument_options);
	instr->async_mode = async_mode;
}

/* Push without setting the touched flag */
static inline void
InstrPushStackNoMark(Instrumentation *instr)
{
	if (unlikely(instr_stack.stack_size == instr_stack.stack_space))
		InstrStackGrow();
	instr_stack.entries[instr_stack.stack_size++] = instr;
	instr_stack.current = instr;
}

/*
 * Like InstrStartNode, for ExecShutdownNode, but without marking the node as
 * having run since its usage was last passed on.  Otherwise, passing on usage
 * after every fetch from a non-scrollable cursor, which shuts the plan down
 * after every fetch, would process every node that has run so far.  Whatever
 * little the node does while being shut down is passed on later, at the
 * latest when the statement is finalized, which processes all children.
 */
void
InstrStartNodeShutdown(NodeInstrumentation *instr)
{
	Instrumentation *base = &instr->instr;

	if (base->need_timer)
		InstrStartTimer(base);

	if (base->need_stack)
		InstrPushStackNoMark(base);
}

/* Entry to a plan node. If you modify this, check ExecProcNodeInstr. */
void
InstrStartNode(NodeInstrumentation *instr)
{
	InstrStartChild(&instr->instr);
}

/*
 * Count the tuples returned by a plan node call, and remember the time it
 * took to get to the first tuple of this cycle (which InstrEndLoop turns into
 * the node's startup time).  Must be called after the node's timer has been
 * stopped for this call.
 *
 * Shared by InstrStopNode and the specialized ExecProcNode wrappers below,
 * so that both account in exactly the same way.
 */
static inline void
InstrCountNodeTuples(NodeInstrumentation *instr, double nTuples)
{
	double		save_tuplecount = instr->tuplecount;

	/* count the returned tuples */
	instr->tuplecount += nTuples;

	/* Is this the first tuple of this cycle? */
	if (!instr->running)
	{
		instr->running = true;
		instr->firsttuple = instr->counter;
	}
	else
	{
		/*
		 * In async mode, if the plan node hadn't emitted any tuples before,
		 * this might be the first tuple
		 */
		if (instr->async_mode && save_tuplecount < 1.0)
			instr->firsttuple = instr->counter;
	}
}

/* Exit from a plan node */
void
InstrStopNode(NodeInstrumentation *instr, double nTuples)
{
	/*
	 * Note that in contrast to InstrStop() the time is accumulated into
	 * NodeInstrumentation->counter, with total only getting updated in
	 * InstrEndLoop.  We need the separate counter variable because we need to
	 * calculate start-up time for the first tuple in each cycle, and then
	 * accumulate it together.
	 */
	InstrStopChild(&instr->instr, &instr->counter);

	InstrCountNodeTuples(instr, nTuples);
}

/*
 * ExecProcNode wrappers that perform instrumentation calls.  By keeping
 * them in separate functions, we avoid overhead in the normal case where
 * no instrumentation is wanted.
 *
 * These functions are equivalent to running ExecProcNodeReal wrapped in
 * InstrStartNode and InstrStopNode, but avoid the conditionals in the hot path
 * by checking the instrumentation options when the ExecProcNode pointer gets
 * first set, and then using a special-purpose function for each. This results
 * in a more optimized set of compiled instructions.
 *
 * This is implemented in instrument.c as all the functions it calls directly
 * are here, allowing them to be inlined even when not using LTO.
 */

/* Simplified pop: restore saved state instead of re-deriving from array */
static inline void
InstrPopStackTo(Instrumentation *instr, Instrumentation *prev)
{
	Assert(instr_stack.stack_size > 0);
	Assert(instr_stack.entries[instr_stack.stack_size - 1] == instr);
	Assert(instr_stack.stack_size > 1 ? instr_stack.entries[instr_stack.stack_size - 2] == prev : &instr_top == prev);
	instr_stack.stack_size--;
	instr_stack.current = prev;
}

static pg_always_inline TupleTableSlot *
ExecProcNodeInstr(PlanState *node, bool need_timer, bool need_stack, bool mark)
{
	NodeInstrumentation *instr = node->instrument;
	Instrumentation *prev = instr_stack.current;
	TupleTableSlot *result;

	if (need_stack)
	{
		InstrPushStackNoMark(&instr->instr);
		if (mark)
			instr->instr.touched = true;
	}
	if (need_timer)
		InstrStartTimer(&instr->instr);

	result = node->ExecProcNodeReal(node);

	if (need_timer)
		InstrStopTimer(&instr->instr, &instr->counter);
	if (need_stack)
		InstrPopStackTo(&instr->instr, prev);

	InstrCountNodeTuples(instr, TupIsNull(result) ? 0.0 : 1.0);

	return result;
}

static TupleTableSlot *
ExecProcNodeInstrFull(PlanState *node)
{
	return ExecProcNodeInstr(node, true, true, false);
}

static TupleTableSlot *
ExecProcNodeInstrRowsStackOnly(PlanState *node)
{
	return ExecProcNodeInstr(node, false, true, false);
}

static TupleTableSlot *
ExecProcNodeInstrRowsTimerOnly(PlanState *node)
{
	return ExecProcNodeInstr(node, true, false, false);
}

static TupleTableSlot *
ExecProcNodeInstrRowsOnly(PlanState *node)
{
	return ExecProcNodeInstr(node, false, false, false);
}

/* Variants for nodes of queries that pass on usage after each run */
static TupleTableSlot *
ExecProcNodeInstrFullMark(PlanState *node)
{
	return ExecProcNodeInstr(node, true, true, true);
}

static TupleTableSlot *
ExecProcNodeInstrRowsStackOnlyMark(PlanState *node)
{
	return ExecProcNodeInstr(node, false, true, true);
}

/*
 * Returns an ExecProcNode wrapper that performs instrumentation calls,
 * tailored to the instrumentation options enabled for the node.
 */
ExecProcNodeMtd
InstrNodeSetupExecProcNode(NodeInstrumentation *instr)
{
	bool		need_timer = instr->instr.need_timer;
	bool		need_stack = instr->instr.need_stack;
	bool		mark = instr->instr.track_touched;

	if (need_timer && need_stack)
		return mark ? ExecProcNodeInstrFullMark : ExecProcNodeInstrFull;
	else if (need_stack)
		return mark ? ExecProcNodeInstrRowsStackOnlyMark : ExecProcNodeInstrRowsStackOnly;
	else if (need_timer)
		return ExecProcNodeInstrRowsTimerOnly;
	else
		return ExecProcNodeInstrRowsOnly;
}

/* Update tuple count */
void
InstrUpdateTupleCount(NodeInstrumentation *instr, double nTuples)
{
	/* count the returned tuples */
	instr->tuplecount += nTuples;
}

/* Finish a run cycle for a plan node */
void
InstrEndLoop(NodeInstrumentation *instr)
{
	/* Skip if nothing has happened, or already shut down */
	if (!instr->running)
		return;

	if (!INSTR_TIME_IS_ZERO(instr->instr.starttime))
		elog(ERROR, "InstrEndLoop called on running node");

	/* Accumulate per-cycle statistics into totals */
	INSTR_TIME_ADD(instr->startup, instr->firsttuple);
	INSTR_TIME_ADD(instr->instr.total, instr->counter);
	instr->ntuples += instr->tuplecount;
	instr->nloops += 1;

	/* Reset for next cycle (if any) */
	instr->running = false;
	INSTR_TIME_SET_ZERO(instr->instr.starttime);
	INSTR_TIME_SET_ZERO(instr->counter);
	INSTR_TIME_SET_ZERO(instr->firsttuple);
	instr->tuplecount = 0;
}

/*
 * Aggregate node instrumentation, e.g. a parallel worker's stats into its
 * shared memory slot, or for display purposes.  Must be called after
 * InstrEndLoop.
 */
void
InstrAggNode(NodeInstrumentation *dst, NodeInstrumentation *add)
{
	Assert(!add->running);

	INSTR_TIME_ADD(dst->startup, add->startup);
	INSTR_TIME_ADD(dst->instr.total, add->instr.total);
	dst->ntuples += add->ntuples;
	dst->ntuples2 += add->ntuples2;
	dst->nloops += add->nloops;
	dst->nfiltered1 += add->nfiltered1;
	dst->nfiltered2 += add->nfiltered2;

	if (add->instr.need_stack)
	{
		BufferUsageAdd(&dst->instr.bufusage, &add->instr.bufusage);
		WalUsageAdd(&dst->instr.walusage, &add->instr.walusage);
	}
}

/*
 * Trigger instrumentation handling
 *
 * There are two kinds of trigger entries.  Those from InstrAllocTrigger only
 * measure the time spent in a trigger and count its firings.  Such a trigger
 * has no stack entry, so its buffer/WAL usage is recorded in whichever entry
 * is current while it runs, e.g. the plan node that fired it.
 *
 * Those from InstrAllocTriggerChildren also track the trigger's buffer/WAL
 * usage, when requested.  For that, the trigger's entry goes on the
 * instrumentation stack while the trigger runs, like that of a plan node, and
 * is a child entry of the query's entry like it.  Its counters are thus not
 * included in the plan node that fired the trigger.  See
 * ExecInitTriggerInstrumentation for which triggers get these.
 *
 * Triggers of an instrumented query fire while the executor runs it, i.e.
 * while its query entry is running (see InstrQueryStart).
 */
TriggerInstrumentation *
InstrAllocTrigger(int n, int instrument_options)
{
	TriggerInstrumentation *tginstr = palloc0_array(TriggerInstrumentation, n);
	int			i;

	/* only time and firings, see above */
	for (i = 0; i < n; i++)
		InstrInitChild(&tginstr[i].instr,
					   instrument_options & INSTRUMENT_TIMER);

	return tginstr;
}

TriggerInstrumentation *
InstrAllocTriggerChildren(QueryInstrumentation *qinstr, int n,
						  int instrument_options)
{
	TriggerInstrumentation *tginstr;
	int			i;

	tginstr = MemoryContextAllocZero(InstrQueryGetContext(qinstr),
									 n * sizeof(TriggerInstrumentation));

	for (i = 0; i < n; i++)
	{
		InstrInitChild(&tginstr[i].instr, instrument_options);

		/* see Instrumentation.nested_worker_usage */
		tginstr[i].instr.nested_workers = tginstr[i].instr.need_stack;

		InstrQueryRememberChild(qinstr, &tginstr[i].instr);
	}

	return tginstr;
}

void
InstrStartTrigger(TriggerInstrumentation *tginstr)
{
	InstrStartChild(&tginstr->instr);
}

void
InstrStopTrigger(TriggerInstrumentation *tginstr, int64 firings)
{
	InstrStopChild(&tginstr->instr, &tginstr->instr.total);
	tginstr->firings += firings;
}

/* start instrumentation during parallel worker startup */
QueryInstrumentation *
InstrStartParallelQuery(void)
{
	QueryInstrumentation *qinstr = InstrQueryAlloc(INSTRUMENT_BUFFERS | INSTRUMENT_WAL);

	InstrQueryStart(qinstr);
	return qinstr;
}

/*
 * Report what a parallel worker did, to be handed to the leader.  The totals
 * include what the worker's plan nodes did.
 *
 * This releases the entry, so the caller must not use it afterwards.
 */
void
InstrEndParallelQuery(QueryInstrumentation *qinstr, BufferUsage *bufusage, WalUsage *walusage)
{
	InstrQueryStopFinalize(qinstr);
	memcpy(bufusage, &qinstr->instr.bufusage, sizeof(BufferUsage));
	memcpy(walusage, &qinstr->instr.walusage, sizeof(WalUsage));
	InstrQueryFree(qinstr);
}

/*
 * Import what parallel workers did on behalf of a statement that has no query
 * entry of its own, or of a parallel index build or vacuum.
 *
 * The usage goes to the innermost running query entry (InstrQueryCurrent),
 * and to the display-only worker part of the current entry, i.e. what ran the
 * nested statement.  Without a running query entry, nobody is interested.
 */
void
InstrAccumParallelQuery(BufferUsage *bufusage, WalUsage *walusage)
{
	QueryInstrumentation *qinstr = InstrQueryCurrent();

	if (qinstr == NULL)
		return;

	/* The current entry, if it keeps a worker part, belongs to qinstr */
	InstrAddNestedWorkerUsage(instr_stack.current, qinstr, bufusage, walusage);

	InstrQueryAddToWorkerPart(qinstr, bufusage, walusage);
}

/*
 * Import what the parallel workers of a statement did into its query entry.
 *
 * Nothing is attributed to a plan node of the statement itself: the leader
 * shows what the workers did on each node from the per-worker copies it
 * retrieves (see ExecParallelRetrieveInstrumentation).
 *
 * A statement that nobody asked to instrument has no query entry; this is
 * then the same as InstrAccumParallelQuery.
 */
void
InstrQueryAddWorkerUsage(QueryInstrumentation *qinstr,
						 BufferUsage *bufusage, WalUsage *walusage)
{
	if (qinstr == NULL)
	{
		InstrAccumParallelQuery(bufusage, walusage);
		return;
	}

	/*
	 * Once the entry is finalized, its worker part has been passed on, and
	 * what is added now would reach nobody.  Workers are expected to be shut
	 * down before that, at the end of ExecutorRun.
	 */
	Assert(!qinstr->finalized);

	InstrQueryAddToWorkerPart(qinstr, bufusage, walusage);
}

/*
 * dst += add
 *
 * Always inlined within this file, where it's used for computing statement
 * totals; dst and add never overlap, which lets the compiler vectorize it.
 */
pg_always_inline void
BufferUsageAdd(BufferUsage *pg_restrict dst, const BufferUsage *pg_restrict add)
{
	dst->shared_blks_hit += add->shared_blks_hit;
	dst->shared_blks_read += add->shared_blks_read;
	dst->shared_blks_dirtied += add->shared_blks_dirtied;
	dst->shared_blks_written += add->shared_blks_written;
	dst->local_blks_hit += add->local_blks_hit;
	dst->local_blks_read += add->local_blks_read;
	dst->local_blks_dirtied += add->local_blks_dirtied;
	dst->local_blks_written += add->local_blks_written;
	dst->temp_blks_read += add->temp_blks_read;
	dst->temp_blks_written += add->temp_blks_written;
	INSTR_TIME_ADD(dst->shared_blk_read_time, add->shared_blk_read_time);
	INSTR_TIME_ADD(dst->shared_blk_write_time, add->shared_blk_write_time);
	INSTR_TIME_ADD(dst->local_blk_read_time, add->local_blk_read_time);
	INSTR_TIME_ADD(dst->local_blk_write_time, add->local_blk_write_time);
	INSTR_TIME_ADD(dst->temp_blk_read_time, add->temp_blk_read_time);
	INSTR_TIME_ADD(dst->temp_blk_write_time, add->temp_blk_write_time);
}

/* helper functions for WAL usage accumulation; see BufferUsageAdd */
pg_always_inline void
WalUsageAdd(WalUsage *pg_restrict dst, const WalUsage *pg_restrict add)
{
	dst->wal_bytes += add->wal_bytes;
	dst->wal_records += add->wal_records;
	dst->wal_fpi += add->wal_fpi;
	dst->wal_fpi_bytes += add->wal_fpi_bytes;
	dst->wal_buffers_full += add->wal_buffers_full;
}

inline void
WalUsageAccumDiff(WalUsage *pg_restrict dst,
				  const WalUsage *pg_restrict add,
				  const WalUsage *pg_restrict sub)
{
	dst->wal_bytes += add->wal_bytes - sub->wal_bytes;
	dst->wal_records += add->wal_records - sub->wal_records;
	dst->wal_fpi += add->wal_fpi - sub->wal_fpi;
	dst->wal_fpi_bytes += add->wal_fpi_bytes - sub->wal_fpi_bytes;
	dst->wal_buffers_full += add->wal_buffers_full - sub->wal_buffers_full;
}

/* GUC hooks for timing_clock_source */

bool
check_timing_clock_source(int *newval, void **extra, GucSource source)
{
	/*
	 * Do nothing if timing is not initialized. This is only expected on child
	 * processes in EXEC_BACKEND builds, as GUC hooks can be called during
	 * InitializeGUCOptions() before InitProcessGlobals() has had a chance to
	 * run pg_initialize_timing(). Instead, TSC will be initialized via
	 * restore_backend_variables.
	 */
#ifdef EXEC_BACKEND
	if (!timing_initialized)
		return true;
#else
	Assert(timing_initialized);
#endif

#if PG_INSTR_TSC_CLOCK
	pg_initialize_timing_tsc();

	if (*newval == TIMING_CLOCK_SOURCE_TSC && timing_tsc_frequency_khz <= 0)
	{
		GUC_check_errdetail("TSC is not supported as timing clock source");
		return false;
	}
#endif

	return true;
}

void
assign_timing_clock_source(int newval, void *extra)
{
#ifdef EXEC_BACKEND
	if (!timing_initialized)
		return;
#else
	Assert(timing_initialized);
#endif

	/*
	 * Ignore the return code since the check hook already verified TSC is
	 * usable if it's explicitly requested.
	 */
	pg_set_timing_clock_source(newval);
}

const char *
show_timing_clock_source(void)
{
	switch (timing_clock_source)
	{
		case TIMING_CLOCK_SOURCE_AUTO:
#if PG_INSTR_TSC_CLOCK
			if (pg_current_timing_clock_source() == TIMING_CLOCK_SOURCE_TSC)
				return "auto (tsc)";
#endif
			return "auto (system)";
		case TIMING_CLOCK_SOURCE_SYSTEM:
			return "system";
#if PG_INSTR_TSC_CLOCK
		case TIMING_CLOCK_SOURCE_TSC:
			return "tsc";
#endif
	}

	/* unreachable */
	return "?";
}
