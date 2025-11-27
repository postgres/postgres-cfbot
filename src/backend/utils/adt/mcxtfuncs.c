/*-------------------------------------------------------------------------
 *
 * mcxtfuncs.c
 *	  Functions to show backend memory context.
 *
 * Portions Copyright (c) 1996-2026, PostgreSQL Global Development Group
 * Portions Copyright (c) 1994, Regents of the University of California
 *
 *
 * IDENTIFICATION
 *	  src/backend/utils/adt/mcxtfuncs.c
 *
 *-------------------------------------------------------------------------
 */

#include "postgres.h"

#include "catalog/pg_type_d.h"
#include "access/xact.h"
#include "funcapi.h"
#include "libpq/libpq.h"
#include "mb/pg_wchar.h"
#include "miscadmin.h"
#include "storage/condition_variable.h"
#include "storage/dsm_registry.h"
#include "storage/proc.h"
#include "storage/procarray.h"
#include "storage/procsignal.h"
#include "storage/shmem.h"
#include "storage/subsystems.h"
#include "utils/array.h"
#include "utils/builtins.h"
#include "utils/hsearch.h"
#include "utils/tuplestore.h"
#include "utils/injection_point.h"
#include "utils/memutils.h"
#include "utils/wait_event_types.h"

/*
 * Memory Context reporting size limits.
 */

/*
 * Max length of context name and ident, to keep it consistent
 * with ProcessLogMemoryContext()
 */
#define MEMORY_CONTEXT_IDENT_SHMEM_SIZE 100
#define MEMORY_CONTEXT_NAME_SHMEM_SIZE 100
#define MAX_PATH_DISPLAY_LENGTH	100

/* Maximum size (in bytes) of DSA area per process */
#define MEMORY_CONTEXT_REPORT_MAX_PER_BACKEND  ((size_t) (1 * 1024 * 1024))

/*
 * Maximum number of memory context statistics is calculated by dividing
 * max memory allocated per backend with maximum size per context statistics.
 * The identifier and name are statically allocated arrays of size 100 bytes.
 * The path displayed by the client is limited to 100 levels like for memory
 * context logging.
 */
#define MAX_MEMORY_CONTEXT_STATS_NUM \
	(MEMORY_CONTEXT_REPORT_MAX_PER_BACKEND / sizeof(MemoryStatsEntry))

/*
 * Dynamic shared memory state for reporting statistics per context.
 *
 * Entries are written in breadth first order, so an entry's parent always
 * precedes it.  The path of a context is not stored; the client rebuilds it
 * from parent_id, the index of the parent entry (-1 for TopMemoryContext and
 * for aggregated entries).  The context id displayed in the path is the
 * entry's index + 1.
 */
typedef struct MemoryStatsEntry
{
	char		name[MEMORY_CONTEXT_NAME_SHMEM_SIZE];
	char		ident[MEMORY_CONTEXT_IDENT_SHMEM_SIZE];
	/* publisher-local, used to queue contexts for the breadth first search */
	MemoryContext context;
	NodeTag		type;
	int			parent_id;
	int			levels;
	int64		totalspace;
	int64		nblocks;
	int64		freespace;
	int64		freechunks;
	int			num_agg_stats;
} MemoryStatsEntry;

/*
 * Per backend dynamic shared hash entry for memory context statistics
 * reporting.
 */
typedef struct MemoryStatsDSHashEntry
{
	ProcNumber	client_key;
	ConditionVariable memcxt_cv;
	bool		stats_written;
	int			target_server_id;
	int			total_stats;
	bool		summary;
	dsa_pointer memstats_dsa_pointer;
} MemoryStatsDSHashEntry;

static const dshash_parameters memctx_dsh_params = {
	sizeof(ProcNumber),
	sizeof(MemoryStatsDSHashEntry),
	dshash_memcmp,
	dshash_memhash,
	dshash_memcpy
};

/*
 * These are used for reporting memory context statistics of a process.
 */

/* Array to store the keys of MemoryStatsDsHash */
static int *client_keys = NULL;

/*
 * Table to store pointers to DSA memory containing memory statistics and other
 * metadata. There is one entry per client backend request, keyed by ProcNumber
 * of the client obtained from client_keys array above.
 */
static dshash_table *MemoryStatsDsHash = NULL;

/*
 * Dsa area which stores the actual memory context
 * statistics.
 */
static dsa_area *MemoryStatsDsaArea = NULL;

static void memstats_dsa_cleanup(int ProcNumber);
static void memstats_client_key_reset(int ProcNumber);
static void PublishMemoryContext(MemoryStatsEntry *memcxt_info,
								 int curr_id, MemoryContext context,
								 int parent_id,
								 MemoryContextCounters stat,
								 int num_contexts);

/* ----------
 * The max bytes for showing identifiers of MemoryContext.
 * This is used by pg_get_backend_memory_context - view used for local backend.
 * ----------
 */
#define MEMORY_CONTEXT_IDENT_DISPLAY_SIZE	1024

/* Timeout in seconds */
#define MEMORY_STATS_MAX_TIMEOUT 5

/*
 * MemoryContextId
 *		Used for storage of transient identifiers for
 *		pg_get_backend_memory_contexts.
 */
typedef struct MemoryContextId
{
	MemoryContext context;
	int			context_id;
} MemoryContextId;

/*
 * int_list_to_array
 *		Convert an IntList to an array of INT4OIDs.
 */
