/* -------------------------------------------------------------------------
 *
 * pgstat_tablespace.c
 *	  Implementation of tablespace statistics.
 *
 * This file contains the implementation of tablespace statistics.  It is kept
 * separate from other statistics implementations for the sake of readability.
 *
 * A tablespace has a stats entry for as long as it has a directory.  Entries
 * are created by CREATE TABLESPACE, by the replay of one, and for all the
 * tablespaces found on disk when the stats are reset at startup.  Nothing
 * that counts creates an entry: by the time a count is reported its
 * tablespace may have been dropped, and an entry created then would never be
 * removed.  Counts for a tablespace without an entry are discarded.
 *
 * Counts are kept in process-local memory until they are flushed.  Pending
 * entries would not do for that, as those create the entry they are for.
 *
 * Block I/O on relations is counted by pgstat_count_smgr_io_op_time(), here
 * and in place of the pending pg_stat_io counts.  The flush of the latter
 * collects it, see pgstat_tablespace_collect_io().
 *
 * Copyright (c) 2026, PostgreSQL Global Development Group
 *
 * IDENTIFICATION
 *	  src/backend/utils/activity/pgstat_tablespace.c
 * -------------------------------------------------------------------------
 */

#include "postgres.h"

#include "catalog/pg_tablespace_d.h"
#include "common/relpath.h"
#include "storage/fd.h"
#include "utils/memutils.h"
#include "utils/pgstat_internal.h"


/*
 * Counts of a tablespace that are not flushed yet.  These are never freed.
 */
typedef struct PgStat_PendingTablespace
{
	Oid			spcoid;
	PgStat_Counter temp_files;
	PgStat_Counter temp_bytes;

	/* block I/O on relations, until pgstat_tablespace_collect_io() */
	PgStat_PendingIO io;

	/* what that has collected, by operation */
	bool		have_io;
	PgStat_Counter io_counts[IOOP_NUM_TYPES];
	uint64		io_bytes[IOOP_NUM_TYPES];
	instr_time	io_times[IOOP_NUM_TYPES];

	struct PgStat_PendingTablespace *next;
} PgStat_PendingTablespace;

static PgStat_PendingTablespace *pending_tablespaces = NULL;


/*
 * Report creating the tablespace.
 */
void
pgstat_create_tablespace(Oid spcoid)
{
	/* Ensures that stats are dropped if transaction rolls back */
	pgstat_create_transactional(PGSTAT_KIND_TABLESPACE, InvalidOid, spcoid);

	pgstat_get_entry_ref(PGSTAT_KIND_TABLESPACE, InvalidOid, spcoid,
						 true, NULL);
}

/*
 * Report the replay of the creation of a tablespace.
 *
 * The entry is removed again by the commit record of DROP TABLESPACE, or by
 * the abort record of the transaction creating the tablespace.
 */
void
pgstat_create_tablespace_redo(Oid spcoid)
{
	pgstat_get_entry_ref(PGSTAT_KIND_TABLESPACE, InvalidOid, spcoid,
						 true, NULL);
}

/*
 * Report dropping the tablespace.
 *
 * Ensures that stats are dropped if transaction commits.
 */
void
pgstat_drop_tablespace(Oid spcoid)
{
	pgstat_drop_transactional(PGSTAT_KIND_TABLESPACE, InvalidOid, spcoid);
}

/*
 * Create the entries of all the tablespaces that exist on disk.
 *
 * This runs after the stats were reset at startup, and thus also when a
 * cluster or a base backup is started for the first time.
 */
void
pgstat_create_all_tablespaces(void)
{
	DIR		   *dir;
	struct dirent *de;

	/* these two have no link in pg_tblspc */
	pgstat_get_entry_ref(PGSTAT_KIND_TABLESPACE, InvalidOid,
						 DEFAULTTABLESPACE_OID, true, NULL);
	pgstat_get_entry_ref(PGSTAT_KIND_TABLESPACE, InvalidOid,
						 GLOBALTABLESPACE_OID, true, NULL);

	dir = AllocateDir(PG_TBLSPC_DIR);
	while ((de = ReadDirExtended(dir, PG_TBLSPC_DIR, LOG)) != NULL)
	{
		/* links are named after the OID of their tablespace */
		if (strspn(de->d_name, "0123456789") != strlen(de->d_name))
			continue;

		pgstat_get_entry_ref(PGSTAT_KIND_TABLESPACE, InvalidOid,
							 atooid(de->d_name), true, NULL);
	}
	FreeDir(dir);
}

/*
 * Return the pending counts of a tablespace, or NULL if there is no memory
 * for them.
 */
static PgStat_PendingTablespace *
pgstat_tablespace_pending(Oid spcoid)
{
	PgStat_PendingTablespace *pending;

	for (pending = pending_tablespaces; pending != NULL; pending = pending->next)
	{
		if (pending->spcoid == spcoid)
			return pending;
	}

	pending = MemoryContextAllocExtended(TopMemoryContext,
										 sizeof(PgStat_PendingTablespace),
										 MCXT_ALLOC_NO_OOM | MCXT_ALLOC_ZERO);
	if (pending == NULL)
		return NULL;

	pending->spcoid = spcoid;
	pending->next = pending_tablespaces;
	pending_tablespaces = pending;

	return pending;
}

/*
 * Report a temporary file removed from a tablespace.
 *
 * This runs when files are cleaned up, also after an error, so it does
 * without the count rather than fail if there is no memory to keep it.
 */
