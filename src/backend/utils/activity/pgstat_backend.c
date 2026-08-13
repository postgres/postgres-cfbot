/* -------------------------------------------------------------------------
 *
 * pgstat_backend.c
 *	  Generic infrastructure for per-backend statistics.
 *
 * This file manages the per-kind arrays used for per-backend statistics,
 * including entry creation, fetching, snapshots, transfer to global
 * statistics, and invalidation.
 *
 * Copyright (c) 2001-2026, PostgreSQL Global Development Group
 *
 * IDENTIFICATION
 *	  src/backend/utils/activity/pgstat_backend.c
 * -------------------------------------------------------------------------
 */

#include "postgres.h"

#include "storage/proc.h"
#include "utils/memutils.h"
#include "utils/pgstat_internal.h"

/* A staged per-backend entry for SNAPSHOT mode. */
typedef struct PgStat_StagedPerBackendEntry
{
	dlist_node	node;
	ProcNumber	procnum;
	alignas(MAXIMUM_ALIGNOF) char data[FLEXIBLE_ARRAY_MEMBER];
} PgStat_StagedPerBackendEntry;

/*
 * Return the shared-memory object for one built-in fixed-numbered statistics
 * kind.
 */
static char *
pgstat_get_per_backend_shmem_data(PgStat_Kind kind)
{
	const PgStat_KindInfo *kind_info = pgstat_get_kind_info(kind);

	Assert(kind_info != NULL);
	Assert(kind_info->fixed_amount);
	Assert(pgstat_is_kind_builtin(kind));

	return (char *) pgStatLocal.shmem + kind_info->shared_ctl_off;
}

/*
 * Return one per-backend entry, whether or not it is currently active.
 *
 * Callers that inspect or modify the entry must hold its content lock.
 */
PgStatShared_PerBackendEntry *
pgstat_get_per_backend_entry(PgStat_Kind kind, ProcNumber procnum)
{
	const PgStat_KindInfo *kind_info = pgstat_get_kind_info(kind);
	char	   *array;
	Size		aligned_entry_size;

	if (kind_info == NULL || kind_info->per_backend_entry_size == 0)
		return NULL;

	Assert(pgstat_is_kind_builtin(kind));

	if (procnum < 0 || procnum >= NumPerBackendStatSlots)
		return NULL;

	array = pgStatLocal.shmem->per_backend_arrays[kind];
	Assert(array != NULL);

	/*
	 * Entries have kind-specific sizes, so use the aligned entry size to
	 * locate the slot for this ProcNumber.
	 */
	aligned_entry_size = MAXALIGN(kind_info->per_backend_entry_size);

	return (PgStatShared_PerBackendEntry *)
		(array + procnum * aligned_entry_size);
}

/*
 * Initialize this process's entry for one per-backend statistics kind.
 *
 * The caller must first transfer any statistics left by the previous owner
 * of MyProcNumber.
 */
static PgStatShared_PerBackendEntry *
pgstat_create_my_per_backend_entry(PgStat_Kind kind)
{
	const PgStat_KindInfo *kind_info = pgstat_get_kind_info(kind);
	PgStatShared_PerBackendEntry *entry;

	entry = pgstat_get_per_backend_entry(kind, MyProcNumber);
	Assert(entry != NULL);

	LWLockAcquire(&entry->lock, LW_EXCLUSIVE);
	Assert(entry->backend_type == B_INVALID);

	entry->backend_type = MyBackendType;
	memset((char *) entry + kind_info->per_backend_data_off, 0,
		   kind_info->per_backend_data_len);

	LWLockRelease(&entry->lock);

	return entry;
}

/*
 * Initialize entries for all kinds that use per-backend arrays.
 *
 * This runs after any stale entries for the reused ProcNumber have been
 * transferred to global statistics.
 */
void
pgstat_create_my_per_backend_entries(void)
{
	for (PgStat_Kind kind = PGSTAT_KIND_BUILTIN_MIN;
		 kind <= PGSTAT_KIND_BUILTIN_MAX; kind++)
	{
		const PgStat_KindInfo *kind_info = pgstat_get_kind_info(kind);

		if (kind_info == NULL || kind_info->per_backend_entry_size == 0)
			continue;

		(void) pgstat_create_my_per_backend_entry(kind);
	}
}