static Datum
int_list_to_array(const List *list)
{
	Datum	   *datum_array;
	int			length;
	ArrayType  *result_array;

	length = list_length(list);
	datum_array = palloc_array(Datum, length);

	foreach_int(i, list)
		datum_array[foreach_current_index(i)] = Int32GetDatum(i);

	result_array = construct_array_builtin(datum_array, length, INT4OID);

	return PointerGetDatum(result_array);
}

/*
 * context_type_to_string
 *		Returns a textual representation of a context type
 *
 * This should cover the same types as MemoryContextIsValid.
 */
static const char *
context_type_to_string(NodeTag type)
{
	const char *context_type;

	switch (type)
	{
		case T_AllocSetContext:
			context_type = "AllocSet";
			break;
		case T_GenerationContext:
			context_type = "Generation";
			break;
		case T_SlabContext:
			context_type = "Slab";
			break;
		case T_BumpContext:
			context_type = "Bump";
			break;
		default:
			context_type = "???";
			break;
	}
	return context_type;
}

/*
 * PutMemoryContextsStatsTupleStore
 *		Add details for the given MemoryContext to 'tupstore'.
 */
static void
PutMemoryContextsStatsTupleStore(Tuplestorestate *tupstore,
								 TupleDesc tupdesc, MemoryContext context,
								 HTAB *context_id_lookup)
{
#define PG_GET_BACKEND_MEMORY_CONTEXTS_COLS	10

	Datum		values[PG_GET_BACKEND_MEMORY_CONTEXTS_COLS];
	bool		nulls[PG_GET_BACKEND_MEMORY_CONTEXTS_COLS];
	MemoryContextCounters stat;
	List	   *path = NIL;
	const char *name;
	const char *ident;
	const char *type;

	Assert(MemoryContextIsValid(context));

	/*
	 * Figure out the transient context_id of this context and each of its
	 * ancestors.
	 */
	for (MemoryContext cur = context; cur != NULL; cur = cur->parent)
	{
		MemoryContextId *entry;
		bool		found;

		entry = hash_search(context_id_lookup, &cur, HASH_FIND, &found);

		if (!found)
			elog(ERROR, "hash table corrupted");
		path = lcons_int(entry->context_id, path);
	}

	/* Examine the context itself */
	memset(&stat, 0, sizeof(stat));
	(*context->methods->stats) (context, NULL, NULL, &stat, true);

	memset(values, 0, sizeof(values));
	memset(nulls, 0, sizeof(nulls));

	name = context->name;
	ident = context->ident;

	/*
	 * To be consistent with logging output, we label dynahash contexts with
	 * just the hash table name as with MemoryContextStatsPrint().
	 */
	if (ident && strcmp(name, "dynahash") == 0)
	{
		name = ident;
		ident = NULL;
	}

	if (name)
		values[0] = CStringGetTextDatum(name);
	else
		nulls[0] = true;

	if (ident)
	{
		int			idlen = strlen(ident);
		char		clipped_ident[MEMORY_CONTEXT_IDENT_DISPLAY_SIZE];

		/*
		 * Some identifiers such as SQL query string can be very long,
		 * truncate oversize identifiers.
		 */
		if (idlen >= MEMORY_CONTEXT_IDENT_DISPLAY_SIZE)
			idlen = pg_mbcliplen(ident, idlen, MEMORY_CONTEXT_IDENT_DISPLAY_SIZE - 1);

		memcpy(clipped_ident, ident, idlen);
		clipped_ident[idlen] = '\0';
		values[1] = CStringGetTextDatum(clipped_ident);
	}
	else
		nulls[1] = true;

	type = context_type_to_string(context->type);

	values[2] = CStringGetTextDatum(type);
	values[3] = Int32GetDatum(list_length(path));	/* level */
	values[4] = int_list_to_array(path);
	values[5] = Int64GetDatum(stat.totalspace);
	values[6] = Int64GetDatum(stat.nblocks);
	values[7] = Int64GetDatum(stat.freespace);
	values[8] = Int64GetDatum(stat.freechunks);
	values[9] = Int64GetDatum(stat.totalspace - stat.freespace);

	tuplestore_putvalues(tupstore, tupdesc, values, nulls);
	list_free(path);
}

/*
 * pg_get_backend_memory_contexts
 *		SQL SRF showing backend memory context.
 */
Datum
pg_get_backend_memory_contexts(PG_FUNCTION_ARGS)
{
	ReturnSetInfo *rsinfo = (ReturnSetInfo *) fcinfo->resultinfo;
	int			context_id;
	List	   *contexts;
	HASHCTL		ctl;
	HTAB	   *context_id_lookup;

	ctl.keysize = sizeof(MemoryContext);
	ctl.entrysize = sizeof(MemoryContextId);
	ctl.hcxt = CurrentMemoryContext;

	context_id_lookup = hash_create("pg_get_backend_memory_contexts",
									256,
									&ctl,
									HASH_ELEM | HASH_BLOBS | HASH_CONTEXT);

	InitMaterializedSRF(fcinfo, 0);

	/*
	 * Here we use a non-recursive algorithm to visit all MemoryContexts
	 * starting with TopMemoryContext.  The reason we avoid using a recursive
	 * algorithm is because we want to assign the context_id breadth-first.
	 * I.e. all contexts at level 1 are assigned IDs before contexts at level
	 * 2.  Because contexts closer to TopMemoryContext are less likely to
	 * change, this makes the assigned context_id more stable.  Otherwise, if
	 * the first child of TopMemoryContext obtained an additional grandchild,
	 * the context_id for the second child of TopMemoryContext would change.
	 */
	contexts = list_make1(TopMemoryContext);

	/* TopMemoryContext will always have a context_id of 1 */
	context_id = 1;

	foreach_ptr(MemoryContextData, cur, contexts)
	{
		MemoryContextId *entry;
		bool		found;

		/*
		 * Record the context_id that we've assigned to each MemoryContext.
		 * PutMemoryContextsStatsTupleStore needs this to populate the "path"
		 * column with the parent context_ids.
		 */
		entry = (MemoryContextId *) hash_search(context_id_lookup, &cur,
												HASH_ENTER, &found);
		entry->context_id = context_id++;
		Assert(!found);

		PutMemoryContextsStatsTupleStore(rsinfo->setResult,
										 rsinfo->setDesc,
										 cur,
										 context_id_lookup);

		/*
		 * Append all children onto the contexts list so they're processed by
		 * subsequent iterations.
		 */
		for (MemoryContext c = cur->firstchild; c != NULL; c = c->nextchild)
			contexts = lappend(contexts, c);
	}

	hash_destroy(context_id_lookup);

	return (Datum) 0;
}

