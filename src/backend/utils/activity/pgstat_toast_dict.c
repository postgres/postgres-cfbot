/* -------------------------------------------------------------------------
 *
 * pgstat_toast_dict.c
 *	  Implementation of TOAST compression dictionary statistics.
 *
 * This file contains the implementation of the statistics of TOAST
 * compression dictionaries (the zstd_dict and lz4_dict compression
 * methods).  It is kept separate from pgstat.c to enforce the line between
 * the statistics access / storage implementation and the details about
 * individual types of statistics.
 *
 * The counters are cluster-wide, one set for all dictionaries:
 *
 * compressed: values compressed with a dictionary, counted where
 * toast_compress_datum_rel() gets a result from the dictionary codec.
 *
 * compress_skipped: values of a dictionary method column compressed without
 * a dictionary, because the column had no usable one (none trained yet, or
 * only one trained by the current transaction), counted where
 * toast_compress_datum_rel() falls back to plain zstd or lz4.  Index and
 * BRIN tuples, which never use a dictionary, are not counted.
 *
 * decompressed: values decompressed with a dictionary, whole or a prefix.
 *
 * contained: dictionary-compressed values decompressed when stored into a
 * heap table, in toast_tuple_init(), because the target column may not keep
 * them as they are: another column or table, a non-current dictionary in a
 * rewrite.  Each is also counted in decompressed.
 *
 * cache_hits and cache_misses: lookups of a dictionary in the per-backend
 * cache of prepared dictionaries; a miss reads the dictionary from the
 * catalog and, for zstd, digests it.
 *
 * dicts_trained, dicts_retired, dicts_deleted: dictionaries installed by
 * pg_train_toast_dictionary(), and marked retired and deleted by a rewrite
 * or truncation of their table (toast_dictionary_retire()).
 *
 * The counting functions are called once per value on paths that compress
 * or decompress it anyway, so they only bump a backend-local counter.
 *
 * Copyright (c) 2001-2026, PostgreSQL Global Development Group
 *
 * IDENTIFICATION
 *	  src/backend/utils/activity/pgstat_toast_dict.c
 * -------------------------------------------------------------------------
 */

#include "postgres.h"

#include "utils/pgstat_internal.h"


/*
 * Counts not yet flushed to shared memory.  Static memory, so that counting
 * never allocates.
 */
static PgStat_ToastDictCounters PendingToastDictStats;
static bool have_toast_dict_stats = false;


/*
 * Counting functions, called from toast_dictionary.c and the TOAST code.
 */
#define PGSTAT_COUNT_TOAST_DICT(stat)						\
void														\
CppConcat(pgstat_count_toast_dict_,stat)(void)				\
{															\
	PendingToastDictStats.stat++;							\
	have_toast_dict_stats = true;							\
	pgstat_report_fixed = true;								\
}

/* pgstat_count_toast_dict_compressed */
PGSTAT_COUNT_TOAST_DICT(compressed)

/* pgstat_count_toast_dict_compress_skipped */
PGSTAT_COUNT_TOAST_DICT(compress_skipped)

/* pgstat_count_toast_dict_decompressed */
PGSTAT_COUNT_TOAST_DICT(decompressed)

/* pgstat_count_toast_dict_contained */
PGSTAT_COUNT_TOAST_DICT(contained)

/* pgstat_count_toast_dict_cache_hits */
PGSTAT_COUNT_TOAST_DICT(cache_hits)

/* pgstat_count_toast_dict_cache_misses */
PGSTAT_COUNT_TOAST_DICT(cache_misses)

/* pgstat_count_toast_dict_dicts_trained */
PGSTAT_COUNT_TOAST_DICT(dicts_trained)

/* pgstat_count_toast_dict_dicts_retired */
PGSTAT_COUNT_TOAST_DICT(dicts_retired)

/* pgstat_count_toast_dict_dicts_deleted */
PGSTAT_COUNT_TOAST_DICT(dicts_deleted)

/*
 * Support function for the SQL-callable pgstat* functions.  Returns a
 * pointer to the TOAST compression dictionary statistics struct.
 */
PgStat_ToastDictStats *
pgstat_fetch_stat_toast_dict(void)
{
	pgstat_snapshot_fixed(PGSTAT_KIND_TOAST_DICT);

	return &pgStatLocal.snapshot.toast_dict;
}

/*
 * Flush out locally pending TOAST compression dictionary statistics.
 *
 * If nowait is true, this function returns true if the lock could not be
 * acquired.  Otherwise, return false.
 */
bool
pgstat_toast_dict_flush_cb(bool nowait)
{
	PgStatShared_ToastDict *stats_shmem = &pgStatLocal.shmem->toast_dict;

	if (!have_toast_dict_stats)
		return false;

	if (!nowait)
		LWLockAcquire(&stats_shmem->lock, LW_EXCLUSIVE);
	else if (!LWLockConditionalAcquire(&stats_shmem->lock, LW_EXCLUSIVE))
		return true;

#define TOASTDICT_ACC(fld) \
	(stats_shmem->stats.counters.fld += PendingToastDictStats.fld)
	TOASTDICT_ACC(compressed);
	TOASTDICT_ACC(compress_skipped);
	TOASTDICT_ACC(decompressed);
	TOASTDICT_ACC(contained);
	TOASTDICT_ACC(cache_hits);
	TOASTDICT_ACC(cache_misses);
	TOASTDICT_ACC(dicts_trained);
	TOASTDICT_ACC(dicts_retired);
	TOASTDICT_ACC(dicts_deleted);
#undef TOASTDICT_ACC

	LWLockRelease(&stats_shmem->lock);

	memset(&PendingToastDictStats, 0, sizeof(PendingToastDictStats));
	have_toast_dict_stats = false;

	return false;
}

void
pgstat_toast_dict_init_shmem_cb(void *stats)
{
	PgStatShared_ToastDict *stats_shmem = (PgStatShared_ToastDict *) stats;

	LWLockInitialize(&stats_shmem->lock, LWTRANCHE_PGSTATS_DATA);
}

void
pgstat_toast_dict_reset_all_cb(TimestampTz ts)
{
	PgStatShared_ToastDict *stats_shmem = &pgStatLocal.shmem->toast_dict;

	LWLockAcquire(&stats_shmem->lock, LW_EXCLUSIVE);
	memset(&stats_shmem->stats, 0, sizeof(stats_shmem->stats));
	stats_shmem->stats.stat_reset_timestamp = ts;
	LWLockRelease(&stats_shmem->lock);
}

void
pgstat_toast_dict_snapshot_cb(void)
{
	PgStatShared_ToastDict *stats_shmem = &pgStatLocal.shmem->toast_dict;

	LWLockAcquire(&stats_shmem->lock, LW_SHARED);
	memcpy(&pgStatLocal.snapshot.toast_dict, &stats_shmem->stats,
		   sizeof(pgStatLocal.snapshot.toast_dict));
	LWLockRelease(&stats_shmem->lock);
}
