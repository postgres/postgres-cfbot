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

BufferUsage pgBufferUsage;
static BufferUsage save_pgBufferUsage;
WalUsage	pgWalUsage;
static WalUsage save_pgWalUsage;

/*
 * Running totals of the buffer/WAL usage this process imported from parallel
 * workers as their leader (see InstrAccumParallelQuery).  This is kept apart
 * from the process' own activity, as each worker reports its activity to the
 * cumulative statistics system itself.
 *
 * A QueryInstrumentation diffs these counters as well, so that the totals of
 * a statement can cover what was done on its behalf, see InstrQueryUsage.
 */
static BufferUsage pgWorkerBufferUsage;
static WalUsage pgWorkerWalUsage;

/*
 * Number of times usage was imported from parallel workers.  This lets a
 * query entry that no workers were involved in skip everything related to
 * the worker counters.
 */
static uint64 worker_imports = 0;

static void InstrQuerySaveWorkerStart(QueryInstrumentation *qinstr);
static void InstrAddWorkerDiff(BufferUsage *bufusage, WalUsage *walusage,
							   const QueryInstrumentation *qinstr);
static void InstrAddNestedWorkerUsage(Instrumentation *entry,
									  QueryInstrumentation *owner,
									  const BufferUsage *bufusage,
									  const WalUsage *walusage);
static void InstrAddNestedWorkerDiff(Instrumentation *entry,
									 const QueryInstrumentation *qinstr);

Instrumentation instr_sink;

