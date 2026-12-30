/* -------------------------------------------------------------------------
 *
 * pgstat_io.c
 *	  Implementation of IO statistics.
 *
 * This file contains the implementation of IO statistics. It is kept separate
 * from pgstat.c to enforce the line between the statistics access / storage
 * implementation and the details about individual types of statistics.
 *
 * Copyright (c) 2021-2026, PostgreSQL Global Development Group
 *
 * IDENTIFICATION
 *	  src/backend/utils/activity/pgstat_io.c
 * -------------------------------------------------------------------------
 */

#include "postgres.h"

#include "access/xlog.h"
#include "executor/instrument.h"
#include "port/pg_bitutils.h"
#include "storage/bufmgr.h"
#include "storage/shmem.h"
#include "utils/memutils.h"
#include "utils/pgstat_internal.h"

static PgStat_PendingIO PendingIOStats;
static bool have_iostats = false;

/*
 * Check that stats have not been counted for any combination of IOObject,
 * IOContext, and IOOp which are not tracked for the passed-in BackendType.
 * Non-zero time with a zero operation count is allowed as there are cases
 * where this may be appropriate -- like when a backend is waiting on IO
 * initiated by another backend.
 *
 * The passed-in PgStat_BktypeIO must contain stats from the BackendType
 * specified by the second parameter. Caller is responsible for locking the
 * passed-in PgStat_BktypeIO, if needed.
 */
bool
pgstat_bktype_io_stats_valid(PgStat_BktypeIO *backend_io,
							 BackendType bktype)
{
	for (int io_object = 0; io_object < IOOBJECT_NUM_TYPES; io_object++)
	{
		for (int io_context = 0; io_context < IOCONTEXT_NUM_TYPES; io_context++)
		{
			for (int io_op = 0; io_op < IOOP_NUM_TYPES; io_op++)
			{
				/* we don't track it, and it is not 0 */
				if (!pgstat_tracks_io_op(bktype, io_object, io_context, io_op) &&
					(backend_io->counts[io_object][io_context][io_op] != 0 ||
					 backend_io->times[io_object][io_context][io_op] != 0))
					return false;
			}
		}
	}

	return true;
}

int
pgstat_bktype_count_potentially_used(BackendType bktype)
{
	int			cnt = 0;

	for (int io_object = 0; io_object < IOOBJECT_NUM_TYPES; io_object++)
	{
		for (int io_context = 0; io_context < IOCONTEXT_NUM_TYPES; io_context++)
		{
			for (int io_op = 0; io_op < IOOP_NUM_TYPES; io_op++)
			{
				/* we do track it */
				if (pgstat_tracks_io_op(bktype, io_object, io_context, io_op))
					cnt++;
			}
		}
	}

	return cnt;
}

void
pgstat_count_io_op(IOObject io_object, IOContext io_context, IOOp io_op,
				   uint32 cnt, uint64 bytes)
{
	Assert((unsigned int) io_object < IOOBJECT_NUM_TYPES);
	Assert((unsigned int) io_context < IOCONTEXT_NUM_TYPES);
	Assert(pgstat_is_ioop_tracked_in_bytes(io_op) || bytes == 0);
	Assert(pgstat_tracks_io_op(MyBackendType, io_object, io_context, io_op));

	PendingIOStats.counts[io_object][io_context][io_op] += cnt;
	PendingIOStats.bytes[io_object][io_context][io_op] += bytes;

	/* Add the per-backend counts */
	pgstat_count_backend_io_op(io_object, io_context, io_op, cnt, bytes);

	have_iostats = true;
	pgstat_report_fixed = true;
}

/*
 * Initialize the internal timing for an IO operation, depending on an
 * IO timing GUC.
 */
instr_time
pgstat_prepare_io_time(bool track_io_guc)
{
	instr_time	io_start;

	if (track_io_guc)
		INSTR_TIME_SET_CURRENT(io_start);
	else
	{
		/*
		 * There is no need to set io_start when an IO timing GUC is disabled.
		 * Initialize it to zero to avoid compiler warnings and to let
		 * pgstat_count_io_op_time() know that timings should be ignored.
		 */
		INSTR_TIME_SET_ZERO(io_start);
	}

	return io_start;
}

/*
 * Bitmask of latencies: below this many nanoseconds all land in bucket 0.
 * Each subsequent bucket covers the next power of two.
 */
#define MIN_PG_STAT_IO_HIST_LATENCY 8191