/*
 * Lock this process's entry for a per-backend statistics kind.
 *
 * The blocking path initializes an inactive entry, which allows forced
 * flushes during early process startup. The routine nonblocking path does not
 * initialize entries.
 *
 * NB: On success, the entry is returned with its content lock held. A
 * nonblocking call returns NULL if the entry cannot be locked or is inactive.
 */
void *
pgstat_lock_my_per_backend_entry(PgStat_Kind kind, bool nowait)
{
	const PgStat_KindInfo *kind_info = pgstat_get_kind_info(kind);
	PgStatShared_PerBackendEntry *entry;

	entry = pgstat_get_per_backend_entry(kind, MyProcNumber);
	Assert(entry != NULL);

	if (nowait)
	{
		if (!LWLockConditionalAcquire(&entry->lock, LW_EXCLUSIVE))
			return NULL;

		if (entry->backend_type == B_INVALID)
		{
			LWLockRelease(&entry->lock);
			return NULL;
		}
	}
	else
	{
		LWLockAcquire(&entry->lock, LW_EXCLUSIVE);

		if (entry->backend_type == B_INVALID)
		{
			entry->backend_type = MyBackendType;
			memset((char *) entry + kind_info->per_backend_data_off, 0,
				   kind_info->per_backend_data_len);
		}
	}

	return entry;
}

/*
 * Scan active entries into a fixed-kind snapshot.
 *
 * In SNAPSHOT mode, stage copies until the caller validates that no transfer
 * occurred. This prevents a failed attempt from populating the snapshot hash.
 */
static void
pgstat_scan_per_backend_entries(PgStat_Kind kind, void *snap,
								MemoryContext staging_context,
								dlist_head *staged_entries)
{
	const PgStat_KindInfo *kind_info = pgstat_get_kind_info(kind);

	Assert((staging_context == NULL) == (staged_entries == NULL));

	for (ProcNumber procnum = 0; procnum < NumPerBackendStatSlots; procnum++)
	{
		PgStatShared_PerBackendEntry *entry;

		entry = pgstat_get_per_backend_entry(kind, procnum);

		/*
		 * This is only a hint. Missing an entry activated concurrently is
		 * acceptable, but recheck under the lock in case it was invalidated.
		 */
		if (entry->backend_type == B_INVALID)
			continue;

		LWLockAcquire(&entry->lock, LW_SHARED);

		if (entry->backend_type != B_INVALID)
		{
			kind_info->per_backend_acc_cb(snap, entry);

			if (staging_context != NULL)
			{
				PgStat_StagedPerBackendEntry *staged;

				staged = MemoryContextAlloc(staging_context,
											offsetof(PgStat_StagedPerBackendEntry, data) +
											kind_info->per_backend_data_len);

				staged->procnum = procnum;

				memcpy(staged->data,
					   (char *) entry + kind_info->per_backend_data_off,
					   kind_info->per_backend_data_len);

				dlist_push_tail(staged_entries, &staged->node);
			}
		}

		LWLockRelease(&entry->lock);
	}
}

/*
 * Accumulate global and active per-backend statistics into a snapshot.
 *
 * Transfers increment a generation under the kind lock. Scans therefore need
 * the kind lock only while copying global statistics and validating the
 * generation.
 *
 * Sustained transfer activity could repeatedly invalidate the scan. If that
 * proves to be a problem, a fallback that holds the kind lock while scanning
 * may be needed.
 */
