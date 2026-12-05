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
 * BufferUsage and WalUsage counters keep being incremented infinitely,
 * i.e., must never be reset to zero, so that we can calculate how much
 * the counters are incremented in an arbitrary period.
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
 * General purpose instrumentation that can capture time and WAL/buffer usage
 *
 * Initialized through InstrAlloc, followed by one or more calls to a pair of
 * InstrStart/InstrStop (activity is measured in between).  WAL/buffer usage
 * is measured by diffing the global pgBufferUsage/pgWalUsage counters.
 *
 * This is also the base of the child entries that record what a part of a
 * statement did, such as a plan node (NodeInstrumentation).  With need_stack
 * set, such an entry goes on the instrumentation stack while it runs, so that
 * all activity is recorded in it directly, in addition to the global
 * counters.  Such an entry may only be pushed while its QueryInstrumentation
 * is running, which takes it off the stack again after an error.  need_stack
 * is therefore only set by the functions that set up child entries, never by
 * InstrAlloc/InstrInitOptions.
 */
typedef struct Instrumentation
{
	/* Parameters set at creation: */
	bool		need_timer;		/* true if we need timer data */
	bool		need_bufusage;	/* true if we need buffer usage data, by
								 * diffing the global counters */
	bool		need_walusage;	/* true if we need WAL usage data, likewise */
	bool		need_stack;		/* true if we need WAL/buffer usage data, by
								 * the entry going on the stack while running */
	bool		nested_workers; /* true if nested_worker_usage is wanted, see
								 * below */
	/* Internal state keeping: */
	instr_time	starttime;		/* start time of last InstrStart */
	/* Accumulated statistics: */
	instr_time	total;			/* total runtime */
	BufferUsage bufusage;		/* total buffer usage */
	WalUsage	walusage;		/* total WAL usage */

	/*
	 * Usage of the parallel workers launched by statements this entry ran,
	 * kept apart from the counters above, which only describe this process.
	 * Allocated on first use, if nested_workers is set.
	 */
	InstrUsage *nested_worker_usage;

	/*
	 * Global counters at the last InstrStart, for diffing.  Kept last, as
	 * stack entries don't use them, so that what a plan node updates on each
	 * call stays close together.
	 */
	BufferUsage bufusage_start; /* buffer usage at start */
	WalUsage	walusage_start; /* WAL usage at start */
} Instrumentation;

/*
 * Query-related instrumentation tracking.
 *
 * A QueryInstrumentation is the entry for a statement, whether a query or a
 * utility command, or for a comparable unit of work such as planning or
 * VACUUM of one relation.  It measures the statement as a whole like any
 * Instrumentation, by diffing the global pgBufferUsage/pgWalUsage counters
 * between InstrQueryStart and InstrQueryStop.  Unlike a plain
 * Instrumentation, it also measures what parallel workers did on the
 * statement's behalf, from the counters of what this process imported from
 * workers.  Consumers read the buffer/WAL usage from it with InstrQueryUsage,
 * which has them say whether they want the worker part included.
 *
 * The one the executor sets up for a statement that is instrumented per plan
 * node also owns the instrumentation entries of its plan nodes: they are its
 * child entries.
 *
 * Child entries can be current on the instrumentation stack at the time an
 * error abandons the statement, and stay so until the abort of the
 * (sub)transaction releases the QueryInstrumentation, which resets the stack.
 * They therefore cannot live in the per-query memory, which error cleanup may
 * release earlier.  Instead, they are kept in a memory context of their own,
 * which is released along with the QueryInstrumentation: by InstrQueryFree,
 * or on abort by the resource owner it is registered with.
 *
 * Usage:
 * - Set up caller-provided memory with InstrQueryInit; or, for an entry that
 *   is to have child entries, allocate with InstrQueryAlloc, and release with
 *   InstrQueryFree
 * - Call InstrQueryStart before the activity you want to measure
 * - Call InstrQueryStop afterwards
 * - Read the buffer/WAL usage with InstrQueryUsage
 *
 * InstrQueryStart/InstrQueryStop may be called multiple times, e.g. once for
 * each fetch from a cursor.
 *
 * For child entries, allocate them with InstrAllocNode, and bracket the code
 * that pushes them with InstrQueryStart/InstrQueryStop.
 */