static inline int
get_bucket_index(uint64 ns)
{
	const uint32 max_index = PGSTAT_IO_HIST_BUCKETS - 1;

	/*
	 * hopefully pre-calculated by the compiler: clzl(8191) =
	 * clz(01111111111111b on uint64)
	 */
	const uint32 min_latency_leading_zeros =
		pg_leading_zero_bits64(MIN_PG_STAT_IO_HIST_LATENCY);

	/*
	 * make sure the tmp value has at least 8191 (our minimum bucket size) as
	 * the result of __builtin_clzl is undefined when operating on 0
	 */
	uint64		tmp = ns | MIN_PG_STAT_IO_HIST_LATENCY;

	/* count leading zeros */
	int			leading_zeros = pg_leading_zero_bits64(tmp);

	/* normalize the index */
	uint32		index = min_latency_leading_zeros - leading_zeros;

	/* clamp it to the maximum */
	return (index > max_index) ? max_index : index;
}

/*
 * Like pgstat_count_io_op() except it also accumulates time.
 *
 * The calls related to pgstat_count_buffer_*() are for pgstat_database.  As
 * pg_stat_database only counts block read and write times, these are done for
 * IOOP_READ, IOOP_WRITE and IOOP_EXTEND.
 *
 * pgBufferUsage is used for EXPLAIN.  pgBufferUsage has write and read stats
 * for shared, local and temporary blocks.  pg_stat_io does not track the
 * activity of temporary blocks, so these are ignored here.
 *
 * If add_hist_sample is false, no latency histogram sample is added, for
 * callers that add it themselves later via pgstat_count_io_hist_sample().
 * Returns the measured elapsed time (zero if timing is disabled).
 *
 * This is inlined into the exported entry points.
 */
static pg_always_inline instr_time
pgstat_count_io_op_time_internal(IOObject io_object, IOContext io_context,
								 IOOp io_op, instr_time start_time,
								 uint32 cnt, uint64 bytes,
								 bool add_hist_sample)
{
	instr_time	io_time;

	INSTR_TIME_SET_ZERO(io_time);

	if (!INSTR_TIME_IS_ZERO(start_time))
	{
		int			bucket_index;

		INSTR_TIME_SET_CURRENT(io_time);
		INSTR_TIME_SUBTRACT(io_time, start_time);

		if (io_object != IOOBJECT_WAL)
		{
			if (io_op == IOOP_WRITE || io_op == IOOP_EXTEND)
			{
				pgstat_count_buffer_write_time(INSTR_TIME_GET_MICROSEC(io_time));
				if (io_object == IOOBJECT_RELATION)
					INSTR_TIME_ADD(pgBufferUsage.shared_blk_write_time, io_time);
				else if (io_object == IOOBJECT_TEMP_RELATION)
					INSTR_TIME_ADD(pgBufferUsage.local_blk_write_time, io_time);
			}
			else if (io_op == IOOP_READ)
			{
				pgstat_count_buffer_read_time(INSTR_TIME_GET_MICROSEC(io_time));
				if (io_object == IOOBJECT_RELATION)
					INSTR_TIME_ADD(pgBufferUsage.shared_blk_read_time, io_time);
				else if (io_object == IOOBJECT_TEMP_RELATION)
					INSTR_TIME_ADD(pgBufferUsage.local_blk_read_time, io_time);
			}
		}

		INSTR_TIME_ADD(PendingIOStats.pending_times[io_object][io_context][io_op],
					   io_time);

		if (add_hist_sample && PendingIOStats.pending_hist_time_buckets != NULL)
		{
			int			offset;
			uint64		latency_ns = INSTR_TIME_GET_NANOSEC(io_time);

			Assert(track_io_timing || track_wal_io_timing);

			/*
			 * Some callers time several operations at once: e.g.
			 * IssuePendingWritebacks() reports all pending writebacks with one
			 * elapsed time.  We cannot tell the operations apart, so account
			 * each of them with the average latency.
			 *
			 * XXX: This is an approximation to avoid polluting writeback code
			 * (sync_file_range()) with too much timing operation.
			 */
			if (cnt > 1)
				latency_ns /= cnt;

			/* calculate the bucket_index based on latency in nanoseconds */
			bucket_index = get_bucket_index(latency_ns);

			offset = PendingIOStats.pending_hist_time_buckets_offsets[io_object][io_context][io_op];

			/*
			 * An untracked combination (see pgstat_tracks_io_op()) has no
			 * slot and is mapped to -1.  pgstat_count_io_op() already asserts
			 * that such combinations are never counted, but in non-assert
			 * builds that would otherwise turn into an out-of-bounds write,
			 * so check at runtime as pgstat_io_flush_cb() does.
			 */
			if (offset >= 0)
			{
				Assert(offset < PendingIOStats.pending_hist_time_buckets_size);

				/*
				 * Add one sample per operation (see above), so that the bucket
				 * counts add up to the operation counts in pg_stat_io.
				 */
				PendingIOStats.pending_hist_time_buckets[offset][bucket_index] +=
					(cnt > 1) ? cnt : 1;
			}
		}

		/* Add the per-backend count */
		pgstat_count_backend_io_op_time(io_object, io_context, io_op,
										io_time);
	}

	pgstat_count_io_op(io_object, io_context, io_op, cnt, bytes);

	return io_time;
}

