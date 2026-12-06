/*-------------------------------------------------------------------------
 *
 * instrument.h
 *	  definitions for run-time statistics collection
 *
 *
 * Copyright (c) 2001-2026, PostgreSQL Global Development Group
 *
 * src/include/executor/instrument.h
 *
 *-------------------------------------------------------------------------
 */
#ifndef INSTRUMENT_H
#define INSTRUMENT_H

#include "portability/instr_time.h"


/*
 * BufferUsage and WalUsage counters.
 *
 * The session totals in instr_top keep being incremented infinitely, i.e.,
 * must never be reset to zero, so that we can calculate how much the counters
 * are incremented in an arbitrary period.  The counters of other
 * instrumentation entries start out as zero, and those of an entry that
 * passes on its usage after each run are zeroed in between (see
 * InstrQueryPassOnEachRun).
 */
typedef struct BufferUsage
{
	int64		shared_blks_hit;	/* # of shared buffer hits */
	int64		shared_blks_read;	/* # of shared disk blocks read */
	int64		shared_blks_dirtied;	/* # of shared blocks dirtied */
	int64		shared_blks_written;	/* # of shared disk blocks written */
	int64		local_blks_hit; /* # of local buffer hits */
	int64		local_blks_read;	/* # of local disk blocks read */
	int64		local_blks_dirtied; /* # of local blocks dirtied */
	int64		local_blks_written; /* # of local disk blocks written */
	int64		temp_blks_read; /* # of temp blocks read */
	int64		temp_blks_written;	/* # of temp blocks written */
	instr_time	shared_blk_read_time;	/* time spent reading shared blocks */
	instr_time	shared_blk_write_time;	/* time spent writing shared blocks */
	instr_time	local_blk_read_time;	/* time spent reading local blocks */
	instr_time	local_blk_write_time;	/* time spent writing local blocks */
	instr_time	temp_blk_read_time; /* time spent reading temp blocks */
	instr_time	temp_blk_write_time;	/* time spent writing temp blocks */
} BufferUsage;

/*
 * WalUsage tracks only WAL activity like WAL records generation that
 * can be measured per query and is displayed by EXPLAIN command,
 * pg_stat_statements extension, etc. It does not track other WAL activity
 * like WAL writes that it's not worth measuring per query. That's tracked
 * by WAL global statistics counters in WalStats, instead.
 */
typedef struct WalUsage
{
	int64		wal_records;	/* # of WAL records produced */
	int64		wal_fpi;		/* # of WAL full page images produced */
	uint64		wal_bytes;		/* size of WAL records produced */
	uint64		wal_fpi_bytes;	/* size of WAL full page images produced */
	int64		wal_buffers_full;	/* # of times the WAL buffers became full */
} WalUsage;

/* Flag bits included in the instrument_options bitmask */
typedef enum InstrumentOption
{
	INSTRUMENT_TIMER = 1 << 0,	/* needs timer (and row counts) */
	INSTRUMENT_BUFFERS = 1 << 1,	/* needs buffer usage */
	INSTRUMENT_ROWS = 1 << 2,	/* needs row count */
	INSTRUMENT_WAL = 1 << 3,	/* needs WAL usage */
	INSTRUMENT_IO = 1 << 4,		/* needs IO usage */
	INSTRUMENT_ALL = PG_INT32_MAX
} InstrumentOption;

/*
 * A set of buffer and WAL usage counters
 */
typedef struct InstrUsage
{
	BufferUsage bufusage;
	WalUsage	walusage;
} InstrUsage;

/*
 * Instrumentation base class for capturing time and WAL/buffer usage
 *
 * This is not meant to be used on its own: an entry that tracks WAL/buffer
 * usage is on the instrumentation stack while it runs, and has to be taken
 * off it again if an error abandons the code being measured.  Only query
 * entries take care of that, for themselves and for their child entries.  So
 * to measure a section of code use a QueryInstrumentation, and to measure a
 * part of a statement separately register a child entry with its query entry
 * (see InstrAllocChild).
 *
 * InstrStart/InstrStop may be called multiple times.
 *
 * The buffer/WAL usage only ever describes the activity of this process.
 * What a parallel query leader imports from its workers is kept apart, on the
 * statement-level QueryInstrumentation entries (see InstrAccumParallelQuery),
 * so that the session totals in instr_top never include it.
 */
