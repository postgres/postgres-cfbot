/*-------------------------------------------------------------------------
 *
 * relreclaim.h
 *	  Asynchronous background reclamation of unlinked relation segments.
 *
 * Portions Copyright (c) 1996-2026, PostgreSQL Global Development Group
 * Portions Copyright (c) 1994, Regents of the University of California
 *
 * src/include/storage/relreclaim.h
 *
 *-------------------------------------------------------------------------
 */
#ifndef RELRECLAIM_H
#define RELRECLAIM_H

#include "common/relpath.h"
#include "storage/block.h"
#include "storage/relfilelocator.h"
#include "storage/shmem.h"

/* GUC */
extern PGDLLIMPORT bool defer_relation_unlink;

/* ShmemCallbacks declared via storage/subsystemlist.h */
extern const ShmemCallbacks RelReclaimShmemCallbacks;

/* Auxiliary process entry point */
pg_noreturn extern void RelReclaimMain(const void *startup_data,
									   size_t startup_data_len);

/* Detachment API called by md.c */
extern bool RelReclaimCanDefer(RelFileLocatorBackend rlocator);
extern bool RelReclaimDetachSegment(RelFileLocatorBackend rlocator,
									ForkNumber forknum,
									BlockNumber segno,
									const char *src_path);

/* Inline drain for DROP TABLESPACE, tblspc_redo(), and ENOSPC rescue */
extern bool RelReclaimDrainTablespace(Oid spcOid, int elevel);
extern bool RelReclaimTryFreeSpace(Oid spcOid, const char *target_path,
								   int64 needed_bytes, int *attempts);

#endif							/* RELRECLAIM_H */