/*
 * pg_log_backend_memory_contexts
 *		Signal a backend or an auxiliary process to log its memory contexts.
 *
 * By default, only superusers are allowed to signal to log the memory
 * contexts because allowing any users to issue this request at an unbounded
 * rate would cause lots of log messages and which can lead to denial of
 * service. Additional roles can be permitted with GRANT.
 *
 * On receipt of this signal, a backend or an auxiliary process sets the flag
 * in the signal handler, which causes the next CHECK_FOR_INTERRUPTS()
 * or process-specific interrupt handler to log the memory contexts.
 */
Datum
pg_log_backend_memory_contexts(PG_FUNCTION_ARGS)
{
	int			pid = PG_GETARG_INT32(0);
	PGPROC	   *proc;
	ProcNumber	procNumber = INVALID_PROC_NUMBER;

	/*
	 * See if the process with given pid is a backend or an auxiliary process.
	 */
	proc = BackendPidGetProc(pid);
	if (proc == NULL)
		proc = AuxiliaryPidGetProc(pid);

	/*
	 * BackendPidGetProc() and AuxiliaryPidGetProc() return NULL if the pid
	 * isn't valid; but by the time we reach kill(), a process for which we
	 * get a valid proc here might have terminated on its own.  There's no way
	 * to acquire a lock on an arbitrary process to prevent that. But since
	 * this mechanism is usually used to debug a backend or an auxiliary
	 * process running and consuming lots of memory, that it might end on its
	 * own first and its memory contexts are not logged is not a problem.
	 */
	if (proc == NULL)
	{
		/*
		 * This is just a warning so a loop-through-resultset will not abort
		 * if one backend terminated on its own during the run.
		 */
		ereport(WARNING,
				(errmsg("PID %d is not a PostgreSQL server process", pid)));
		PG_RETURN_BOOL(false);
	}

	procNumber = GetNumberFromPGProc(proc);
	if (SendProcSignal(pid, PROCSIG_LOG_MEMORY_CONTEXT, procNumber) < 0)
	{
		/* Again, just a warning to allow loops */
		ereport(WARNING,
				(errmsg("could not send signal to process %d: %m", pid)));
		PG_RETURN_BOOL(false);
	}

	PG_RETURN_BOOL(true);
}

/*
 * pg_get_process_memory_contexts
 *		Signal a backend or an auxiliary process to send its memory contexts,
 *		wait for the results and display them.
 *
 * By default, only superusers are allowed to signal a process to return the
 * memory contexts.  Additional roles can be permitted with GRANT.
 *
 * On receipt of this signal, a backend or an auxiliary process sets the flag
 * in the signal handler, which causes the next CHECK_FOR_INTERRUPTS()
 * or process-specific interrupt handler to copy the memory context details
 * to a dynamic shared memory space.
 *
 * We have defined a limit on DSA memory that could be allocated per process -
 * if the process has more memory contexts than what can fit in the allocated
 * size, the excess contexts are summarized and represented as cumulative total
 * at the end of the buffer.
 *
 * After sending the signal, wait on a condition variable. The publishing
 * backend, after copying the data to shared memory, sends a signal on that
 * condition variable. There is one condition variable per client process.
 * Once the condition variable is signalled, check if the latest memory context
 * information is available and display.
 *
 * If the publishing backend does not respond before the condition variable
 * times out, which is set to a predefined value MEMORY_STATS_MAX_TIMEOUT, give
 * up and return NULL.
 */
