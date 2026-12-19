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
#define SUBREL_STATE_LAST_UNAPPLIED_NONE	'?'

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
	 * What report_unapplied_change() last reported: the sync state, the local
	 * relation, and the hash value of its SUBSCRIPTIONRELMAP syscache entry.
	 * The state is SUBREL_STATE_LAST_UNAPPLIED_NONE if there is nothing to
	 * remember, and must be set whenever the entry is zeroed, as zero is
	 * SUBREL_STATE_UNKNOWN.
	 *
	 * These are kept when the entry is rebuilt for the same relation under
	 * the same name.  The state is reset when changes for the relation are
	 * applied or its pg_subscription_rel row changes, so a later skip is
	 * reported again.  Not used in partition map entries.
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