typedef struct Instrumentation
{
	/* Parameters set at creation: */
	bool		need_timer;		/* true if we need timer data */
	bool		need_stack;		/* true if we need WAL/buffer usage data, i.e.
								 * the entry goes on the stack while running
								 * (always set for query entries) */
	bool		nested_workers; /* true if nested_worker_usage is wanted, see
								 * below */
	bool		track_touched;	/* child of an entry that passes on usage
								 * after each run, see InstrQueryPassOnRun */
	/* Internal state keeping: */
	bool		touched;		/* pushed since its usage was last passed on */
	instr_time	starttime;		/* start time of last InstrStart */
	/* Accumulated statistics: */
	instr_time	total;			/* total runtime */
	BufferUsage bufusage;		/* total buffer usage */
	WalUsage	walusage;		/* total WAL usage */

	/*
	 * Display only: usage of the parallel workers launched by statements this
	 * entry ran.  Allocated on first use, if nested_workers is set.
	 */
	InstrUsage *nested_worker_usage;
} Instrumentation;

/*
 * Query-related instrumentation tracking.
 *
 * A QueryInstrumentation is the entry for a statement, whether a query or a
 * utility command, or for a comparable unit of work such as a parallel
 * worker's run or VACUUM of one relation.  It is referred to as a query entry
 * throughout, as opposed to its child entries (e.g. plan nodes).
 *
 * Usage:
 * - Allocate with InstrQueryAlloc, and release with InstrQueryFree
 *   (or allocate with InstrQueryAllocInContext, if it should go away with
 *   the current memory context instead)
 * - Call InstrQueryStart before the activity you want to measure
 * - Call InstrQueryStop / InstrQueryStopFinalize afterwards
 * - Read the buffer/WAL usage with InstrQueryUsage once the entry is
 *   finalized
 *
 * InstrQueryStart/InstrQueryStop may be called multiple times, e.g. once for
 * each fetch from a cursor.  The last stop call must be to
 * InstrQueryStopFinalize.
 *
 * Aborts are handled through the resource owner the entry is registered with.
 * An entry in caller-provided memory (see InstrQueryInit) has none, and must
 * be finalized from a PG_FINALLY block instead.  That is for utility
 * statements, which may end the transaction, and for short sections such as
 * planning, where it avoids an allocation.
 */
struct ResourceOwnerData;
typedef struct QueryInstrumentation
{
	Instrumentation instr;

	/*
	 * Usage imported from parallel workers, see InstrQueryAddWorkerUsage. For
	 * an entry that passes on its usage after each run, this only holds what
	 * has not been passed on yet while the statement runs, and the total once
	 * it is finalized.
	 */
	InstrUsage	worker_usage;
	bool		has_worker_usage;	/* anything in worker_usage? */

	/*
	 * For an entry that passes on its usage after each run (see
	 * InstrQueryPassOnEachRun), what has been passed on so far: the
	 * statement's total, its worker part, and, parallel to children, each
	 * child's counters.  While the statement runs, the counters of the entry
	 * itself and of its children only hold what has not been passed on yet;
	 * finalization puts the totals back.  child_passed is only set up once
	 * such an entry is stopped with children.
	 */
	InstrUsage	passed;
	InstrUsage	worker_passed;
	InstrUsage *child_passed;

	/* total computed and passed on, see InstrQueryPassOnUsage */
	bool		finalized;

	bool		pass_on_each_run;	/* see InstrQueryPassOnEachRun */
	bool		pass_on_to_session; /* see InstrQueryPassOnToSession */

	bool		started;		/* InstrQueryStart has been called */
	bool		in_context;		/* entry is allocated in instr_cxt, see
								 * InstrQueryAllocInContext */

	/*
	 * Whether the entry is running, i.e. on the instrumentation stack.  Other
	 * entries are always popped by the code that pushed them, or by unwinding
	 * the stack after an error, after which nobody looks at them again.  A
	 * query entry can be finalized while it is not running, e.g. between two
	 * fetches from a cursor, or by the abort cleanup after unwinding the
	 * stack already popped it, so it has to keep track.
	 */
	bool		on_stack;

	/*
	 * While running: the query entry that was innermost before, and this
	 * entry's position on the stack
	 */
	struct QueryInstrumentation *parent_query;
	int			stack_pos;

	/* Resource owner responsible for the entry until it is released */
	struct ResourceOwnerData *owner;

	/*
	 * Memory context for the child entries, created on first use (see
	 * InstrQueryGetContext).  For an entry from InstrQueryAllocInContext, it
	 * also holds the entry itself.
	 */
	MemoryContext instr_cxt;

	/* Child entries, whose counters are part of the statement's total */
	Instrumentation **children;
	int			nchildren;		/* number of entries in children */
	int			children_space; /* allocated size of children */
} QueryInstrumentation;