Datum
pg_get_process_memory_contexts(PG_FUNCTION_ARGS)
{
	int			pid = PG_GETARG_INT32(0);
	bool		summary = PG_GETARG_BOOL(1);
	PGPROC	   *proc;
	ProcNumber	client_procno = MyProcNumber;
	ProcNumber	server_procno;
	bool		proc_is_aux = false;
	ReturnSetInfo *rsinfo = (ReturnSetInfo *) fcinfo->resultinfo;
	MemoryStatsEntry *memcxt_info;
	MemoryStatsDSHashEntry *entry;
	bool		found;
	TimestampTz start_timestamp;

	/*
	 * See if the process with given pid is a backend or an auxiliary process
	 * and remember the type for when we requery the process later.
	 */
	proc = BackendPidGetProc(pid);
	if (proc == NULL)
	{
		proc = AuxiliaryPidGetProc(pid);
		proc_is_aux = true;
	}

	/*
	 * BackendPidGetProc() and AuxiliaryPidGetProc() return NULL if the pid
	 * isn't valid; this is however not an error and leave with a WARNING.
	 * Refer to comments in pg_log_backend_memory_contexts for a discussion on
	 * this.
	 */
	if (proc == NULL)
	{
		ereport(WARNING,
				errmsg("PID %d is not a PostgreSQL server process", pid));
		PG_RETURN_NULL();
	}

	/*
	 * The startup process doesn't handle these requests, see
	 * ProcessStartupProcInterrupts(), so don't signal it only to time out.
	 */
	if (proc->backendType == B_STARTUP)
	{
		ereport(WARNING,
				errmsg("memory context statistics cannot be requested from the startup process (PID %d)",
					   pid));
		PG_RETURN_NULL();
	}

	server_procno = GetNumberFromPGProc(proc);

	/*
	 * First, check if the server process slot is occupied; if so, exit early.
	 * An occupied slot indicates another client backend is already requesting
	 * statistics from this server process. We should not set the slot yet,
	 * even if it appears empty, until we are prepared to signal the server
	 * process. This is because if the following DSA APIs throw an error, the
	 * server slot may not be reset, leading to it being incorrectly marked as
	 * occupied and blocking further memory context statistics queries to the
	 * same process.
	 */
	LWLockAcquire(MemContextReportingClientKeysLock, LW_EXCLUSIVE);
	if (client_keys[server_procno] != -1)
	{
		LWLockRelease(MemContextReportingClientKeysLock);
		ereport(WARNING,
				errmsg("server process %d is processing previous request",
					   pid));
		PG_RETURN_NULL();
	}
	LWLockRelease(MemContextReportingClientKeysLock);

	/*
	 * Create a DSA to allocate memory for copying memory contexts statistics.
	 * Allocate the memory in the DSA and send DSA pointer to the server
	 * process for storing the context statistics. If number of contexts
	 * exceed a predefined limit (1MB), a cumulative total is stored for such
	 * contexts.
	 *
	 * The DSA is created once for the lifetime of the server, and only
	 * attached in subsequent calls.
	 */
	if (MemoryStatsDsaArea == NULL)
		MemoryStatsDsaArea = GetNamedDSA("memory_context_statistics_dsa",
										 &found);

	/*
	 * The DSA pointers containing statistics for each client are stored in a
	 * dshash table. In addition to DSA pointer, each entry in this table also
	 * contains information about the statistics, condition variable for
	 * signalling between client and the server and miscellaneous data
	 * specific to a request. There is one entry per client request in the
	 * hash table.
	 */
	if (MemoryStatsDsHash == NULL)
		MemoryStatsDsHash = GetNamedDSHash("memory_context_statistics_dshash",
										   &memctx_dsh_params, &found);

	/*
	 * Insert an entry for this client in DSHASH table the first time this
	 * function is called. This entry is deleted when the process exits in
	 * before_shmem_exit call.
	 *
	 * dshash_find_or_insert locks the entry to prevent the publisher from
	 * reading before client has updated the entry.
	 */
	entry = dshash_find_or_insert(MemoryStatsDsHash, &client_procno, &found);
	if (!found)
	{
		entry->stats_written = false;
		ConditionVariableInit(&entry->memcxt_cv);
	}

	/*
	 * Allocate 1MB of memory for the backend to publish its statistics on
	 * every call to this function. The memory is freed at the end of the
	 * function.
	 */
	entry->memstats_dsa_pointer =
		dsa_allocate0(MemoryStatsDsaArea, MEMORY_CONTEXT_REPORT_MAX_PER_BACKEND);

	/*
	 * Specify whether a summary of statistics is requested, before signalling
	 * the server.
	 */
	entry->summary = summary;

	/*
	 * Indicate which server process statistics are being requested from. If
	 * this client times out before the last requested process can publish its
	 * statistics, it may send a new request to another server process. Since
	 * the previous server was notified, it might attempt to read the same
	 * client entry and respond incorrectly with its statistics. By storing
	 * the server ID in the client entry, we prevent any previously signalled
	 * server process from writing its statistics in the space meant for the
	 * newly requested process.
	 */
	entry->target_server_id = pid;
	dshash_release_lock(MemoryStatsDsHash, entry);

	/*
	 * Check if the publishing process slot is empty and store this clients
	 * key i.e its procNumber. This informs the publishing process that it is
	 * supposed to write statistics in the hash entry corresponding to this
	 * client.
	 */
	LWLockAcquire(MemContextReportingClientKeysLock, LW_EXCLUSIVE);
	if (client_keys[server_procno] == -1)
		client_keys[server_procno] = MyProcNumber;
	else
	{
		LWLockRelease(MemContextReportingClientKeysLock);
		memstats_dsa_cleanup(client_procno);
		ereport(WARNING,
				errmsg("server process %d is processing previous request",
					   pid));
		PG_RETURN_NULL();
	}
	LWLockRelease(MemContextReportingClientKeysLock);

	/*
	 * Send a signal to a PostgreSQL process, informing it we want it to
	 * produce information about its memory contexts.
	 */
	if (SendProcSignal(pid, PROCSIG_GET_MEMORY_CONTEXT, server_procno) < 0)
	{
		memstats_dsa_cleanup(client_procno);
		memstats_client_key_reset(server_procno);
		ereport(WARNING,
				errmsg("could not send signal to process %d: %m",
					   pid));
		PG_RETURN_NULL();
	}
	start_timestamp = GetCurrentTimestamp();

	while (1)
	{
		long		elapsed_time;

		INJECTION_POINT("memcontext-client-injection", NULL);

		elapsed_time = TimestampDifferenceMilliseconds(start_timestamp,
													   GetCurrentTimestamp());
		/* Return if we have already exceeded the timeout */
		if (elapsed_time >= MEMORY_STATS_MAX_TIMEOUT * 1000)
		{
			memstats_dsa_cleanup(client_procno);
			memstats_client_key_reset(server_procno);
			ConditionVariableCancelSleep();
			ereport(NOTICE,
					errmsg("request for memory context statistics to PID %d timed out",
						   pid));
			PG_RETURN_NULL();
		}

		/*
		 * Recheck the state of the backend before sleeping on the condition
		 * variable to ensure the process is still alive.  Only check the
		 * relevant process type based on the earlier PID check.
		 */
		if (proc_is_aux)
			proc = AuxiliaryPidGetProc(pid);
		else
			proc = BackendPidGetProc(pid);

		/*
		 * The target server process ending during memory context processing
		 * is not an error.
		 */
		if (proc == NULL)
		{
			memstats_dsa_cleanup(client_procno);
			memstats_client_key_reset(server_procno);
			ConditionVariableCancelSleep();
			ereport(WARNING,
					errmsg("PID %d is no longer a PostgreSQL server process",
						   pid));
			PG_RETURN_NULL();
		}

		/*
		 * Wait for at most MEMORY_STATS_MAX_TIMEOUT seconds, if we have been
		 * woken up spuriously we subtract the time already slept.  If no
		 * statistics are available within the allowed time then return no
		 * rows and emit a NOTICE. The timer is defined in milliseconds since
		 * that's what the condition variable sleep uses.
		 */
		if (ConditionVariableTimedSleep(&entry->memcxt_cv,
										(MEMORY_STATS_MAX_TIMEOUT * 1000) - elapsed_time,
										WAIT_EVENT_MEM_CXT_PUBLISH))
		{
			/* Timeout has expired, return NULL */
			memstats_dsa_cleanup(client_procno);
			memstats_client_key_reset(server_procno);
			ConditionVariableCancelSleep();
			ereport(NOTICE,
					errmsg("request for memory context statistics to PID %d timed out",
						   pid));
			PG_RETURN_NULL();
		}
		entry = dshash_find_or_insert(MemoryStatsDsHash, &client_procno, &found);
		Assert(found);

		memcxt_info = (MemoryStatsEntry *)
			dsa_get_address(MemoryStatsDsaArea, entry->memstats_dsa_pointer);

		/*
		 * We expect to come out of sleep when the requested process has
		 * finished publishing the statistics, verified using a boolean
		 * stats_written.
		 *
		 * Make sure that the statistics are actually written by checking that
		 * the name of the context is not NULL. This is done to ensure that
		 * the subsequent waits for statistics do not return spuriously if the
		 * previous call to the function ended in error and thus could not
		 * clear the stats_written flag.
		 */
		if (entry->stats_written && memcxt_info[0].name[0] != '\0')
			break;

		dshash_release_lock(MemoryStatsDsHash, entry);
	}

	InitMaterializedSRF(fcinfo, 0);

	/*
	 * Backend has finished publishing the stats, project them.
	 */
#define PG_GET_PROCESS_MEMORY_CONTEXTS_COLS	11
	for (int i = 0; i < entry->total_stats; i++)
	{
		ArrayType  *path_array;
		Datum		values[PG_GET_PROCESS_MEMORY_CONTEXTS_COLS];
		bool		nulls[PG_GET_PROCESS_MEMORY_CONTEXTS_COLS];
		Datum	   *path_datum = NULL;

		memset(values, 0, sizeof(values));
		memset(nulls, 0, sizeof(nulls));

		Assert(memcxt_info[i].name[0] != '\0');
		values[0] = CStringGetTextDatum(memcxt_info[i].name);

		if (memcxt_info[i].ident[0] != '\0')
			values[1] = CStringGetTextDatum(memcxt_info[i].ident);
		else
			nulls[1] = true;

		values[2] = CStringGetTextDatum(context_type_to_string(memcxt_info[i].type));

		if (memcxt_info[i].levels != 0)
			values[3] = Int32GetDatum(memcxt_info[i].levels);
		else
			nulls[3] = true;

		if (memcxt_info[i].levels != 0)
		{
			int			levels = memcxt_info[i].levels;
			int			path_length = Min(levels, MAX_PATH_DISPLAY_LENGTH);
			int			idx = i;

			/*
			 * Rebuild the path by walking up the parent chain, and display at
			 * most MAX_PATH_DISPLAY_LENGTH levels counting from the top.
			 */
			path_datum = (Datum *) palloc(levels * sizeof(Datum));
			for (int j = levels - 1; j >= 0; j--)
			{
				if (idx < 0 || idx >= entry->total_stats)
					elog(ERROR, "invalid parent index in memory context statistics");
				path_datum[j] = Int32GetDatum(idx + 1);
				idx = memcxt_info[idx].parent_id;
			}
			path_array = construct_array_builtin(path_datum,
												 path_length,
												 INT4OID);
			values[4] = PointerGetDatum(path_array);
		}
		else
			nulls[4] = true;

		values[5] = Int64GetDatum(memcxt_info[i].totalspace);
		values[6] = Int64GetDatum(memcxt_info[i].nblocks);
		values[7] = Int64GetDatum(memcxt_info[i].freespace);
		values[8] = Int64GetDatum(memcxt_info[i].freechunks);
		values[9] = Int64GetDatum(memcxt_info[i].totalspace -
								  memcxt_info[i].freespace);
		values[10] = Int32GetDatum(memcxt_info[i].num_agg_stats);

		tuplestore_putvalues(rsinfo->setResult, rsinfo->setDesc,
							 values, nulls);
	}

	dshash_release_lock(MemoryStatsDsHash, entry);
	memstats_dsa_cleanup(client_procno);
	ConditionVariableCancelSleep();

	PG_RETURN_NULL();
}