/*
 * Like pgstat_count_io_op() except it also accumulates time and adds a
 * sample to the latency histogram.
 */
void
pgstat_count_io_op_time(IOObject io_object, IOContext io_context, IOOp io_op,
						instr_time start_time, uint32 cnt, uint64 bytes)
{
	(void) pgstat_count_io_op_time_internal(io_object, io_context, io_op,
											start_time, cnt, bytes, true);
}

/*
 * Like pgstat_count_io_op_time() above, but it does not add a latency
 * histogram sample. It exists for callers that add the sample themselves
 * later, once the actual latency of the IO is known (see
 * pgstat_count_io_hist_sample()).
 *
 * It returns the measured elapsed time (zero if timing is disabled), so that
 * callers needing it do not have to read the clock again.
 */
instr_time
pgstat_count_io_op_time_no_hist(IOObject io_object, IOContext io_context,
								IOOp io_op, instr_time start_time, uint32 cnt,
								uint64 bytes)
{
	return pgstat_count_io_op_time_internal(io_object, io_context, io_op,
											start_time, cnt, bytes, false);
}

/*
 * Add one latency histogram sample of the given duration (prototype).
 */
void
pgstat_count_io_hist_sample(IOObject io_object, IOContext io_context,
							IOOp io_op, instr_time duration)
{
	int			offset;

	if (PendingIOStats.pending_hist_time_buckets == NULL)
		return;
	offset = PendingIOStats.pending_hist_time_buckets_offsets[io_object][io_context][io_op];
	if (offset >= 0)
		PendingIOStats.pending_hist_time_buckets[offset][get_bucket_index(INSTR_TIME_GET_NANOSEC(duration))]++;
}

PgStat_IO *
pgstat_fetch_stat_io(void)
{
	pgstat_snapshot_fixed(PGSTAT_KIND_IO);

	return pgStatLocal.snapshot.io;
}

/*
 * Simpler wrapper of pgstat_io_flush_cb()
 */
void
pgstat_flush_io(bool nowait)
{
	(void) pgstat_io_flush_cb(nowait);
}

/*
 * Flush out locally pending IO statistics
 *
 * If no stats have been recorded, this function returns false.
 *
 * If nowait is true, this function returns true if the lock could not be
 * acquired. Otherwise, return false.
 */