InstrStackState instr_stack = {
	.stack_space = 0,
	.stack_size = 0,
	.entries = NULL,
	.current = &instr_sink,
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

/* General purpose instrumentation handling */
Instrumentation *
InstrAlloc(int instrument_options)
{
	Instrumentation *instr = palloc0_object(Instrumentation);

	InstrInitOptions(instr, instrument_options);
	return instr;
}

void
InstrInitOptions(Instrumentation *instr, int instrument_options)
{
	instr->need_bufusage = (instrument_options & INSTRUMENT_BUFFERS) != 0;
	instr->need_walusage = (instrument_options & INSTRUMENT_WAL) != 0;
	instr->need_timer = (instrument_options & INSTRUMENT_TIMER) != 0;
	/* never goes on the stack, see InstrInitChild for that */
	instr->need_stack = false;
}

static inline void
InstrStartTimer(Instrumentation *instr)
{
	if (!INSTR_TIME_IS_ZERO(instr->starttime))
		elog(ERROR, "InstrStart called twice in a row");

	INSTR_TIME_SET_CURRENT_FAST(instr->starttime);
}

static inline void
InstrStopTimer(Instrumentation *instr, instr_time *accum_time)
{
	instr_time	endtime;

	if (INSTR_TIME_IS_ZERO(instr->starttime))
		elog(ERROR, "InstrStop called without start");

	INSTR_TIME_SET_CURRENT_FAST(endtime);
	INSTR_TIME_ACCUM_DIFF(*accum_time, endtime, instr->starttime);

	INSTR_TIME_SET_ZERO(instr->starttime);
}

inline void
InstrStart(Instrumentation *instr)
{
	/* entries that go on the stack are started by their own functions */
	Assert(!instr->need_stack);

	if (instr->need_timer)
		InstrStartTimer(instr);

	/* save buffer usage totals at start, if needed */
	if (instr->need_bufusage)
		instr->bufusage_start = pgBufferUsage;

	if (instr->need_walusage)
		instr->walusage_start = pgWalUsage;
}

void
InstrStop(Instrumentation *instr)
{
	/* update the time only if the timer was requested */
	if (instr->need_timer)
		InstrStopTimer(instr, &instr->total);

	/* Add delta of buffer usage since InstrStart to the totals */
	if (instr->need_bufusage)
		BufferUsageAccumDiff(&instr->bufusage,
							 &pgBufferUsage, &instr->bufusage_start);

	if (instr->need_walusage)
		WalUsageAccumDiff(&instr->walusage,
						  &pgWalUsage, &instr->walusage_start);
}

/*
 * Child instrumentation handling
 *
 * These are for the stack entries that record what a part of a statement did,
 * i.e. the child entries of a query entry, which go on the instrumentation
 * stack for that if buffer/WAL usage is requested, instead of diffing the
 * global counters.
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
	entry->need_bufusage = false;
	entry->need_walusage = false;
	entry->need_stack = InstrNeedStack(instrument_options);
}

/*
 * Start the timer, and enter the entry onto the instrumentation stack.  (The
 * specialized ExecProcNode wrappers below don't use this.)
 */
static inline void
InstrStartChild(Instrumentation *entry)
{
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

/* Query instrumentation handling */

/*
 * Initialize a query entry in caller-provided memory.  Such an entry cannot
 * have child entries, instead use InstrQueryAlloc for that.
 */
void
InstrQueryInit(QueryInstrumentation *qinstr, int total_options)
{
	memset(qinstr, 0, sizeof(QueryInstrumentation));
	InstrInitOptions(&qinstr->instr, total_options);
}

/*
 * Start measuring with a query entry.
 *
 * The statement's totals are measured like with any Instrumentation, by
 * diffing the global counters.
 *
 * If the entry's child entries go on the instrumentation stack, the entry
 * also becomes the innermost running one, and until InstrQueryStop, activity
 * outside of its child entries goes to instr_sink.
 */
void
InstrQueryStart(QueryInstrumentation *qinstr)
{
	/* Make room first, so that we cannot fail half way through */
	if (qinstr->need_stack &&
		instr_stack.stack_size == instr_stack.stack_space)
		InstrStackGrow();

	InstrStart(&qinstr->instr);

	/*
	 * Likewise for what was imported from parallel workers.  As long as the
	 * process never imported anything, those counters are all zero, like
	 * worker_start.
	 */
	qinstr->worker_imports_start = worker_imports;
	if (unlikely(worker_imports != 0))
		InstrQuerySaveWorkerStart(qinstr);

	if (qinstr->need_stack)
	{
		Assert(!qinstr->running);

		/* what the entry that is current now is to be given later */
		qinstr->usage_start.bufusage = pgBufferUsage;
		qinstr->usage_start.walusage = pgWalUsage;

		qinstr->stack_base = instr_stack.stack_size;
		qinstr->parent_query = instr_stack.current_query;
		instr_stack.current_query = qinstr;
		qinstr->running = true;

		/*
		 * Make the sink current.  InstrQueryStop gives the entry that was
		 * current so far everything this statement did, so none of it must
		 * reach that entry directly as well.  That would otherwise happen
		 * with what is done while none of the child entries is on the stack,
		 * e.g. by a DestReceiver that inserts the rows it is given.
		 */
		InstrPushStack(&instr_sink);
	}
}

/*
 * Stop a running query entry: reset the stack to where it was when the entry
 * was started, and add what the global counters advanced by since, i.e.
 * everything that happened in between, whichever entry recorded it, to the
 * entry that is current again.
 *
 * This is also how an entry that an error abandoned is stopped, when it is
 * released.  Entries that were started within this one and abandoned along
 * with it are still marked as running at that point, and are marked as
 * stopped here as well.  That is all they need: what they did is part of
 * what the global counters advanced by since this entry was started.
 */
static void
InstrQueryStopInternal(QueryInstrumentation *qinstr)
{
	Instrumentation *prev;

	Assert(qinstr->running);

	/*
	 * Normally this is the innermost running entry.  Only after an error can
	 * entries that were started within it still be marked as running: they
	 * were abandoned along with it, so mark them as stopped as well.
	 */
	while (instr_stack.current_query != qinstr)
	{
		QueryInstrumentation *inner = instr_stack.current_query;

		Assert(inner != NULL && inner->running);
		inner->running = false;
		instr_stack.current_query = inner->parent_query;
	}

	qinstr->running = false;
	instr_stack.current_query = qinstr->parent_query;

	Assert(qinstr->stack_base < instr_stack.stack_size);
	instr_stack.stack_size = qinstr->stack_base;
	prev = instr_stack.stack_size > 0
		? instr_stack.entries[instr_stack.stack_size - 1]
		: &instr_sink;
	instr_stack.current = prev;

	/* Nobody is interested in what the sink would get */
	if (prev == &instr_sink)
		return;

	/*
	 * Pass everything this process did while the statement ran, including in
	 * statements nested within it, to the entry that is current again:
	 * typically the plan node or trigger that ran the statement.  We don't
	 * need to worry about going further: the enclosing statement diffs the
	 * global counters itself, and EXPLAIN adds a plan node's counters into
	 * those of its parents when displaying them.
	 */
	BufferUsageAccumDiff(&prev->bufusage,
						 &pgBufferUsage, &qinstr->usage_start.bufusage);
	WalUsageAccumDiff(&prev->walusage,
					  &pgWalUsage, &qinstr->usage_start.walusage);

	/*
	 * What parallel workers did in the meantime, if any, goes to the entry's
	 * worker part, which keeps its own counters to what this process did.
	 */
	if (unlikely(worker_imports != qinstr->worker_imports_start))
		InstrAddNestedWorkerDiff(prev, qinstr);
}

void
InstrQueryStop(QueryInstrumentation *qinstr)
{
	InstrStop(&qinstr->instr);

	/*
	 * Unless no parallel workers were involved, add what they did, of the
	 * kinds of usage that the entry tracks for the process itself.
	 */
	if (unlikely(worker_imports != qinstr->worker_imports_start))
	{
		InstrAddWorkerDiff(qinstr->instr.need_bufusage ?
						   &qinstr->worker_usage.bufusage : NULL,
						   qinstr->instr.need_walusage ?
						   &qinstr->worker_usage.walusage : NULL,
						   qinstr);
		qinstr->has_worker_usage = true;
	}

	if (qinstr->need_stack)
	{
		/* stopped by the code that started it, with nothing left above it */
		Assert(instr_stack.current_query == qinstr);
		Assert(instr_stack.stack_size == qinstr->stack_base + 1);
		Assert(instr_stack.current == &instr_sink);

		InstrQueryStopInternal(qinstr);
	}
}

/*
 * Buffer/WAL usage of a statement so far, as of the last InstrQueryStop.
 *
 * 'include_workers' says whose activity is wanted: only what this process
 * did itself, or also what parallel workers did on the statement's behalf,
 * which is what a statement's totals are usually understood to be.  A kind of
 * usage that the entry was not asked to track is returned as zero.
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

	/*
	 * If an error abandoned the entry while it was running, stop it now. The
	 * entry that was current when it was started is given what happened
	 * since.  If that belongs to code that goes on running, e.g. the plan
	 * node of a statement that ran a function which caught the error, that is
	 * what it is supposed to show; if it belongs to another abandoned
	 * statement, nobody is going to look at it, and it is still allocated, as
	 * its own query entry has not been released yet, or this one would no
	 * longer be marked as running.
	 *
	 * The order in which the resource owner releases the entries of nested
	 * statements thus does not matter.  As the entries on the stack above
	 * where this one started are the child entries about to be freed, this
	 * also ensures that the stack never points into freed memory.
	 */
	if (qinstr->running)
		InstrQueryStopInternal(qinstr);

	pfree(qinstr);

	if (instr_cxt != NULL)
		MemoryContextDelete(instr_cxt);
}

static void
ResOwnerReleaseInstrumentation(Datum res)
{
	InstrQueryRelease((QueryInstrumentation *) DatumGetPointer(res));
}

/*
 * Allocate a query entry that can have child entries, to be released with
 * InstrQueryFree.
 *
 * 'instrument_options' is what its child entries are going to track, which
 * determines whether they go on the instrumentation stack, and 'total_options'
 * is what is wanted for the statement as a whole (see InstrQueryUsage).
 *
 * The entry is handed to the current ResourceOwner right away, which releases
 * it on abort.
 */
QueryInstrumentation *
InstrQueryAlloc(int instrument_options, int total_options)
{
	QueryInstrumentation *qinstr;

	Assert(CurrentResourceOwner != NULL);

	/* Make sure we can't fail between allocating and registering the entry */
	ResourceOwnerEnlarge(CurrentResourceOwner);

	qinstr = MemoryContextAlloc(TopMemoryContext,
								sizeof(QueryInstrumentation));
	InstrQueryInit(qinstr, total_options);
	qinstr->need_stack = InstrNeedStack(instrument_options);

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
	Assert(qinstr->owner != NULL);

	ResourceOwnerForget(qinstr->owner, PointerGetDatum(qinstr),
						&instrumentation_resowner_desc);
	InstrQueryRelease(qinstr);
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
	if (qinstr->owner == NULL)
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
 * Handling of what was imported from parallel workers, kept out of line so
 * that it doesn't affect the code generated for the common case, where the
 * process imported nothing while the entry was running.
 */
static pg_noinline void
InstrQuerySaveWorkerStart(QueryInstrumentation *qinstr)
{
	qinstr->worker_start.bufusage = pgWorkerBufferUsage;
	qinstr->worker_start.walusage = pgWorkerWalUsage;
}

static pg_noinline void
InstrAddWorkerDiff(BufferUsage *bufusage, WalUsage *walusage,
				   const QueryInstrumentation *qinstr)
{
	if (bufusage)
		BufferUsageAccumDiff(bufusage,
							 &pgWorkerBufferUsage, &qinstr->worker_start.bufusage);
	if (walusage)
		WalUsageAccumDiff(walusage,
						  &pgWorkerWalUsage, &qinstr->worker_start.walusage);
}

/*
 * Add what the workers of a nested statement did to the worker part of the
 * entry that ran the statement, if it keeps one (see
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

/*
 * Add what was imported from parallel workers while 'qinstr' was running to
 * the worker part of 'entry', the entry that was current when 'qinstr' was
 * started (see InstrAddNestedWorkerUsage).  This is done when stopping
 * 'qinstr', once the query entry that 'entry' is a child of is the innermost
 * running one again, as that is what provides the memory.
 */
static pg_noinline void
InstrAddNestedWorkerDiff(Instrumentation *entry,
						 const QueryInstrumentation *qinstr)
{
	InstrUsage	diff = {0};

	InstrAddWorkerDiff(&diff.bufusage, &diff.walusage, qinstr);
	InstrAddNestedWorkerUsage(entry, instr_stack.current_query,
							  &diff.bufusage, &diff.walusage);
}

/* Node instrumentation handling */

/*
 * Allocate a child entry of a query entry, for measuring the buffer/WAL usage
 * of a part of a plan node separately from the rest of it, e.g. the table
 * accesses of an index scan.  The caller pushes it around the activity to
 * measure (InstrPushStack/InstrPopStack), which must be while the plan node
 * runs, and thereby while the query entry is running (see InstrQueryStart).
 */
Instrumentation *
InstrAllocChild(QueryInstrumentation *qinstr, int instrument_options)
{
	Instrumentation *entry;

	Assert(InstrNeedStack(instrument_options));

	entry = MemoryContextAllocZero(InstrQueryGetContext(qinstr),
								   sizeof(Instrumentation));
	InstrInitChild(entry, instrument_options);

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
	Assert(instr_stack.stack_size > 1 ? instr_stack.entries[instr_stack.stack_size - 2] == prev : &instr_sink == prev);
	instr_stack.stack_size--;
	instr_stack.current = prev;
}

static pg_always_inline TupleTableSlot *
ExecProcNodeInstr(PlanState *node, bool need_timer, bool need_stack)
{
	NodeInstrumentation *instr = node->instrument;
	Instrumentation *prev = instr_stack.current;
	TupleTableSlot *result;

	if (need_stack)
		InstrPushStack(&instr->instr);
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
	return ExecProcNodeInstr(node, true, true);
}

static TupleTableSlot *
ExecProcNodeInstrRowsStackOnly(PlanState *node)
{
	return ExecProcNodeInstr(node, false, true);
}

static TupleTableSlot *
ExecProcNodeInstrRowsTimerOnly(PlanState *node)
{
	return ExecProcNodeInstr(node, true, false);
}

static TupleTableSlot *
ExecProcNodeInstrRowsOnly(PlanState *node)
{
	return ExecProcNodeInstr(node, false, false);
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

	if (need_timer && need_stack)
		return ExecProcNodeInstrFull;
	else if (need_stack)
		return ExecProcNodeInstrRowsStackOnly;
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

/* note current values during parallel executor startup */
void
InstrStartParallelQuery(void)
{
	save_pgBufferUsage = pgBufferUsage;
	save_pgWalUsage = pgWalUsage;
}

/*
 * Report usage after parallel executor shutdown.  The totals include what the
 * worker's plan nodes did, since the global counters are kept updated
 * alongside the instrumentation stack.
 */
void
InstrEndParallelQuery(BufferUsage *bufusage, WalUsage *walusage)
{
	memset(bufusage, 0, sizeof(BufferUsage));
	BufferUsageAccumDiff(bufusage, &pgBufferUsage, &save_pgBufferUsage);
	memset(walusage, 0, sizeof(WalUsage));
	WalUsageAccumDiff(walusage, &pgWalUsage, &save_pgWalUsage);
}

/*
 * Import what a parallel worker did, in its leader.  This is for parallel
 * index builds and parallel vacuum, and for a parallel query whose statement
 * has no query entry running (see InstrQueryAddWorkerUsage otherwise).
 *
 * Each worker reports its own activity to the cumulative statistics system,
 * so this must never reach the counters of the leader's own activity.  The
 * usage goes to the separate counters of what was imported from workers,
 * which the totals of the statements being run include (see
 * InstrQueryUsage).
 *
 * For display, it is also added to the worker part of whatever entry is
 * current on the stack, e.g. the plan node of an enclosing statement that ran
 * this one through a function.
 */
void
InstrAccumParallelQuery(BufferUsage *bufusage, WalUsage *walusage)
{
	BufferUsageAdd(&pgWorkerBufferUsage, bufusage);
	WalUsageAdd(&pgWorkerWalUsage, walusage);
	worker_imports++;

	/* The current entry, if it keeps a worker part, belongs to that entry */
	InstrAddNestedWorkerUsage(instr_stack.current, instr_stack.current_query,
							  bufusage, walusage);
}

/*
 * Import what a parallel worker of a statement did, given the query entry of
 * the statement, if it has one.
 *
 * If that entry is running, i.e. the statement is instrumented per node with
 * buffer/WAL usage and is being run right now, the usage only goes to the
 * counters of what was imported from workers.  The leader shows what the
 * workers did with the plan nodes they ran, from the per-node statistics it
 * retrieves (see ExecParallelRetrieveInstrumentation), while the current
 * stack entry is typically the Gather node, which EXPLAIN would then show
 * that activity in twice.  The entry that ran the statement gets the usage
 * when the entry is stopped, like everything else the statement did.
 *
 * Otherwise, e.g. if the plan is only shut down in ExecutorEnd, this is the
 * same as InstrAccumParallelQuery.
 */
void
InstrQueryAddWorkerUsage(QueryInstrumentation *qinstr,
						 BufferUsage *bufusage, WalUsage *walusage)
{
	if (qinstr == NULL || !qinstr->running)
	{
		InstrAccumParallelQuery(bufusage, walusage);
		return;
	}

	BufferUsageAdd(&pgWorkerBufferUsage, bufusage);
	WalUsageAdd(&pgWorkerWalUsage, walusage);
	worker_imports++;
}

/* dst += add */
void
BufferUsageAdd(BufferUsage *dst, const BufferUsage *add)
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

/* dst += add - sub */
inline void
BufferUsageAccumDiff(BufferUsage *pg_restrict dst,
					 const BufferUsage *pg_restrict add,
					 const BufferUsage *pg_restrict sub)
{
	dst->shared_blks_hit += add->shared_blks_hit - sub->shared_blks_hit;
	dst->shared_blks_read += add->shared_blks_read - sub->shared_blks_read;
	dst->shared_blks_dirtied += add->shared_blks_dirtied - sub->shared_blks_dirtied;
	dst->shared_blks_written += add->shared_blks_written - sub->shared_blks_written;
	dst->local_blks_hit += add->local_blks_hit - sub->local_blks_hit;
	dst->local_blks_read += add->local_blks_read - sub->local_blks_read;
	dst->local_blks_dirtied += add->local_blks_dirtied - sub->local_blks_dirtied;
	dst->local_blks_written += add->local_blks_written - sub->local_blks_written;
	dst->temp_blks_read += add->temp_blks_read - sub->temp_blks_read;
	dst->temp_blks_written += add->temp_blks_written - sub->temp_blks_written;
	INSTR_TIME_ACCUM_DIFF(dst->shared_blk_read_time,
						  add->shared_blk_read_time, sub->shared_blk_read_time);
	INSTR_TIME_ACCUM_DIFF(dst->shared_blk_write_time,
						  add->shared_blk_write_time, sub->shared_blk_write_time);
	INSTR_TIME_ACCUM_DIFF(dst->local_blk_read_time,
						  add->local_blk_read_time, sub->local_blk_read_time);
	INSTR_TIME_ACCUM_DIFF(dst->local_blk_write_time,
						  add->local_blk_write_time, sub->local_blk_write_time);
	INSTR_TIME_ACCUM_DIFF(dst->temp_blk_read_time,
						  add->temp_blk_read_time, sub->temp_blk_read_time);
	INSTR_TIME_ACCUM_DIFF(dst->temp_blk_write_time,
						  add->temp_blk_write_time, sub->temp_blk_write_time);
}

/* helper functions for WAL usage accumulation */
void
WalUsageAdd(WalUsage *dst, const WalUsage *add)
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