/*
 * memstats_dsa_cleanup
 *		Release allocated DSA memory for memory context reporting
 *
 * Before returning from pg_get_process_memory_contexts() this function is
 * executed in order to release DSA memory allocated for storing the memory
 * context statistics.  The caller must ensure that the MemoryStatsDsHash
 * LWLock isn't already held.
 */
static void
memstats_dsa_cleanup(int procNumber)
{
	MemoryStatsDSHashEntry *entry;

	entry = dshash_find(MemoryStatsDsHash, &procNumber, true);

	if (entry == NULL)
		return;

	Assert(MemoryStatsDsaArea != NULL);
	if (DsaPointerIsValid(entry->memstats_dsa_pointer))
		dsa_free(MemoryStatsDsaArea, entry->memstats_dsa_pointer);
	entry->memstats_dsa_pointer = InvalidDsaPointer;
	entry->stats_written = false;
	entry->target_server_id = 0;

	dshash_release_lock(MemoryStatsDsHash, entry);
}

/*
 * memstats_client_key_reset
 *
 * Convenience function for removing this process from the publishing process'
 * client key slot, if the stats publishing process has failed to do so.
 */
static void
memstats_client_key_reset(int procNumber)
{
	LWLockAcquire(MemContextReportingClientKeysLock, LW_EXCLUSIVE);

	if (client_keys[procNumber] == MyProcNumber)
		client_keys[procNumber] = -1;
	LWLockRelease(MemContextReportingClientKeysLock);
}