bool
pgstat_io_flush_cb(bool nowait)
{
	LWLock	   *bktype_lock;
	PgStat_BktypeIO *bktype_shstats;
	PgStat_IO  *bk_io;

	if (!have_iostats)
		return false;

	bktype_lock = &pgStatLocal.shmem->io.locks[MyBackendType];
	bktype_shstats =
		&pgStatLocal.shmem->io.stats.stats[MyBackendType];
	bk_io = &pgStatLocal.shmem->io.stats;

	if (!nowait)
		LWLockAcquire(bktype_lock, LW_EXCLUSIVE);
	else if (!LWLockConditionalAcquire(bktype_lock, LW_EXCLUSIVE))
		return true;

	for (int io_object = 0; io_object < IOOBJECT_NUM_TYPES; io_object++)
	{
		for (int io_context = 0; io_context < IOCONTEXT_NUM_TYPES; io_context++)
		{
			for (int io_op = 0; io_op < IOOP_NUM_TYPES; io_op++)
			{
				instr_time	time;

				bktype_shstats->counts[io_object][io_context][io_op] +=
					PendingIOStats.counts[io_object][io_context][io_op];

				bktype_shstats->bytes[io_object][io_context][io_op] +=
					PendingIOStats.bytes[io_object][io_context][io_op];

				time = PendingIOStats.pending_times[io_object][io_context][io_op];

				bktype_shstats->times[io_object][io_context][io_op] +=
					INSTR_TIME_GET_MICROSEC(time);

				/*
				 * If tracking I/O stats, save I/O histograms from backend
				 * local's PendingIOStats by using indirect offsets from the
				 * pending_hist_time_buckets dynamic array (accessed with
				 * offsets to save memory) into shared memory.
				 */
				if (PendingIOStats.pending_hist_time_buckets != NULL)
				{
					int			bktype_shstats_off = bktype_shstats->hist_time_buckets_offsets[io_object][io_context][io_op];
					int			pending_off = PendingIOStats.pending_hist_time_buckets_offsets[io_object][io_context][io_op];

					/*
					 * -1 means here that such mapping doesn't have a slot
					 * (based on pgstat_tracks_io_*()).
					 */
					if (bktype_shstats_off == -1 || pending_off == -1)
						continue;

					Assert(bktype_shstats_off < bk_io->hist_time_buckets_slot_count);
					Assert(pending_off < PendingIOStats.pending_hist_time_buckets_size);

					for (int b = 0; b < PGSTAT_IO_HIST_BUCKETS; b++)
						bk_io->hist_time_buckets_slots[bktype_shstats_off][b] +=
							PendingIOStats.pending_hist_time_buckets[pending_off][b];
				}
			}
		}
	}

	Assert(pgstat_bktype_io_stats_valid(bktype_shstats, MyBackendType));

	LWLockRelease(bktype_lock);

	/*
	 * Avoid overwriting histogram latency array (with offsets) and pointer to
	 * dynamically allocated memory
	 */
	memset(&PendingIOStats, 0, offsetof(PgStat_PendingIO, pending_hist_time_buckets));
	if (PendingIOStats.pending_hist_time_buckets != NULL)
		memset(PendingIOStats.pending_hist_time_buckets, 0,
			   PendingIOStats.pending_hist_time_buckets_size * sizeof(*PendingIOStats.pending_hist_time_buckets));

	have_iostats = false;

	return false;
}

const char *
pgstat_get_io_context_name(IOContext io_context)
{
	switch (io_context)
	{
		case IOCONTEXT_BULKREAD:
			return "bulkread";
		case IOCONTEXT_BULKWRITE:
			return "bulkwrite";
		case IOCONTEXT_INIT:
			return "init";
		case IOCONTEXT_NORMAL:
			return "normal";
		case IOCONTEXT_VACUUM:
			return "vacuum";
	}

	elog(ERROR, "unrecognized IOContext value: %d", io_context);
	pg_unreachable();
}

const char *
pgstat_get_io_object_name(IOObject io_object)
{
	switch (io_object)
	{
		case IOOBJECT_RELATION:
			return "relation";
		case IOOBJECT_TEMP_RELATION:
			return "temp relation";
		case IOOBJECT_WAL:
			return "wal";
	}

	elog(ERROR, "unrecognized IOObject value: %d", io_object);
	pg_unreachable();
}

const char *
pgstat_get_io_op_name(IOOp io_op)
{
	switch (io_op)
	{
		case IOOP_EVICT:
			return "evict";
		case IOOP_FSYNC:
			return "fsync";
		case IOOP_HIT:
			return "hit";
		case IOOP_REUSE:
			return "reuse";
		case IOOP_WRITEBACK:
			return "writeback";
		case IOOP_EXTEND:
			return "extend";
		case IOOP_READ:
			return "read";
		case IOOP_WRITE:
			return "write";
	}

	elog(ERROR, "unrecognized IOOp value: %d", io_op);
	pg_unreachable();
}

void
pgstat_io_init_backend_cb(void)
{
	/* Allocate I/O latency buckets only if we are going to populate it */
	if (track_io_timing || track_wal_io_timing)
	{
		int			alloc_sz,
					io_histograms_used = 0;

		PendingIOStats.pending_hist_time_buckets_size = pgstat_bktype_count_potentially_used(MyBackendType);
		alloc_sz = PendingIOStats.pending_hist_time_buckets_size * sizeof(*PendingIOStats.pending_hist_time_buckets);
		PendingIOStats.pending_hist_time_buckets = MemoryContextAllocZero(TopMemoryContext, alloc_sz);

		for (int io_object = 0; io_object < IOOBJECT_NUM_TYPES; io_object++)
		{
			for (int io_context = 0; io_context < IOCONTEXT_NUM_TYPES; io_context++)
			{
				for (int io_op = 0; io_op < IOOP_NUM_TYPES; io_op++)
				{
					if (pgstat_tracks_io_op(MyBackendType, io_object, io_context, io_op))
					{
						Assert(io_histograms_used < PendingIOStats.pending_hist_time_buckets_size);

						PendingIOStats.pending_hist_time_buckets_offsets[io_object][io_context][io_op] =
							io_histograms_used++;
					}
					else
						PendingIOStats.pending_hist_time_buckets_offsets[io_object][io_context][io_op] = -1;
				}
			}
		}
	}
	else
		PendingIOStats.pending_hist_time_buckets = NULL;
}