void
pgstat_per_backend_snapshot(PgStat_Kind kind, void *snap)
{
	const PgStat_KindInfo *kind_info = pgstat_get_kind_info(kind);
	char	   *shared_struct;
	LWLock	   *lock;
	uint64	   *generation;
	void	   *global_stats;
	MemoryContext staging_context = NULL;
	dlist_head	staged_entries;

	shared_struct = pgstat_get_per_backend_shmem_data(kind);

	lock = (LWLock *) (shared_struct + kind_info->per_backend_shared_lock_off);

	generation = (uint64 *) (shared_struct + kind_info->per_backend_shared_generation_off);

	global_stats = shared_struct + kind_info->shared_data_off;

	if (pgstat_fetch_consistency == PGSTAT_FETCH_CONSISTENCY_SNAPSHOT)
	{
		staging_context = AllocSetContextCreate(pgStatLocal.snapshot.context,
												"PgStat per-backend snapshot",
												ALLOCSET_SMALL_SIZES);
		dlist_init(&staged_entries);
	}

	for (;;)
	{
		uint64		start_generation;

		if (staging_context != NULL)
		{
			MemoryContextReset(staging_context);
			dlist_init(&staged_entries);
		}

		LWLockAcquire(lock, LW_SHARED);
		start_generation = *generation;
		memcpy(snap, global_stats, kind_info->shared_data_len);
		LWLockRelease(lock);

		pgstat_scan_per_backend_entries(kind, snap, staging_context,
										staging_context != NULL ? &staged_entries : NULL);

		LWLockAcquire(lock, LW_SHARED);

		if (start_generation == *generation)
		{
			LWLockRelease(lock);
			break;
		}

		LWLockRelease(lock);
		CHECK_FOR_INTERRUPTS();
	}

	if (staging_context != NULL)
	{
		dlist_iter	iter;
		PgStat_HashKey key = {0};

		key.kind = kind;
		key.dboid = InvalidOid;

		dlist_foreach(iter, &staged_entries)
		{
			PgStat_StagedPerBackendEntry *staged;

			staged = dlist_container(PgStat_StagedPerBackendEntry, node,
									 iter.cur);
			key.objid = staged->procnum;
			pgstat_adopt_snapshot_entry(&key, staged->data);
		}
	}
}

/*
 * Fetch one process's per-backend statistics.
 *
 * NONE mode returns a copy allocated in the current memory context. CACHE and
 * SNAPSHOT modes return data owned by the backend-local statistics snapshot.
 * Return NULL if the ProcNumber is invalid or no process was active at the
 * consistency mode's observation point.
 */
void *
pgstat_fetch_per_backend(PgStat_Kind kind, ProcNumber procnum)
{
	const PgStat_KindInfo *kind_info = pgstat_get_kind_info(kind);
	PgStatShared_PerBackendEntry *entry;
	PgStat_HashKey key = {0};
	void	   *stats_data;
	bool		found;

	pgstat_prep_snapshot();

	entry = pgstat_get_per_backend_entry(kind, procnum);

	if (entry == NULL)
		return NULL;

	/* Read directly without caching in NONE mode */
	if (pgstat_fetch_consistency == PGSTAT_FETCH_CONSISTENCY_NONE)
	{
		LWLockAcquire(&entry->lock, LW_SHARED);

		if (entry->backend_type == B_INVALID)
		{
			LWLockRelease(&entry->lock);
			return NULL;
		}

		stats_data = palloc(kind_info->per_backend_data_len);
		memcpy(stats_data, (char *) entry + kind_info->per_backend_data_off,
			   kind_info->per_backend_data_len);

		LWLockRelease(&entry->lock);

		return stats_data;
	}

	Assert(pgstat_fetch_consistency == PGSTAT_FETCH_CONSISTENCY_CACHE ||
		   pgstat_fetch_consistency == PGSTAT_FETCH_CONSISTENCY_SNAPSHOT);

	/*
	 * A full fixed-kind snapshot pre-caches all active entries. CACHE mode
	 * reads only the requested array entry on a cache miss.
	 */
	if (pgstat_fetch_consistency == PGSTAT_FETCH_CONSISTENCY_SNAPSHOT)
		pgstat_snapshot_fixed(kind);
	else
		pgStatLocal.snapshot.mode = PGSTAT_FETCH_CONSISTENCY_CACHE;

	key.kind = kind;
	key.dboid = InvalidOid;
	key.objid = procnum;

	stats_data = pgstat_lookup_snapshot_entry(&key, &found);

	if (found)
		return stats_data;

	/*
	 * A miss after building a full snapshot means that the process was not
	 * active at the snapshot point.
	 */
	if (pgstat_fetch_consistency == PGSTAT_FETCH_CONSISTENCY_SNAPSHOT)
		return NULL;

	LWLockAcquire(&entry->lock, LW_SHARED);

	if (entry->backend_type == B_INVALID)
		stats_data = pgstat_cache_snapshot_entry(&key, NULL, 0);
	else
		stats_data = pgstat_cache_snapshot_entry(&key,
												 (char *) entry +
												 kind_info->per_backend_data_off,
												 kind_info->per_backend_data_len);

	LWLockRelease(&entry->lock);

	return stats_data;
}