static Size
MemoryContextKeysShmemSize(void)
{
	Size		TotalProcs = 0;

	TotalProcs = add_size(TotalProcs, NUM_AUXILIARY_PROCS);
	TotalProcs = add_size(TotalProcs, MaxBackends);

	return mul_size(TotalProcs, sizeof(int));
}

static void
MemoryContextKeysShmemRequest(void *arg)
{
	ShmemRequestStruct(.name = "MemoryContextKeys",
					   .size = MemoryContextKeysShmemSize(),
					   .ptr = (void **) &client_keys);
}

static void
MemoryContextKeysShmemInit(void *arg)
{
	MemSet(client_keys, -1, MemoryContextKeysShmemSize());
}

const ShmemCallbacks MemoryContextKeysShmemCallbacks = {
	.request_fn = MemoryContextKeysShmemRequest,
	.init_fn = MemoryContextKeysShmemInit,
};

/*
 * HandleGetMemoryContextInterrupt
 *		Handle receipt of an interrupt indicating a request to publish memory
 *		contexts statistics.
 *
 * All the actual work is deferred to ProcessGetMemoryContextInterrupt() as
 * this cannot be performed in a signal handler.
 */
void
HandleGetMemoryContextInterrupt(void)
{
	InterruptPending = true;
	PublishMemoryContextPending = true;
	/* latch will be set by procsignal_sigusr1_handler */
}

/*
 * ProcessGetMemoryContextInterrupt
 *		Generate information about memory contexts used by the process.
 *
 * Performs a breadth first search on the memory context tree, thus parents
 * statistics are reported before their children in the monitoring function
 * output.
 *
 * Statistics for all the processes are shared via the same dynamic shared
 * area. Individual statistics are tracked independently in per-process DSA
 * pointers. These pointers are stored in a dshash table with key as requesting
 * clients ProcNumber.
 *
 * We calculate maximum number of context's statistics that can be displayed
 * using a pre-determined limit for memory available per process for this
 * utility and maximum size of statistics for each context.  The remaining
 * context statistics if any are captured as a cumulative total at the end of
 * individual context's statistics.
 *
 * If summary is true, we capture the level 1 and level 2 contexts statistics.
 * For that we traverse the whole subtree of each level 2 context (without
 * recursion, see MemoryContextStatsCounter()), to be able to display a
 * cumulative total of memory consumption by a parent at level 2 and all its
 * children.
 */