/*
 * Establish the indirect mapping from
 * PgStat_BktypeIO.hist_time_buckets_offsets[][][] to
 * PgStat_IO.hist_time_buckets_slots[x], for all backend types.
 *
 * The mapping is a pure function of the pgstat_tracks_io_*() rules. It
 * is recomputed rather than ever trusted from the PGSTAT file.  Returns
 * the number of slots used.
 */
int
pgstat_io_init_hist_offsets(PgStat_IO *io)
{
	int			histogram_slots = 0;

	for (int i = 0; i < BACKEND_NUM_TYPES; i++)
	{
		for (int io_object = 0; io_object < IOOBJECT_NUM_TYPES; io_object++)
		{
			for (int io_context = 0; io_context < IOCONTEXT_NUM_TYPES; io_context++)
			{
				for (int io_op = 0; io_op < IOOP_NUM_TYPES; io_op++)
				{
					if (pgstat_tracks_io_op(i, io_object, io_context, io_op))
						io->stats[i].hist_time_buckets_offsets[io_object][io_context][io_op] =
							histogram_slots++;
					else
						io->stats[i].hist_time_buckets_offsets[io_object][io_context][io_op] =
							-1;
				}
			}
		}
	}

	return histogram_slots;
}

void
pgstat_io_init_shmem_cb(void *stats)
{
	PgStatShared_IO *stat_shmem = (PgStatShared_IO *) stats;
	int			histogram_slots PG_USED_FOR_ASSERTS_ONLY;

	for (int i = 0; i < BACKEND_NUM_TYPES; i++)
		LWLockInitialize(&stat_shmem->locks[i], LWTRANCHE_PGSTATS_DATA);

	histogram_slots = pgstat_io_init_hist_offsets(&stat_shmem->stats);

	/*
	 * Sanity check: the offset table we just produced must use exactly the
	 * number of slots StatsShmemInit() reserved.  Both come from the same
	 * pgstat_tracks_io_*() rules, so mismatch would indicate some bug.
	 */
	Assert(histogram_slots == stat_shmem->stats.hist_time_buckets_slot_count);
}

void
pgstat_io_reset_all_cb(TimestampTz ts)
{
	PgStat_IO  *io_stats = &pgStatLocal.shmem->io.stats;
	int			histogram_slots PG_USED_FOR_ASSERTS_ONLY;

	/*
	 * Never trust the offset tables currently in shared memory.  This is also
	 * called via pgstat_reset_after_failure() when pgstat_read_statsfile()
	 * failed part-way through reading the PGSTAT_KIND_IO chunk, in which case
	 * hist_time_buckets_offsets may contain garbage from the file that would
	 * make the memset() below write outside of hist_time_buckets_slots.  The
	 * mapping is a pure function of the pgstat_tracks_io_*() rules, so
	 * recomputing it here is cheap and yields the same values any concurrent
	 * reader already sees.
	 */
	histogram_slots = pgstat_io_init_hist_offsets(io_stats);
	Assert(histogram_slots == io_stats->hist_time_buckets_slot_count);

	for (int i = 0; i < BACKEND_NUM_TYPES; i++)
	{
		LWLock	   *bktype_lock = &pgStatLocal.shmem->io.locks[i];
		PgStat_BktypeIO *bktype_shstats = &io_stats->stats[i];

		LWLockAcquire(bktype_lock, LW_EXCLUSIVE);

		/*
		 * Use the lock in the first BackendType's PgStat_BktypeIO to protect
		 * the reset timestamp.
		 */
		if (i == 0)
			io_stats->stat_reset_timestamp = ts;

		/* Reset this BackendType's histogram slots */
		for (int io_object = 0; io_object < IOOBJECT_NUM_TYPES; io_object++)
		{
			for (int io_context = 0; io_context < IOCONTEXT_NUM_TYPES; io_context++)
			{
				for (int io_op = 0; io_op < IOOP_NUM_TYPES; io_op++)
				{
					int			off = bktype_shstats->hist_time_buckets_offsets[io_object][io_context][io_op];

					if (off == -1)
						continue;
					memset(io_stats->hist_time_buckets_slots[off], 0,
						   sizeof(io_stats->hist_time_buckets_slots[off]));
				}
			}
		}

		/* Avoid resetting our indirect mapping offsets */
		memset(bktype_shstats, 0, offsetof(PgStat_BktypeIO, hist_time_buckets_offsets));
		LWLockRelease(bktype_lock);
	}
}