struct ResourceOwnerData;
typedef struct QueryInstrumentation
{
	/* The statement as a whole, for this process; workers are kept below */
	Instrumentation instr;

	/*
	 * Usage imported from parallel workers while the statement ran.
	 * worker_start is only set once anything was imported, see
	 * worker_imports_start.
	 */
	InstrUsage	worker_usage;
	InstrUsage	worker_start;
	uint64		worker_imports_start;
	bool		has_worker_usage;	/* anything in worker_usage? */

	bool		need_stack;		/* true if child entries go on the stack */

	/*
	 * Set while running with child entries on the stack, along with the
	 * global counters, stack depth and innermost running query entry at
	 * start.  After an error, 'running' stays set until the entry, or one it
	 * was started within, is released.
	 */
	bool		running;
	InstrUsage	usage_start;
	int			stack_base;
	struct QueryInstrumentation *parent_query;

	/* Resource owner responsible for the entry; NULL for caller memory */
	struct ResourceOwnerData *owner;

	/* Memory context for the child entries, created on first use */
	MemoryContext instr_cxt;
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
 * Dynamic array-based stack of the child entries that record WAL/buffer usage
 * as it happens.
 *
 * When the stack is empty, 'current' points to instr_sink.
 */
typedef struct InstrStackState
{
	int			stack_space;	/* allocated capacity of entries array */
	int			stack_size;		/* current number of entries */

	Instrumentation **entries;	/* dynamic array of pointers */
	Instrumentation *current;	/* top of stack, or &instr_sink when empty */

	/* innermost running query entry with child entries on the stack */
	struct QueryInstrumentation *current_query;
} InstrStackState;

/*
 * Running totals of this process' own buffer/WAL usage, which are never
 * reset, and what the cumulative statistics system reports for it.
 * Statements and other sections of code are measured by diffing them.
 */
extern PGDLLIMPORT BufferUsage pgBufferUsage;
extern PGDLLIMPORT WalUsage pgWalUsage;

/*
 * The current entry when no other entry is to record activity: when the
 * stack is empty, and outside of the plan nodes of a running query.  Nobody
 * reads it; it only saves checking for a current entry on every update.
 */
extern PGDLLIMPORT Instrumentation instr_sink;

/*
 * The instrumentation stack state. The 'current' field points to the
 * currently active stack entry, which is updated as activity happens,
 * alongside the global counters.
 */
extern PGDLLIMPORT InstrStackState instr_stack;

extern void InstrStackGrow(void);

/*
 * Pushes the stack so that all WAL/buffer usage updates go to the passed in
 * instrumentation entry (too).  Only allowed while its query entry is running.
 */
static inline void
InstrPushStack(Instrumentation *instr)
{
	/* Nothing would take the entry off the stack again after an error */
	Assert(instr_stack.current_query != NULL);

	if (unlikely(instr_stack.stack_size == instr_stack.stack_space))
		InstrStackGrow();

	instr_stack.entries[instr_stack.stack_size++] = instr;
	instr_stack.current = instr;
}

/*
 * Pops the stack entry back to the previous one that was effective at
 * InstrPushStack.  Never done after an error: releasing the query entry takes
 * care of the entries left behind.
 */
static inline void
InstrPopStack(Instrumentation *instr)
{
	Assert(instr_stack.stack_size > 0);
	Assert(instr_stack.entries[instr_stack.stack_size - 1] == instr);
	instr_stack.stack_size--;
	instr_stack.current = instr_stack.stack_size > 0
		? instr_stack.entries[instr_stack.stack_size - 1]
		: &instr_sink;
}

extern Instrumentation *InstrAlloc(int instrument_options);
extern void InstrInitOptions(Instrumentation *instr, int instrument_options);
extern void InstrStart(Instrumentation *instr);
extern void InstrStop(Instrumentation *instr);

extern QueryInstrumentation *InstrQueryAlloc(int instrument_options,
											 int total_options);
extern void InstrQueryFree(QueryInstrumentation *qinstr);
extern void InstrQueryInit(QueryInstrumentation *qinstr,
						   int total_options);
extern void InstrQueryStart(QueryInstrumentation *qinstr);
extern void InstrQueryStop(QueryInstrumentation *qinstr);
extern void InstrQueryUsage(const QueryInstrumentation *qinstr,
							BufferUsage *bufusage, WalUsage *walusage,
							bool include_workers);

extern Instrumentation *InstrAllocChild(QueryInstrumentation *qinstr,
										int instrument_options);

extern NodeInstrumentation *InstrAllocNode(QueryInstrumentation *qinstr,
										   int instrument_options,
										   bool async_mode);
extern void InstrInitNode(NodeInstrumentation *instr, int instrument_options,
						  bool async_mode);
extern void InstrStartNode(NodeInstrumentation *instr);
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

extern void InstrStartParallelQuery(void);
extern void InstrEndParallelQuery(BufferUsage *bufusage, WalUsage *walusage);
extern void InstrAccumParallelQuery(BufferUsage *bufusage, WalUsage *walusage);
extern void InstrQueryAddWorkerUsage(QueryInstrumentation *qinstr,
									 BufferUsage *bufusage,
									 WalUsage *walusage);
extern void BufferUsageAccumDiff(BufferUsage *dst,
								 const BufferUsage *add, const BufferUsage *sub);
extern void BufferUsageAdd(BufferUsage *dst, const BufferUsage *add);
extern void WalUsageAdd(WalUsage *dst, const WalUsage *add);
extern void WalUsageAccumDiff(WalUsage *dst, const WalUsage *add,
							  const WalUsage *sub);

#define INSTR_BUFUSAGE_INCR(fld) do { \
		pgBufferUsage.fld++; \
		instr_stack.current->bufusage.fld++; \
	} while (0)
#define INSTR_BUFUSAGE_ADD(fld,val) do { \
		pgBufferUsage.fld += (val); \
		instr_stack.current->bufusage.fld += (val); \
	} while (0)
#define INSTR_BUFUSAGE_TIME_ADD(fld,val) do { \
		INSTR_TIME_ADD(pgBufferUsage.fld, val); \
		INSTR_TIME_ADD(instr_stack.current->bufusage.fld, val); \
	} while (0)
#define INSTR_BUFUSAGE_TIME_ACCUM_DIFF(fld,endval,startval) do { \
		INSTR_TIME_ACCUM_DIFF(pgBufferUsage.fld, endval, startval); \
		INSTR_TIME_ACCUM_DIFF(instr_stack.current->bufusage.fld, endval, startval); \
	} while (0)

#define INSTR_WALUSAGE_INCR(fld) do { \
		pgWalUsage.fld++; \
		instr_stack.current->walusage.fld++; \
	} while (0)
#define INSTR_WALUSAGE_ADD(fld,val) do { \
		pgWalUsage.fld += (val); \
		instr_stack.current->walusage.fld += (val); \
	} while (0)

#endif							/* INSTRUMENT_H */
