/* -------------------------------------------------------------------------
 *
 * pgstat_logmsg.c
 *	  Implementation of log message statistics.
 *
 * This file contains the implementation of log message statistics.  It is
 * kept separate from pgstat.c to enforce the line between the statistics
 * access / storage implementation and the details about individual types of
 * statistics.
 *
 * Counts of messages emitted to the server log are kept grouped by
 * (backend type, database, user, severity level, SQLSTATE), capped at
 * PGSTAT_LOGMSG_MAX_ENTRIES distinct combinations.  Once the table is full,
 * already-tracked combinations keep counting while messages for new
 * combinations are accounted for in n_dropped.
 *
 * The entries are kept in an index-based separate-chaining hash table laid
 * out entirely inside PgStat_LogMsgStats (see pgstat.h).  Because chain
 * links are array indices rather than pointers, the struct stays valid when
 * the fixed-amount stats machinery copies it around: snapshots are raw
 * copies and the stats file is written/restored verbatim.  This is also why
 * none of the standard hash table implementations (dynahash, simplehash,
 * dshash) are used here: they all rely on process-local pointers or external
 * allocations.
 *
 * Each process counts into its own small per-backend entry, so that processes
 * logging at the same time do not contend with each other.  The big table
 * holds the counts of exited processes, plus those of combinations that did
 * not fit in the per-backend entry of a live one.  The pg_stat_log_messages
 * view adds up the table and all active per-backend entries.
 *
 * Copyright (c) 2001-2026, PostgreSQL Global Development Group
 *
 * IDENTIFICATION
 *	  src/backend/utils/activity/pgstat_logmsg.c
 * -------------------------------------------------------------------------
 */

#include "postgres.h"

#include "common/hashfn.h"
#include "miscadmin.h"
#include "storage/proc.h"
#include "utils/errcodes_names.h"
#include "utils/pgstat_internal.h"

/* Minimum message severity level to track; see also guc_parameters.dat */
int			pgstat_track_logmsg = PGSTAT_LOGMSG_TRACK_NONE;

/*
 * Prevent recursion should updating the stats itself cause a message to be
 * logged.
 */
static bool pgstat_logmsg_counting = false;

/* Counts not yet flushed to shared memory */
static PgStat_LogMsgBackendStats PendingLogMsgStats;


/*
 * Hash a log message signature into a uint32, used to pick a chain bucket.
 */
static inline uint32
pgstat_logmsg_hash(BackendType backend_type, const PgStat_LogMsgKey *key)
{
	uint32		h;

	h = murmurhash32((uint32) backend_type);
	h = hash_combine(h, murmurhash32((uint32) key->dboid));
	h = hash_combine(h, murmurhash32((uint32) key->userid));
	h = hash_combine(h, murmurhash32((uint32) key->elevel));
	h = hash_combine(h, murmurhash32((uint32) key->sqlerrcode));
	return h;
}

static inline bool
pgstat_logmsg_key_equal(const PgStat_LogMsgKey *a, const PgStat_LogMsgKey *b)
{
	return a->dboid == b->dboid &&
		a->userid == b->userid &&
		a->elevel == b->elevel &&
		a->sqlerrcode == b->sqlerrcode;
}

/*
 * Find the entry of one combination in a bucket chain, or return NULL if it
 * is not there.
 */
static PgStat_LogMsgEntry *
pgstat_logmsg_find(PgStat_LogMsgStats *stats, uint32 bucket,
				   BackendType backend_type, const PgStat_LogMsgKey *key)
{
	PgStat_LogMsgEntry *entry;

	for (int32 idx = stats->heads[bucket]; idx != -1; idx = entry->next)
	{
		entry = &stats->entries[idx];

		if (entry->backend_type == backend_type &&
			pgstat_logmsg_key_equal(&entry->key, key))
			return entry;
	}

	return NULL;
}

/*
 * Add "count" messages of one combination to a table, creating the entry if
 * needed.  Locking is managed by the caller.
 *
 * The chain walk is O(1) expected (average chain length equals the load
 * factor) for lookup, insert, and drop alike, even when the table is full.
 */