void
ProcessGetMemoryContextInterrupt(void)
{
	MemoryStatsEntry *meminfo;
	MemoryContextCounters stat;
	MemoryContextCounters remaining_totals;
	int			num_remaining_contexts = 0;
	bool		found;
	MemoryStatsDSHashEntry *entry;
	int			clientProcNumber;

	PublishMemoryContextPending = false;

	/*
	 * Avoid performing any shared memory operations in aborted transaction,
	 * the caller will timeout and return NULL.
	 *
	 * Likewise in a regular backend that has read a command but not yet
	 * started its transaction (the CHECK_FOR_INTERRUPTS() in PostgresMain()
	 * after ReadCommand()).  An error there is caught by PostgresMain()
	 * without releasing LWLocks, as there is no transaction to abort, so the
	 * dshash entry lock would be held until the backend exits.  WAL senders
	 * are not affected: WalSndErrorCleanup() releases all LWLocks.
	 */
	if (IsAbortedTransactionBlockState() ||
		(AmRegularBackendProcess() && !pq_is_reading_msg() &&
		 IsCompletelyOutOfTransaction()))
	{
		/*
		 * Free our slot so that the request doesn't block further requests to
		 * this process if the client errors out before it can reset it.
		 */
		LWLockAcquire(MemContextReportingClientKeysLock, LW_EXCLUSIVE);
		client_keys[MyProcNumber] = -1;
		LWLockRelease(MemContextReportingClientKeysLock);
		return;
	}

	INJECTION_POINT("memcontext-server-wait", NULL);

	/*
	 * Retrieve the client key for publishing statistics and reset it to -1,
	 * so other clients can request memory statistics from this process.
	 * Return if the client_key is -1, which means the requesting client has
	 * timed out.
	 */
	LWLockAcquire(MemContextReportingClientKeysLock, LW_EXCLUSIVE);
	if (client_keys[MyProcNumber] == -1)
	{
		LWLockRelease(MemContextReportingClientKeysLock);
		return;
	}
	clientProcNumber = client_keys[MyProcNumber];
	client_keys[MyProcNumber] = -1;
	LWLockRelease(MemContextReportingClientKeysLock);

	/*
	 * No local memory is allocated below: the breadth first search uses the
	 * DSA buffer itself as its queue, and the client rebuilds each context's
	 * path from the parent index stored in its entry.  This keeps the work
	 * done here, and the ways it can fail, to a minimum.
	 */

	/*
	 * The client process should have created the required DSA and DSHash
	 * table, so we can connect to these directly.  The GetNamedXXX functions
	 * either return DSA/DSHash or error out (which we want to avoid as that
	 * would cause the current transaction to fail) so we don't need to check
	 * for NULL.  An assertion is enough to catch in case this API should be
	 * changed at some point.
	 */
	if (MemoryStatsDsaArea == NULL)
		MemoryStatsDsaArea = GetNamedDSA("memory_context_statistics_dsa",
										 &found);

	if (MemoryStatsDsHash == NULL)
		MemoryStatsDsHash = GetNamedDSHash("memory_context_statistics_dshash",
										   &memctx_dsh_params, &found);

	Assert(MemoryStatsDsaArea != NULL && MemoryStatsDsHash != NULL);

	/*
	 * The entry lock is held by dshash_find to prevent the client backend to
	 * delete or read from the entry before we finish writing to it. Two
	 * different backends requesting statistics do not block each other.
	 */
	entry = dshash_find(MemoryStatsDsHash, &clientProcNumber, true);

	/*
	 * Check if the entry has been deleted due to calling process exiting, or
	 * if the caller has timed out waiting for us and have issued a request to
	 * another backend.
	 *
	 * Make sure that the client always deletes the entry after taking the
	 * required lock or this function may end up writing to unallocated
	 * memory.
	 */
	if (entry == NULL || entry->target_server_id != MyProcPid)
	{
		if (entry)
			dshash_release_lock(MemoryStatsDsHash, entry);

		return;
	}

	/* Should be allocated by a client backend that is requesting statistics */
	Assert(entry->memstats_dsa_pointer != InvalidDsaPointer);
	meminfo = (MemoryStatsEntry *)
		dsa_get_address(MemoryStatsDsaArea, entry->memstats_dsa_pointer);

	INJECTION_POINT("memcontext-server-injection", NULL);
	memset(&remaining_totals, 0, sizeof(remaining_totals));
	if (entry->summary)
	{
		int			cxt_id = 0;

		/* Copy TopMemoryContext statistics to DSA */
		memset(&stat, 0, sizeof(stat));
		(*TopMemoryContext->methods->stats) (TopMemoryContext, NULL, NULL,
											 &stat, true);
		PublishMemoryContext(meminfo, cxt_id, TopMemoryContext, -1, stat, 1);

		/*
		 * Copy statistics for each of TopMemoryContext's children, each
		 * aggregated over its whole subtree.  Only as many children as fit in
		 * the DSA buffer are reported individually; the last slot is reserved
		 * for a cumulative total of all the remaining children.
		 */
		for (MemoryContext c = TopMemoryContext->firstchild; c != NULL;
			 c = c->nextchild)
		{
			MemoryContextCounters grand_totals;
			int			num_contexts = 0;

			memset(&grand_totals, 0, sizeof(grand_totals));

			cxt_id++;

			/*
			 * DSA max limit per process is reached, accumulate the statistics
			 * of this and all the remaining children (and their subtrees) to
			 * be published once as the last record.  If this is the last
			 * child, it fits in the last slot and is published individually.
			 */
			if (cxt_id > MAX_MEMORY_CONTEXT_STATS_NUM - 1 ||
				(cxt_id == MAX_MEMORY_CONTEXT_STATS_NUM - 1 &&
				 c->nextchild != NULL))
			{
				MemoryContextStatsCounter(c, &remaining_totals, &num_contexts);
				num_remaining_contexts += num_contexts;
				continue;
			}

			MemoryContextStatsCounter(c, &grand_totals, &num_contexts);

			PublishMemoryContext(meminfo, cxt_id, c, 0,
								 grand_totals, num_contexts);
		}
		entry->total_stats = cxt_id + 1;
	}
	else
	{
		int			num_queued = 1;

		/*
		 * Breadth first search using the DSA buffer as the queue: entry i
		 * holds the i'th context in BFS order, so each context's id is its
		 * index + 1 and its parent always has a lower index.  Contexts are
		 * queued while there is space left, keeping the last slot for
		 * cumulative reporting.  A child which doesn't fit is aggregated
		 * together with its whole subtree.
		 */
		meminfo[0].context = TopMemoryContext;
		meminfo[0].parent_id = -1;

		for (int i = 0; i < num_queued; i++)
		{
			MemoryContext cur = meminfo[i].context;

			/* Don't leave process-local pointers in shared memory */
			meminfo[i].context = NULL;

			/* Examine the context stats */
			memset(&stat, 0, sizeof(stat));
			(*cur->methods->stats) (cur, NULL, NULL, &stat, true);

			/* Copy statistics to DSA memory */
			PublishMemoryContext(meminfo, i, cur, meminfo[i].parent_id, stat, 1);

			for (MemoryContext c = cur->firstchild; c != NULL; c = c->nextchild)
			{
				if (num_queued < MAX_MEMORY_CONTEXT_STATS_NUM - 1)
				{
					meminfo[num_queued].context = c;
					meminfo[num_queued].parent_id = i;
					num_queued++;
				}
				else
				{
					int			num_contexts = 0;

					MemoryContextStatsCounter(c, &remaining_totals, &num_contexts);
					num_remaining_contexts += num_contexts;
				}
			}
		}
		entry->total_stats = num_queued;
	}

	/*
	 * The number of contexts exceeded the space available, so report the
	 * statistics of the remaining contexts and their number as a cumulative
	 * total in the last slot.
	 */
	if (num_remaining_contexts > 0)
	{
		MemoryStatsEntry *rem = &meminfo[MAX_MEMORY_CONTEXT_STATS_NUM - 1];

		strlcpy(rem->name, "Remaining Totals", sizeof(rem->name));
		rem->ident[0] = '\0';
		rem->parent_id = -1;
		rem->type = 0;
		rem->levels = 0;
		rem->totalspace = remaining_totals.totalspace;
		rem->nblocks = remaining_totals.nblocks;
		rem->freespace = remaining_totals.freespace;
		rem->freechunks = remaining_totals.freechunks;
		rem->num_agg_stats = num_remaining_contexts;

		entry->total_stats = MAX_MEMORY_CONTEXT_STATS_NUM;
	}

	entry->stats_written = true;
	/* Notify waiting client backend and return */
	ConditionVariableSignal(&entry->memcxt_cv);
	dshash_release_lock(MemoryStatsDsHash, entry);
}

