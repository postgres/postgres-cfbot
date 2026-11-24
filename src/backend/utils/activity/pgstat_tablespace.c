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

		if (pending->temp_files == 0)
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

			pgstat_unlock_entry(entry_ref);
		}

		/* the counts are discarded if the tablespace has been dropped */
		pending->temp_files = 0;
		pending->temp_bytes = 0;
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