static void
pgstat_logmsg_add(PgStat_LogMsgStats *stats, BackendType backend_type,
				  const PgStat_LogMsgKey *key, PgStat_Counter count)
{
	uint32		bucket;
	PgStat_LogMsgEntry *entry;

	bucket = pgstat_logmsg_hash(backend_type, key) % PGSTAT_LOGMSG_MAX_ENTRIES;

	entry = pgstat_logmsg_find(stats, bucket, backend_type, key);
	if (entry != NULL)
	{
		entry->count += count;
		return;
	}

	if (stats->num_entries >= PGSTAT_LOGMSG_MAX_ENTRIES)
	{
		stats->n_dropped += count;
		return;
	}

	entry = &stats->entries[stats->num_entries];
	entry->next = stats->heads[bucket];
	entry->backend_type = backend_type;
	entry->key = *key;
	entry->count = count;
	stats->heads[bucket] = stats->num_entries++;
}

/*
 * Same as pgstat_logmsg_add(), for the entries of a single process.  Returns
 * false, without counting anything, if there is no room for the combination.
 */
static bool
pgstat_logmsg_backend_add(PgStat_LogMsgBackendStats *stats,
						  const PgStat_LogMsgKey *key, PgStat_Counter count)
{
	PgStat_LogMsgBackendEntry *entry;

	for (int i = 0; i < stats->num_entries; i++)
	{
		entry = &stats->entries[i];

		if (pgstat_logmsg_key_equal(&entry->key, key))
		{
			entry->count += count;
			return true;
		}
	}

	if (stats->num_entries >= PGSTAT_LOGMSG_BACKEND_ENTRIES)
		return false;

	entry = &stats->entries[stats->num_entries++];
	entry->key = *key;
	entry->count = count;
	return true;
}

/*
 * Count one message emitted to the server log.
 *
 * Called by EmitErrorReport() for messages with output_to_server set.  This
 * runs in any process type, possibly very early or very late in its
 * lifetime, so be careful about what infrastructure is relied upon here.
 *
 * The count is flushed right away if possible, because not all process types
 * report their statistics regularly.
 */
void
pgstat_count_logmsg(ErrorData *edata)
{
	PgStat_LogMsgKey key;
	int			sec_context;
	int			elevel = edata->elevel;

	if (pgstat_track_logmsg == PGSTAT_LOGMSG_TRACK_NONE ||
		elevel < pgstat_track_logmsg)
		return;

	/*
	 * Cannot take LWLocks without a PGPROC.  Check this first: the postmaster
	 * and the syslogger can get here after detaching from shared memory, with
	 * pgStatLocal.shmem still set.
	 */
	if (!MyProc)
		return;

	/* stats shared memory might not be set up yet, or already torn down */
	if (pgStatLocal.shmem == NULL || pgStatLocal.shmem->is_shutdown)
		return;

	if (pgstat_logmsg_counting)
		return;
	pgstat_logmsg_counting = true;

	/* do not distinguish levels that error_severity() reports as the same */
	if (elevel == LOG_SERVER_ONLY)
		elevel = LOG;
	else if (elevel < DEBUG1)
		elevel = DEBUG1;

	/*
	 * Use GetUserIdAndSecContext() rather than GetUserId(): the latter
	 * asserts that a user ID has been set, which is not the case for messages
	 * emitted before authentication completes or in auxiliary processes. Here
	 * InvalidOid is fine and simply means "no user".
	 */
	GetUserIdAndSecContext(&key.userid, &sec_context);
	key.dboid = MyDatabaseId;
	key.elevel = elevel;
	key.sqlerrcode = edata->sqlerrcode;

	if (!pgstat_logmsg_backend_add(&PendingLogMsgStats, &key, 1))
		PendingLogMsgStats.n_dropped++;

	/*
	 * Never wait for a lock here.  An error is reported before the LWLocks
	 * held by this process are released, and those can include the ones
	 * needed to flush: building a snapshot allocates memory while holding
	 * them.
	 */
	if (pgstat_logmsg_flush_cb(true))
		pgstat_report_fixed = true;

	pgstat_logmsg_counting = false;
}

/*
 * Flush out locally pending log message statistics to the per-backend entry,
 * or to the global stats for combinations that do not fit there.
 *
 * If nowait is true, this function returns true if some counts are still
 * pending because a lock could not be acquired.  Otherwise, return false.
 */