/*
 * Transfer one process's entry into global statistics and invalidate it.
 *
 * The caller must hold the kind lock. The entry lock serializes the transfer
 * with routine flushes and per-backend reads. Return true if an active entry
 * was transferred.
 */
static bool
pgstat_acc_per_backend(PgStat_Kind kind, ProcNumber procnum, void *dst)
{
	const PgStat_KindInfo *kind_info = pgstat_get_kind_info(kind);
	PgStatShared_PerBackendEntry *entry;
	bool		transferred = false;

	entry = pgstat_get_per_backend_entry(kind, procnum);

	if (entry == NULL)
		return false;

	LWLockAcquire(&entry->lock, LW_EXCLUSIVE);

	if (entry->backend_type != B_INVALID)
	{
		kind_info->per_backend_acc_cb(dst, entry);
		entry->backend_type = B_INVALID;
		transferred = true;
	}

	LWLockRelease(&entry->lock);

	return transferred;
}

/*
 * Transfer one process's entries for all per-backend statistics kinds.
 *
 * This is used both at process exit and before reusing a ProcNumber.
 */
void
pgstat_acc_all_kinds_per_backend(ProcNumber procnum)
{
	for (PgStat_Kind kind = PGSTAT_KIND_BUILTIN_MIN;
		 kind <= PGSTAT_KIND_BUILTIN_MAX; kind++)
	{
		const PgStat_KindInfo *kind_info = pgstat_get_kind_info(kind);
		char	   *shared_struct;
		LWLock	   *lock;
		uint64	   *generation;
		void	   *dst;

		if (kind_info == NULL || kind_info->per_backend_entry_size == 0)
			continue;

		shared_struct = pgstat_get_per_backend_shmem_data(kind);

		lock = (LWLock *) (shared_struct + kind_info->per_backend_shared_lock_off);

		generation = (uint64 *) (shared_struct + kind_info->per_backend_shared_generation_off);

		dst = shared_struct + kind_info->shared_data_off;

		LWLockAcquire(lock, LW_EXCLUSIVE);

		if (pgstat_acc_per_backend(kind, procnum, dst))
			(*generation)++;

		LWLockRelease(lock);
	}
}

/*
 * Transfer every active entry into global statistics and invalidate it.
 *
 * This is called during clean server shutdown before the statistics file is
 * written.
 */
static void
pgstat_acc_all_backends_per_kind(PgStat_Kind kind)
{
	const PgStat_KindInfo *kind_info = pgstat_get_kind_info(kind);
	char	   *shared_struct;
	LWLock	   *lock;
	uint64	   *generation;
	void	   *dst;
	bool		transferred = false;

	shared_struct = pgstat_get_per_backend_shmem_data(kind);

	lock = (LWLock *) (shared_struct + kind_info->per_backend_shared_lock_off);

	generation = (uint64 *) (shared_struct + kind_info->per_backend_shared_generation_off);

	dst = shared_struct + kind_info->shared_data_off;

	LWLockAcquire(lock, LW_EXCLUSIVE);

	for (ProcNumber procnum = 0; procnum < NumPerBackendStatSlots; procnum++)
	{
		if (pgstat_acc_per_backend(kind, procnum, dst))
			transferred = true;
	}

	if (transferred)
		(*generation)++;

	LWLockRelease(lock);
}

/*
 * Transfer all entries for all per-backend statistics kinds.
 *
 * The caller uses this before writing the statistics file at clean shutdown.
 */
void
pgstat_acc_all_kinds_all_backends(void)
{
	for (PgStat_Kind kind = PGSTAT_KIND_BUILTIN_MIN;
		 kind <= PGSTAT_KIND_BUILTIN_MAX; kind++)
	{
		const PgStat_KindInfo *kind_info = pgstat_get_kind_info(kind);

		if (kind_info == NULL || kind_info->per_backend_entry_size == 0)
			continue;

		pgstat_acc_all_backends_per_kind(kind);
	}
}
