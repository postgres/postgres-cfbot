/*-------------------------------------------------------------------------
 *
 * pg_statistic_ext_rel.h
 *	  definition of the system catalog listing the relations of join
 *	  statistics (pg_statistic_ext_rel)
 *
 * Join statistics belong to none of the relations they join, so their
 * relations cannot be found through pg_statistic_ext.stxrelid.  There is one
 * row per position in the join, so a relation joined to itself has a row for
 * each of its positions, and the statistics can be found from any of their
 * relations.
 *
 * Portions Copyright (c) 1996-2026, PostgreSQL Global Development Group
 * Portions Copyright (c) 1994, Regents of the University of California
 *
 * src/include/catalog/pg_statistic_ext_rel.h
 *
 * NOTES
 *	  The Catalog.pm module reads this file and derives schema
 *	  information.
 *
 *-------------------------------------------------------------------------
 */
#ifndef PG_STATISTIC_EXT_REL_H
#define PG_STATISTIC_EXT_REL_H

#include "catalog/genbki.h"
#include "catalog/pg_statistic_ext_rel_d.h"	/* IWYU pragma: export */

/* ----------------
 *		pg_statistic_ext_rel definition.  cpp turns this into
 *		typedef struct FormData_pg_statistic_ext_rel
 * ----------------
 */
BEGIN_CATALOG_STRUCT

CATALOG(pg_statistic_ext_rel,9897,StatisticExtRelRelationId)
{
	Oid			stxoid BKI_LOOKUP(pg_statistic_ext);	/* statistics object */
	int32		stxrpos;		/* position of the relation in the join,
								 * the varno of its Vars */
	Oid			stxrrelid BKI_LOOKUP(pg_class); /* the relation */
} FormData_pg_statistic_ext_rel;

END_CATALOG_STRUCT

/* ----------------
 *		Form_pg_statistic_ext_rel corresponds to a pointer to a tuple with
 *		the format of pg_statistic_ext_rel relation.
 * ----------------
 */
typedef FormData_pg_statistic_ext_rel *Form_pg_statistic_ext_rel;

DECLARE_UNIQUE_INDEX_PKEY(pg_statistic_ext_rel_stxoid_pos_index, 9898, StatisticExtRelStxoidPosIndexId, pg_statistic_ext_rel, btree(stxoid oid_ops, stxrpos int4_ops));
DECLARE_INDEX(pg_statistic_ext_rel_relid_index, 9899, StatisticExtRelRelidIndexId, pg_statistic_ext_rel, btree(stxrrelid oid_ops));

#endif							/* PG_STATISTIC_EXT_REL_H */