bool
pgstat_logmsg_flush_cb(bool nowait)
{
	PgStatShared_LogMsg *shmem = &pgStatLocal.shmem->logmsg;
	PgStatShared_LogMsgBackendEntry *entry;
	int			nleft = 0;

	if (PendingLogMsgStats.num_entries == 0 &&
		PendingLogMsgStats.n_dropped == 0)
		return false;

	entry = pgstat_lock_my_per_backend_entry(PGSTAT_KIND_LOGMSG, nowait);

	if (entry == NULL)
		return nowait;

	entry->stats.n_dropped += PendingLogMsgStats.n_dropped;
	PendingLogMsgStats.n_dropped = 0;

	/* keep what does not fit at the start of the pending array */
	for (int i = 0; i < PendingLogMsgStats.num_entries; i++)
	{
		PgStat_LogMsgBackendEntry *p = &PendingLogMsgStats.entries[i];

		if (!pgstat_logmsg_backend_add(&entry->stats, &p->key, p->count))
			PendingLogMsgStats.entries[nleft++] = *p;
	}
	PendingLogMsgStats.num_entries = nleft;

	/* release this first, the global lock is always acquired before it */
	LWLockRelease(&entry->header.lock);

	if (nleft == 0)
		return false;

	if (!nowait)
		LWLockAcquire(&shmem->lock, LW_EXCLUSIVE);
	else if (!LWLockConditionalAcquire(&shmem->lock, LW_EXCLUSIVE))
		return true;

	/*
	 * No need to increment the generation: these counts were never in a
	 * per-backend entry, so a concurrent snapshot cannot count them twice.
	 */
	for (int i = 0; i < nleft; i++)
	{
		PgStat_LogMsgBackendEntry *p = &PendingLogMsgStats.entries[i];

		pgstat_logmsg_add(&shmem->stats, MyBackendType, &p->key, p->count);
	}
	PendingLogMsgStats.num_entries = 0;

	LWLockRelease(&shmem->lock);

	return false;
}

/*
 * Return the condition name for a SQLSTATE error code as listed in
 * errcodes.txt, or NULL if the code has no name (e.g. custom codes raised
 * from user code).
 */
const char *
pgstat_get_logmsg_errcode_name(int sqlerrcode)
{
	for (int i = 0; errcodes_names[i].name != NULL; i++)
	{
		if (errcodes_names[i].sqlerrcode == sqlerrcode)
			return errcodes_names[i].name;
	}

	return NULL;
}

/*
 * Support function for the SQL-callable pgstat* functions.  Returns a
 * pointer to the log message statistics struct.
 */
PgStat_LogMsgStats *
pgstat_fetch_stat_logmsg(void)
{
	pgstat_snapshot_fixed(PGSTAT_KIND_LOGMSG);

	return &pgStatLocal.snapshot.logmsg;
}

/*
 * Support function for the SQL-callable pgstat* functions. Returns a pointer
 * to the log message statistics of one process, or NULL if it has none.
 */
PgStat_LogMsgBackendStats *
pgstat_fetch_stat_backend_logmsg(ProcNumber procnum)
{
	return (PgStat_LogMsgBackendStats *)
		pgstat_fetch_per_backend(PGSTAT_KIND_LOGMSG, procnum);
}

void
pgstat_logmsg_init_shmem_cb(void *stats)
{
	PgStatShared_LogMsg *stats_shmem = (PgStatShared_LogMsg *) stats;

	LWLockInitialize(&stats_shmem->lock, LWTRANCHE_PGSTATS_DATA);
	stats_shmem->generation = 0;

	/* mark all bucket chains as empty */
	memset(stats_shmem->stats.heads, 0xFF, sizeof(stats_shmem->stats.heads));
}

void
pgstat_logmsg_reset_all_cb(TimestampTz ts)
{
	PgStatShared_LogMsg *shmem = &pgStatLocal.shmem->logmsg;

	/*
	 * Hold the kind lock while resetting both the global stats and active
	 * entries. Transfers hold the same lock, so pre-reset counters cannot be
	 * moved into the global stats after it is reset.
	 */
	LWLockAcquire(&shmem->lock, LW_EXCLUSIVE);

	/*
	 * Empty all bucket chains and reset num_entries so that entries are
	 * reclaimed for reuse; otherwise, once the table fills up, a reset would
	 * not free capacity for new distinct combinations.
	 */
	shmem->stats.num_entries = 0;
	shmem->stats.n_dropped = 0;
	memset(shmem->stats.heads, 0xFF, sizeof(shmem->stats.heads));
	shmem->stats.stat_reset_timestamp = ts;

	/* Reset all per-backend entries, since they contribute to the view */
	for (ProcNumber procnum = 0; procnum < NumPerBackendStatSlots; procnum++)
	{
		PgStatShared_LogMsgBackendEntry *entry;

		entry = (PgStatShared_LogMsgBackendEntry *) pgstat_get_per_backend_entry(PGSTAT_KIND_LOGMSG, procnum);

		LWLockAcquire(&entry->header.lock, LW_EXCLUSIVE);
		if (entry->header.backend_type != B_INVALID)
		{
			entry->stats.num_entries = 0;
			entry->stats.n_dropped = 0;
			entry->stats.stat_reset_timestamp = ts;
		}
		LWLockRelease(&entry->header.lock);
	}

	shmem->generation++;

	LWLockRelease(&shmem->lock);
}