/*
 * Specialized instrumentation for per-node execution statistics
 *
 * A child entry of the statement's QueryInstrumentation.  Solely intended for
 * the executor and anyone reporting about its activities (e.g. EXPLAIN
 * ANALYZE).
 */
typedef struct NodeInstrumentation
{
	Instrumentation instr;
	/* Parameters set at node creation: */
	bool		async_mode;		/* true if node is in async mode */
	/* Info about current plan cycle: */
	bool		running;		/* true if we've completed first tuple */
	instr_time	counter;		/* accumulated runtime for this node */
	instr_time	firsttuple;		/* time for first tuple of this cycle */
	double		tuplecount;		/* # of tuples emitted so far this cycle */
	/* Accumulated statistics across all completed cycles: */
	instr_time	startup;		/* total startup time */
	double		ntuples;		/* total tuples produced */
	double		ntuples2;		/* secondary node-specific tuple counter */
	double		nloops;			/* # of run cycles for this node */
	double		nfiltered1;		/* # of tuples removed by scanqual or joinqual */
	double		nfiltered2;		/* # of tuples removed by "other" quals */
} NodeInstrumentation;

/*
 * Care must be taken with any pointers contained within this struct, as this
 * gets copied across processes during parallel query execution.  InstrAggNode
 * does not copy nested_worker_usage, which thus stays NULL in every copy.
 */
typedef struct WorkerNodeInstrumentation
{
	int			num_workers;	/* # of structures that follow */
	pg_attribute_counted_by(num_workers) NodeInstrumentation instrument[FLEXIBLE_ARRAY_MEMBER];
} WorkerNodeInstrumentation;

/*
 * Trigger instrumentation
 *
 * Measures time and, when requested, buffer/WAL usage across all firings of
 * a trigger.  For the latter, it is a child entry, like a plan node's.
 */
typedef struct TriggerInstrumentation
{
	Instrumentation instr;
	int64		firings;		/* number of times the instrumented trigger
								 * was fired */
} TriggerInstrumentation;

/*
 * Dynamic array-based stack for tracking current WAL/buffer usage context.
 *
 * When the stack is empty, 'current' points to instr_top which accumulates
 * session-level totals.
 */
typedef struct InstrStackState
{
	int			stack_space;	/* allocated capacity of entries array */
	int			stack_size;		/* current number of entries */

	Instrumentation **entries;	/* dynamic array of pointers */
	Instrumentation *current;	/* top of stack, or &instr_top when empty */

	/* innermost running query entry, or NULL; see InstrQueryCurrent */
	struct QueryInstrumentation *current_query;
} InstrStackState;

/*
 * The top instrumentation represents a running total of the current backend
 * WAL/buffer usage information.  It is updated directly while the stack is
 * empty.  What happens while there are entries on the stack only reaches it
 * when their query entry passes on its usage, which typically happens at
 * query end.
 *
 * It only ever describes this process' own activity, which is what the
 * cumulative statistics system reports.  Usage imported from parallel workers
 * stays on the statement-level query entries (see InstrAccumParallelQuery)
 * and never reaches it.
 */
extern PGDLLIMPORT Instrumentation instr_top;

/*
 * The instrumentation stack state. The 'current' field points to the
 * currently active stack entry that is getting updated as activity happens,
 * and will be accumulated to parent stacks when its query entry is finalized
 * (see InstrQueryPassOnUsage): a query entry passes on its own counters and
 * those of its children, including by ResOwnerReleaseInstrumentation on
 * abort.
 */
extern PGDLLIMPORT InstrStackState instr_stack;

extern void InstrStackGrow(void);

/*
 * Pushes the stack so that all WAL/buffer usage updates go to the passed in
 * instrumentation entry.
 *
 * See note on InstrPopStack regarding safe use of these functions.
 */
static inline void
InstrPushStack(Instrumentation *instr)
{
	if (unlikely(instr_stack.stack_size == instr_stack.stack_space))
		InstrStackGrow();

	instr_stack.entries[instr_stack.stack_size++] = instr;
	instr_stack.current = instr;
	instr->touched = true;
}

/*
 * Pops the stack entry back to the previous one that was effective at
 * InstrPushStack.
 *
 * Callers must ensure that no intermediate stack entries are skipped, to
 * handle aborts correctly. If you're thinking of calling this in a PG_FINALLY
 * block, consider instead using a query entry with InstrQueryStart +
 * InstrQueryStopFinalize, which can skip intermediate stack entries.
 */