void
pgstat_io_snapshot_cb(void)
{
	PgStat_IO  *shmem_io = &pgStatLocal.shmem->io.stats;

	if (unlikely(pgStatLocal.snapshot.io == NULL))
	{
		int			n = shmem_io->hist_time_buckets_slot_count;

		pgStatLocal.snapshot.io = MemoryContextAllocZero(TopMemoryContext,
														 sizeof(PgStat_IO));

		/*
		 * Allocated on demand in private (TopMemoryContext) memory and points
		 * to the same indirect offsets.
		 */
		pgStatLocal.snapshot.io->hist_time_buckets_slot_count = n;
		pgStatLocal.snapshot.io->hist_time_buckets_slots =
			MemoryContextAllocZero(TopMemoryContext,
								   (size_t) n * PGSTAT_IO_HIST_BUCKETS *
								   sizeof(uint64));
	}

	for (int i = 0; i < BACKEND_NUM_TYPES; i++)
	{
		LWLock	   *bktype_lock = &pgStatLocal.shmem->io.locks[i];
		PgStat_BktypeIO *bktype_shstats = &shmem_io->stats[i];
		PgStat_BktypeIO *bktype_snap = &pgStatLocal.snapshot.io->stats[i];

		LWLockAcquire(bktype_lock, LW_SHARED);

		/*
		 * Use the lock in the first BackendType's PgStat_BktypeIO to protect
		 * the reset timestamp as well.
		 */
		if (i == 0)
			pgStatLocal.snapshot.io->stat_reset_timestamp =
				shmem_io->stat_reset_timestamp;

		/* using struct assignment due to better type safety */
		*bktype_snap = *bktype_shstats;

		/* Copy this BackendType's histogram slots */
		for (int io_object = 0; io_object < IOOBJECT_NUM_TYPES; io_object++)
		{
			for (int io_context = 0; io_context < IOCONTEXT_NUM_TYPES; io_context++)
			{
				for (int io_op = 0; io_op < IOOP_NUM_TYPES; io_op++)
				{
					int			off = bktype_shstats->hist_time_buckets_offsets[io_object][io_context][io_op];

					if (off == -1)
						continue;
					memcpy(pgStatLocal.snapshot.io->hist_time_buckets_slots[off],
						   shmem_io->hist_time_buckets_slots[off],
						   sizeof(shmem_io->hist_time_buckets_slots[off]));
				}
			}
		}

		LWLockRelease(bktype_lock);
	}
}

/*
 * IO statistics are not collected for all BackendTypes.
 *
 * The following BackendTypes do not participate in the cumulative stats
 * subsystem or do not perform IO on which we currently track:
 * - Dead-end backend because it is not connected to shared memory and
 *   doesn't do any IO
 * - Syslogger because it is not connected to shared memory
 * - Archiver because most relevant archiving IO is delegated to a
 *   specialized command or module
 * - IO worker because asynchronous IO statistics are attributed to the
 *   submitting backend rather than the worker
 *
 * Function returns true if BackendType participates in the cumulative stats
 * subsystem for IO and false if it does not.
 *
 * When adding a new BackendType, also consider adding relevant restrictions to
 * pgstat_tracks_io_object() and pgstat_tracks_io_op().
 */
bool
pgstat_tracks_io_bktype(BackendType bktype)
{
	/*
	 * List every type so that new backend types trigger a warning about
	 * needing to adjust this switch.
	 */
	switch (bktype)
	{
		case B_INVALID:
		case B_DEAD_END_BACKEND:
		case B_ARCHIVER:
		case B_IO_WORKER:
		case B_LOGGER:
			return false;

		case B_DATACHECKSUMSWORKER_LAUNCHER:
		case B_DATACHECKSUMSWORKER_WORKER:
		case B_AUTOVAC_LAUNCHER:
		case B_AUTOVAC_WORKER:
		case B_BACKEND:
		case B_BG_WORKER:
		case B_BG_WRITER:
		case B_CHECKPOINTER:
		case B_SLOTSYNC_WORKER:
		case B_STANDALONE_BACKEND:
		case B_STARTUP:
		case B_WAL_RECEIVER:
		case B_WAL_SENDER:
		case B_WAL_SUMMARIZER:
		case B_WAL_WRITER:
			return true;
	}

	return false;
}