/*
 * Build log message stats snapshot by aggregating global stats and all active
 * per-backend entries.
 */
void
pgstat_logmsg_snapshot_cb(void)
{
	pgstat_per_backend_snapshot(PGSTAT_KIND_LOGMSG,
								&pgStatLocal.snapshot.logmsg);
}

/*
 * Check the stats just loaded from the stats file, and rebuild the hash table
 * links.
 *
 * Following a bad link could read past the end of the table or loop forever
 * while holding the lock, so do not trust the ones in the file.
 */
void
pgstat_logmsg_finish_cb(PgStat_StatsFileOp status)
{
	PgStatShared_LogMsg *shmem = &pgStatLocal.shmem->logmsg;
	PgStat_LogMsgStats *stats = &shmem->stats;
	int32		num_entries;
	bool		valid;

	if (status != STATS_READ)
		return;

	LWLockAcquire(&shmem->lock, LW_EXCLUSIVE);

	num_entries = stats->num_entries;
	valid = (num_entries >= 0 && num_entries <= PGSTAT_LOGMSG_MAX_ENTRIES);
	if (!valid)
	{
		stats->num_entries = 0;
		stats->n_dropped = 0;
		stats->stat_reset_timestamp = GetCurrentTimestamp();
	}

	memset(stats->heads, 0xFF, sizeof(stats->heads));
	for (int32 i = 0; i < stats->num_entries; i++)
	{
		PgStat_LogMsgEntry *entry = &stats->entries[i];
		uint32		bucket;

		bucket = pgstat_logmsg_hash(entry->backend_type, &entry->key) % PGSTAT_LOGMSG_MAX_ENTRIES;
		entry->next = stats->heads[bucket];
		stats->heads[bucket] = i;
	}

	LWLockRelease(&shmem->lock);

	/* report this only now, because the message itself might be counted */
	if (!valid)
		elog(WARNING, "discarding log message statistics with invalid number of entries %d",
			 num_entries);
}

/*
 * Accumulate one per-backend entry into a snapshot or the global stats.
 */
void
pgstat_logmsg_per_backend_acc_cb(void *dst, void *entry)
{
	PgStat_LogMsgStats *stats = dst;
	PgStatShared_LogMsgBackendEntry *e = entry;

	for (int i = 0; i < e->stats.num_entries; i++)
	{
		PgStat_LogMsgBackendEntry *b = &e->stats.entries[i];

		pgstat_logmsg_add(stats, e->header.backend_type, &b->key, b->count);
	}

	stats->n_dropped += e->stats.n_dropped;
}

/*
 * Reset the per-backend log message stats of one process, keeping its counts
 * in the global stats.
 */
void
pgstat_logmsg_reset_backend_cb(ProcNumber procnum, TimestampTz ts)
{
	PgStatShared_LogMsg *shmem = &pgStatLocal.shmem->logmsg;
	PgStatShared_LogMsgBackendEntry *entry;

	entry = (PgStatShared_LogMsgBackendEntry *) pgstat_get_per_backend_entry(PGSTAT_KIND_LOGMSG, procnum);
	if (entry == NULL)
		return;

	LWLockAcquire(&shmem->lock, LW_EXCLUSIVE);
	LWLockAcquire(&entry->header.lock, LW_EXCLUSIVE);

	if (entry->header.backend_type != B_INVALID)
	{
		pgstat_logmsg_per_backend_acc_cb(&shmem->stats, entry);

		entry->stats.num_entries = 0;
		entry->stats.n_dropped = 0;
		entry->stats.stat_reset_timestamp = ts;
		shmem->generation++;
	}

	LWLockRelease(&entry->header.lock);
	LWLockRelease(&shmem->lock);
}