static inline void
InstrPopStack(Instrumentation *instr)
{
	Assert(instr_stack.stack_size > 0);
	Assert(instr_stack.entries[instr_stack.stack_size - 1] == instr);
	instr_stack.stack_size--;
	instr_stack.current = instr_stack.stack_size > 0
		? instr_stack.entries[instr_stack.stack_size - 1]
		: &instr_top;
}

extern void InstrInitOptions(Instrumentation *instr, int instrument_options);
extern void InstrStart(Instrumentation *instr);
extern void InstrStop(Instrumentation *instr);
extern void InstrStackFinalizeAll(void);

extern QueryInstrumentation *InstrQueryAlloc(int instrument_options);
extern void InstrQueryFree(QueryInstrumentation *qinstr);
extern QueryInstrumentation *InstrQueryAllocInContext(int instrument_options);
extern void InstrQueryInit(QueryInstrumentation *qinstr,
						   int instrument_options);
extern void InstrQueryStart(QueryInstrumentation *qinstr);
extern void InstrQueryStop(QueryInstrumentation *qinstr);
extern void InstrQueryStopFinalize(QueryInstrumentation *qinstr);
extern void InstrQueryPassOnEachRun(QueryInstrumentation *qinstr);
extern void InstrQueryPassOnToSession(QueryInstrumentation *qinstr);
extern void InstrQueryUsage(const QueryInstrumentation *qinstr,
							BufferUsage *bufusage, WalUsage *walusage,
							bool include_workers);
extern QueryInstrumentation *InstrQueryCurrent(void);

extern Instrumentation *InstrAllocChild(QueryInstrumentation *qinstr,
										int instrument_options);

extern NodeInstrumentation *InstrAllocNode(QueryInstrumentation *qinstr,
										   int instrument_options,
										   bool async_mode);
extern void InstrInitNode(NodeInstrumentation *instr, int instrument_options,
						  bool async_mode);
extern void InstrStartNode(NodeInstrumentation *instr);
extern void InstrStartNodeShutdown(NodeInstrumentation *instr);
extern void InstrStopNode(NodeInstrumentation *instr, double nTuples);
extern void InstrUpdateTupleCount(NodeInstrumentation *instr, double nTuples);
extern void InstrEndLoop(NodeInstrumentation *instr);
extern void InstrAggNode(NodeInstrumentation *dst, NodeInstrumentation *add);

extern TriggerInstrumentation *InstrAllocTrigger(int n, int instrument_options);
extern TriggerInstrumentation *InstrAllocTriggerChildren(QueryInstrumentation *qinstr,
														 int n,
														 int instrument_options);
extern void InstrStartTrigger(TriggerInstrumentation *tginstr);
extern void InstrStopTrigger(TriggerInstrumentation *tginstr, int64 firings);

pg_nodiscard extern QueryInstrumentation *InstrStartParallelQuery(void);
extern void InstrEndParallelQuery(QueryInstrumentation *qinstr, BufferUsage *bufusage, WalUsage *walusage);
extern void InstrAccumParallelQuery(BufferUsage *bufusage, WalUsage *walusage);
extern void InstrQueryAddWorkerUsage(QueryInstrumentation *qinstr,
									 BufferUsage *bufusage,
									 WalUsage *walusage);
extern void BufferUsageAdd(BufferUsage *dst, const BufferUsage *add);
extern void WalUsageAdd(WalUsage *dst, const WalUsage *add);
extern void WalUsageAccumDiff(WalUsage *dst, const WalUsage *add,
							  const WalUsage *sub);

#define INSTR_BUFUSAGE_INCR(fld) do { \
		instr_stack.current->bufusage.fld++; \
	} while (0)
#define INSTR_BUFUSAGE_ADD(fld,val) do { \
		instr_stack.current->bufusage.fld += (val); \
	} while (0)
#define INSTR_BUFUSAGE_TIME_ADD(fld,val) do { \
		INSTR_TIME_ADD(instr_stack.current->bufusage.fld, val); \
	} while (0)
#define INSTR_BUFUSAGE_TIME_ACCUM_DIFF(fld,endval,startval) do { \
		INSTR_TIME_ACCUM_DIFF(instr_stack.current->bufusage.fld, endval, startval); \
	} while (0)

#define INSTR_WALUSAGE_INCR(fld) do { \
		instr_stack.current->walusage.fld++; \
	} while (0)
#define INSTR_WALUSAGE_ADD(fld,val) do { \
		instr_stack.current->walusage.fld += (val); \
	} while (0)

#endif							/* INSTRUMENT_H */