/*
 * Some BackendTypes do not perform IO on certain IOObjects or in certain
 * IOContexts. Some IOObjects are never operated on in some IOContexts. Check
 * that the given BackendType is expected to do IO in the given IOContext and
 * on the given IOObject and that the given IOObject is expected to be operated
 * on in the given IOContext.
 */
bool
pgstat_tracks_io_object(BackendType bktype, IOObject io_object,
						IOContext io_context)
{
	bool		no_temp_rel;

	/*
	 * Some BackendTypes should never track IO statistics.
	 */
	if (!pgstat_tracks_io_bktype(bktype))
		return false;

	/*
	 * Currently, IO on IOOBJECT_WAL objects can only occur in the
	 * IOCONTEXT_NORMAL and IOCONTEXT_INIT IOContexts.
	 */
	if (io_object == IOOBJECT_WAL &&
		(io_context != IOCONTEXT_NORMAL &&
		 io_context != IOCONTEXT_INIT))
		return false;

	/*
	 * Currently, IO on temporary relations can only occur in the
	 * IOCONTEXT_NORMAL IOContext.
	 */
	if (io_context != IOCONTEXT_NORMAL &&
		io_object == IOOBJECT_TEMP_RELATION)
		return false;

	/*
	 * In core Postgres, only regular backends, autovacuum workers, WAL Sender
	 * processes executing queries and standalone backends (single-user mode)
	 * will use local buffers and operate on temporary relations. Parallel
	 * workers will not use local buffers (see InitLocalBuffers()); however,
	 * extensions leveraging background workers have no such limitation, so
	 * track IO on IOOBJECT_TEMP_RELATION for BackendType B_BG_WORKER.
	 */
	no_temp_rel = bktype == B_AUTOVAC_LAUNCHER || bktype == B_BG_WRITER ||
		bktype == B_CHECKPOINTER || bktype == B_STARTUP ||
		bktype == B_WAL_SUMMARIZER || bktype == B_WAL_WRITER ||
		bktype == B_WAL_RECEIVER;

	if (no_temp_rel && io_context == IOCONTEXT_NORMAL &&
		io_object == IOOBJECT_TEMP_RELATION)
		return false;

	/*
	 * Some BackendTypes only perform IO under IOOBJECT_WAL, hence exclude all
	 * rows for all the other objects for these.
	 */
	if ((bktype == B_WAL_SUMMARIZER || bktype == B_WAL_RECEIVER ||
		 bktype == B_WAL_WRITER) && io_object != IOOBJECT_WAL)
		return false;

	/*
	 * Some BackendTypes do not currently perform any IO in certain
	 * IOContexts, and, while it may not be inherently incorrect for them to
	 * do so, excluding those rows from the view makes the view easier to use.
	 */
	if ((bktype == B_CHECKPOINTER || bktype == B_BG_WRITER) &&
		(io_context == IOCONTEXT_BULKREAD ||
		 io_context == IOCONTEXT_BULKWRITE ||
		 io_context == IOCONTEXT_VACUUM))
		return false;

	/* The autovacuum launcher only scans catalogs. */
	if (bktype == B_AUTOVAC_LAUNCHER &&
		(io_context == IOCONTEXT_VACUUM || io_context == IOCONTEXT_BULKWRITE))
		return false;

	/*
	 * The data checksums launcher scans catalogs and emits WAL records for
	 * checksum state changes. Catalog scans can use a bulkread strategy.
	 */
	if (bktype == B_DATACHECKSUMSWORKER_LAUNCHER)
	{
		if (io_object == IOOBJECT_WAL ||
			(io_object == IOOBJECT_RELATION &&
			 (io_context == IOCONTEXT_BULKREAD ||
			  io_context == IOCONTEXT_NORMAL)))
			return true;

		return false;
	}

	/*
	 * The worker also scans catalogs, then processes relations using a vacuum
	 * access strategy. Catalog scans can use a bulkread strategy.
	 */
	if (bktype == B_DATACHECKSUMSWORKER_WORKER)
	{
		if (io_object == IOOBJECT_WAL ||
			(io_object == IOOBJECT_RELATION &&
			 (io_context == IOCONTEXT_BULKREAD ||
			  io_context == IOCONTEXT_NORMAL ||
			  io_context == IOCONTEXT_VACUUM)))
			return true;

		return false;
	}

	return true;
}

