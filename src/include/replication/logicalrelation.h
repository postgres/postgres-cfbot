/*-------------------------------------------------------------------------
 *
 * logicalrelation.h
 *	  Relation definitions for logical replication relation mapping.
 *
 * Portions Copyright (c) 2016-2026, PostgreSQL Global Development Group
 *
 * src/include/replication/logicalrelation.h
 *
 *-------------------------------------------------------------------------
 */
#ifndef LOGICALRELATION_H
#define LOGICALRELATION_H

#include "access/attmap.h"
#include "catalog/index.h"
#include "replication/logicalproto.h"

/*
 * Value of LogicalRepRelMapEntry.last_unapplied_state when nothing has been
 * reported.  It is compared with the entry's sync state, so it must differ
 * from every SUBREL_STATE_* value in pg_subscription_rel.h, including
 * SUBREL_STATE_UNKNOWN ('\0').
 */
#define SUBREL_STATE_UNAPPLIED_NOT_REPORTED	'?'

typedef struct LogicalRepRelMapEntry
{
	LogicalRepRelation remoterel;	/* key is remoterel.remoteid */

	/*
	 * Validity flag -- when false, revalidate all derived info at next
	 * logicalrep_rel_open.  (While the localrel is open, we assume our lock
	 * on that rel ensures the info remains good.)
	 */
	bool		localrelvalid;

	/* Mapping to local relation. */
	Oid			localreloid;	/* local relation id */
	Relation	localrel;		/* relcache entry (NULL when closed) */
	AttrMap    *attrmap;		/* map of local attributes to remote ones */
	bool		updatable;		/* Can apply updates/deletes? */
	Oid			localindexoid;	/* which index to use, or InvalidOid if none */
	bool		idxisreplident; /* is it the relation's replica identity or
								 * primary key, rather than an index usable
								 * for a REPLICA IDENTITY FULL remote
								 * relation? */

	/* Sync state. */
	char		state;
	XLogRecPtr	statelsn;

	/*
	 * Used by report_unapplied_change() to report skipped changes only once.
	 * When a skip is reported, these remember the sync state, the local
	 * relation and the hash value of its SUBSCRIPTIONRELMAP entry; later
	 * skips stay quiet while the state and the local relation do not change.
	 *
	 * last_unapplied_state is SUBREL_STATE_UNAPPLIED_NOT_REPORTED until a
	 * skip is reported, and again after a change is applied or the
	 * pg_subscription_rel row changes.  It is set explicitly when the entry
	 * is built, as zero is SUBREL_STATE_UNKNOWN, the state remembered after a
	 * skip is reported for a relation not in the subscription.  The fields
	 * are kept when the entry is rebuilt under the same name.
	 */
	char		last_unapplied_state;
	Oid			last_unapplied_relid;
	uint32		last_unapplied_hashvalue;
} LogicalRepRelMapEntry;

extern void logicalrep_relmap_update(LogicalRepRelation *remoterel);
extern void logicalrep_partmap_reset_relmap(LogicalRepRelation *remoterel);

extern LogicalRepRelMapEntry *logicalrep_rel_open(LogicalRepRelId remoteid,
												  LOCKMODE lockmode);
extern LogicalRepRelMapEntry *logicalrep_partition_open(LogicalRepRelMapEntry *root,
														Relation partrel, AttrMap *map);
extern void logicalrep_rel_close(LogicalRepRelMapEntry *rel,
								 LOCKMODE lockmode);
extern bool IsIndexUsableForReplicaIdentityFull(Relation idxrel, AttrMap *attrmap);
extern Oid	GetRelationIdentityOrPK(Relation rel);

#endif							/* LOGICALRELATION_H */