/*
 * PublishMemoryContext
 *
 * Copy the memory context statistics of a single context to a DSA memory
 */
static void
PublishMemoryContext(MemoryStatsEntry *memcxt_info, int curr_id,
					 MemoryContext context, int parent_id,
					 MemoryContextCounters stat, int num_contexts)
{
	char	   *ident = unconstify(char *, context->ident);
	char	   *name = unconstify(char *, context->name);

	/*
	 * To be consistent with logging output, we label dynahash contexts with
	 * just the hash table name as with MemoryContextStatsPrint().
	 */
	if (context->ident && strcmp(context->name, "dynahash") == 0)
	{
		name = unconstify(char *, context->ident);
		ident = NULL;
	}

	if (name != NULL)
	{
		int			namelen = strlen(name);

		if (namelen >= MEMORY_CONTEXT_NAME_SHMEM_SIZE)
			namelen = pg_mbcliplen(name, namelen,
								   MEMORY_CONTEXT_NAME_SHMEM_SIZE - 1);

		strlcpy(memcxt_info[curr_id].name, name, namelen + 1);
	}
	else
		/* Clearing the array */
		memcxt_info[curr_id].name[0] = '\0';

	/* Trim and copy the identifier if it is not set to NULL */
	if (ident != NULL)
	{
		int			idlen = strlen(ident);

		/*
		 * Some identifiers such as SQL query string can be very long,
		 * truncate oversize identifiers.
		 */
		if (idlen >= MEMORY_CONTEXT_IDENT_SHMEM_SIZE)
			idlen = pg_mbcliplen(ident, idlen,
								 MEMORY_CONTEXT_IDENT_SHMEM_SIZE - 1);

		strlcpy(memcxt_info[curr_id].ident, ident, idlen + 1);
	}
	else
		memcxt_info[curr_id].ident[0] = '\0';

	/*
	 * Store the parent's index, the client rebuilds the path from it.  The
	 * parent has already been published, so its level is known.
	 */
	memcxt_info[curr_id].parent_id = parent_id;
	memcxt_info[curr_id].levels =
		(parent_id < 0) ? 1 : memcxt_info[parent_id].levels + 1;
	memcxt_info[curr_id].type = context->type;
	memcxt_info[curr_id].totalspace = stat.totalspace;
	memcxt_info[curr_id].nblocks = stat.nblocks;
	memcxt_info[curr_id].freespace = stat.freespace;
	memcxt_info[curr_id].freechunks = stat.freechunks;
	memcxt_info[curr_id].num_agg_stats = num_contexts;
}

void
AtProcExit_memstats_cleanup(int code, Datum arg)
{
	int			idx = MyProcNumber;
	MemoryStatsDSHashEntry *entry;

	if (MemoryStatsDsHash != NULL)
	{
		entry = dshash_find(MemoryStatsDsHash, &idx, true);

		if (entry != NULL)
		{
			if (MemoryStatsDsaArea != NULL &&
				DsaPointerIsValid(entry->memstats_dsa_pointer))
				dsa_free(MemoryStatsDsaArea, entry->memstats_dsa_pointer);
			dshash_delete_entry(MemoryStatsDsHash, entry);
		}
	}
	LWLockAcquire(MemContextReportingClientKeysLock, LW_EXCLUSIVE);
	client_keys[idx] = -1;
	LWLockRelease(MemContextReportingClientKeysLock);
}