void
pgstat_report_tablespace_tempfile(Oid spcoid, size_t filesize)
{
	PgStat_PendingTablespace *pending;

	if (!pgstat_track_counts)
		return;

	/* like TempTablespacePath(), which uses pg_default for these */
	if (spcoid == InvalidOid || spcoid == GLOBALTABLESPACE_OID)
		spcoid = DEFAULTTABLESPACE_OID;

	pending = pgstat_tablespace_pending(spcoid);
	if (pending == NULL)
		return;

	pending->temp_files++;
	pending->temp_bytes += filesize;

	pgstat_report_fixed = true;
}

/*
 * Return the pending counts for block I/O on the relations of a tablespace,
 * or NULL if there is no memory for them.
 *
 * pgstat_count_smgr_io_op_time() calls this once the I/O has been started, so
 * this must not fail.
 */
PgStat_PendingIO *
pgstat_tablespace_pending_io(Oid spcoid)
{
	PgStat_PendingTablespace *pending = pgstat_tablespace_pending(spcoid);

	return pending ? &pending->io : NULL;
}

/*
 * Move the block I/O counted per tablespace to "pending_io", the pending
 * pg_stat_io counts it was kept out of, for pgstat_io_flush_cb().  What the
 * entries of the tablespaces are owed stays here, for
 * pgstat_tablespace_flush_cb().
 *
 * This only touches process-local memory.
 */
void
pgstat_tablespace_collect_io(PgStat_PendingIO *pending_io)
{
	for (PgStat_PendingTablespace *pending = pending_tablespaces;
		 pending != NULL; pending = pending->next)
	{
		PgStat_PendingIO *io = &pending->io;

		if (pg_memory_is_all_zeros(io, sizeof(PgStat_PendingIO)))
			continue;

		for (int io_object = 0; io_object < IOOBJECT_NUM_TYPES; io_object++)
		{
			for (int io_context = 0; io_context < IOCONTEXT_NUM_TYPES; io_context++)
			{
				for (int io_op = 0; io_op < IOOP_NUM_TYPES; io_op++)
				{
					PgStat_Counter counts = io->counts[io_object][io_context][io_op];
					uint64		bytes = io->bytes[io_object][io_context][io_op];
					instr_time	time = io->pending_times[io_object][io_context][io_op];

					pending_io->counts[io_object][io_context][io_op] += counts;
					pending_io->bytes[io_object][io_context][io_op] += bytes;
					INSTR_TIME_ADD(pending_io->pending_times[io_object][io_context][io_op],
								   time);

					pending->io_counts[io_op] += counts;
					pending->io_bytes[io_op] += bytes;
					INSTR_TIME_ADD(pending->io_times[io_op], time);
				}
			}
		}

		memset(io, 0, sizeof(PgStat_PendingIO));
		pending->have_io = true;
	}
}

/*
 * Flush out locally pending tablespace statistics.
 *
 * If nowait is true, this function returns true if the lock of some entry
 * could not be acquired, whose counts are then kept for the next call.
 * Otherwise, return false.
 */
bool
pgstat_tablespace_flush_cb(bool nowait)
{
	bool		partial = false;

	for (PgStat_PendingTablespace *pending = pending_tablespaces;
		 pending != NULL; pending = pending->next)
	{
		PgStat_EntryRef *entry_ref;
		PgStatShared_Tablespace *shtsent;

		if (pending->temp_files == 0 && !pending->have_io)
			continue;

		entry_ref = pgstat_get_entry_ref(PGSTAT_KIND_TABLESPACE, InvalidOid,
										 pending->spcoid, false, NULL);

		if (entry_ref != NULL)
		{
			if (!pgstat_lock_entry(entry_ref, nowait))
			{
				partial = true;
				continue;
			}

			shtsent = (PgStatShared_Tablespace *) entry_ref->shared_stats;
			shtsent->stats.temp_files += pending->temp_files;
			shtsent->stats.temp_bytes += pending->temp_bytes;

			for (int io_op = 0; io_op < IOOP_NUM_TYPES; io_op++)
			{
				shtsent->stats.counts[io_op] += pending->io_counts[io_op];
				shtsent->stats.bytes[io_op] += pending->io_bytes[io_op];
				shtsent->stats.times[io_op] +=
					INSTR_TIME_GET_MICROSEC(pending->io_times[io_op]);
			}

			pgstat_unlock_entry(entry_ref);
		}

		/* the counts are discarded if the tablespace has been dropped */
		pending->temp_files = 0;
		pending->temp_bytes = 0;
		pending->have_io = false;
		memset(pending->io_counts, 0, sizeof(pending->io_counts));
		memset(pending->io_bytes, 0, sizeof(pending->io_bytes));
		memset(pending->io_times, 0, sizeof(pending->io_times));
	}

	return partial;
}

/*
 * Support function for the SQL-callable pgstat* functions.  Returns the
 * collected statistics for one tablespace or NULL.
 */
PgStat_StatTablespaceEntry *
pgstat_fetch_stat_tablespace(Oid spcoid)
{
	return (PgStat_StatTablespaceEntry *)
		pgstat_fetch_entry(PGSTAT_KIND_TABLESPACE, InvalidOid, spcoid, NULL);
}

void
pgstat_tablespace_reset_timestamp_cb(PgStatShared_Common *header, TimestampTz ts)
{
	((PgStatShared_Tablespace *) header)->stats.stat_reset_timestamp = ts;
}