/*
 * Some BackendTypes will never do certain IOOps and some IOOps should not
 * occur in certain IOContexts or on certain IOObjects. Check that the given
 * IOOp is valid for the given BackendType in the given IOContext and on the
 * given IOObject. Note that there are currently no cases of an IOOp being
 * invalid for a particular BackendType only within a certain IOContext and/or
 * only on a certain IOObject.
 */
bool
pgstat_tracks_io_op(BackendType bktype, IOObject io_object,
					IOContext io_context, IOOp io_op)
{
	bool		strategy_io_context;

	/* if (io_context, io_object) will never collect stats, we're done */
	if (!pgstat_tracks_io_object(bktype, io_object, io_context))
		return false;

	/*
	 * Some BackendTypes will not do certain IOOps.
	 */
	if (bktype == B_BG_WRITER &&
		(io_op == IOOP_READ || io_op == IOOP_EVICT || io_op == IOOP_HIT))
		return false;

	if (bktype == B_CHECKPOINTER &&
		((io_object != IOOBJECT_WAL && io_op == IOOP_READ) ||
		 (io_op == IOOP_EVICT || io_op == IOOP_HIT)))
		return false;

	if ((bktype == B_BG_WRITER || bktype == B_CHECKPOINTER) &&
		io_op == IOOP_EXTEND)
		return false;

	/*
	 * Some BackendTypes do not perform reads with IOOBJECT_WAL, either from a
	 * WAL file or from the WAL buffers.
	 */
	if (io_object == IOOBJECT_WAL &&
		(io_op == IOOP_READ || io_op == IOOP_HIT) &&
		(bktype == B_WAL_RECEIVER || bktype == B_BG_WRITER ||
		 bktype == B_AUTOVAC_LAUNCHER ||
		 bktype == B_DATACHECKSUMSWORKER_LAUNCHER ||
		 bktype == B_DATACHECKSUMSWORKER_WORKER ||
		 bktype == B_WAL_WRITER))
		return false;

	/*
	 * Temporary tables are not logged and thus do not require fsync'ing.
	 * Writeback is not requested for temporary tables.
	 */
	if (io_object == IOOBJECT_TEMP_RELATION &&
		(io_op == IOOP_FSYNC || io_op == IOOP_WRITEBACK))
		return false;

	/*
	 * Some IOOps are not valid in certain IOContexts and some IOOps are only
	 * valid in certain contexts.
	 */
	if (io_context == IOCONTEXT_BULKREAD && io_op == IOOP_EXTEND)
		return false;

	strategy_io_context = io_context == IOCONTEXT_BULKREAD ||
		io_context == IOCONTEXT_BULKWRITE || io_context == IOCONTEXT_VACUUM;

	/*
	 * IOOP_REUSE is only relevant when a BufferAccessStrategy is in use.
	 */
	if (!strategy_io_context && io_op == IOOP_REUSE)
		return false;

	/*
	 * IOOBJECT_WAL IOObject will not do certain IOOps depending on IOContext.
	 */
	if (io_object == IOOBJECT_WAL && io_context == IOCONTEXT_INIT &&
		!(io_op == IOOP_WRITE || io_op == IOOP_FSYNC))
		return false;

	if (io_object == IOOBJECT_WAL && io_context == IOCONTEXT_NORMAL &&
		!(io_op == IOOP_WRITE || io_op == IOOP_READ || io_op == IOOP_FSYNC ||
		  io_op == IOOP_HIT))
		return false;

	/*
	 * IOOP_FSYNC IOOps done by a backend using a BufferAccessStrategy are
	 * counted in the IOCONTEXT_NORMAL IOContext. See comment in
	 * register_dirty_segment() for more details.
	 */
	if (strategy_io_context && io_op == IOOP_FSYNC)
		return false;


	return true;
}

/*
 * Total number of really usable combinations of (BackendType, IOObject,
 * IOContext, IOOp) that we consider trackable.
 */
int
pgstat_io_get_sum_tracked(void)
{
	int			sum = 0;

	for (int i = 0; i < BACKEND_NUM_TYPES; i++)
		sum += pgstat_bktype_count_potentially_used(i);

	return sum;
}

/*
 * Returns number of bytes for shared memory required by
 * PgStat_IO.hist_time_buckets_slots.
 */
Size
pgstat_io_histogram_shmem_size(void)
{
	return mul_size(pgstat_io_get_sum_tracked(),
					PGSTAT_IO_HIST_BUCKETS * sizeof(uint64));
}
