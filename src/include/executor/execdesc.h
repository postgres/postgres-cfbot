/*-------------------------------------------------------------------------
 *
 * execdesc.h
 *	  plan and query descriptor accessor macros used by the executor
 *	  and related modules.
 *
 *
 * Portions Copyright (c) 1996-2026, PostgreSQL Global Development Group
 * Portions Copyright (c) 1994, Regents of the University of California
 *
 * src/include/executor/execdesc.h
 *
 *-------------------------------------------------------------------------
 */
#ifndef EXECDESC_H
#define EXECDESC_H

#include "nodes/execnodes.h"
#include "tcop/dest.h"


/* ----------------
 *		query descriptor:
 *
 *	a QueryDesc encapsulates everything that the executor
 *	needs to execute the query.
 *
 *	For the convenience of SQL-language functions, we also support QueryDescs
 *	containing utility statements; these must not be passed to the executor
 *	however.
 * ---------------------
 */
typedef struct QueryDesc
{
	/* These fields are provided by CreateQueryDesc */
	CmdType		operation;		/* CMD_SELECT, CMD_UPDATE, etc. */
	PlannedStmt *plannedstmt;	/* planner's output (could be utility, too) */
	const char *sourceText;		/* source text of the query */
	Snapshot	snapshot;		/* snapshot to use for query */
	Snapshot	crosscheck_snapshot;	/* crosscheck for RI update/delete */
	DestReceiver *dest;			/* the destination for tuple output */
	ParamListInfo params;		/* param values being passed in */
	QueryEnvironment *queryEnv; /* query environment passed in */
	int			instrument_options; /* OR of InstrumentOption flags */
	int			query_instr_options;	/* OR of InstrumentOption flags for
										 * query_instr */

	/* These fields are set by ExecutorStart */
	TupleDesc	tupDesc;		/* descriptor for result tuples */
	EState	   *estate;			/* executor's query-wide state */
	PlanState  *planstate;		/* tree of per-plan-node state */

	/* This field is set by ExecutePlan */
	bool		already_executed;	/* true if previously executed */

	/*
	 * Set up by ExecutorStart if query_instr_options or instrument_options
	 * are set, with the timing, buffer and WAL tracking they asked for; NULL
	 * otherwise.  It is the same entry as EState.es_query_instr.
	 *
	 * This is for extensions to read the query's totals from.  The executor
	 * starts and stops the entry itself, through the EState, around every
	 * ExecutorRun and ExecutorFinish call, whether or not this field is set.
	 * Taking the entry off the QueryDesc, to start and stop it oneself, thus
	 * does not keep the executor from doing so as well.  To have work of its
	 * own included, an extension can run the entry an additional time around
	 * that work (InstrQueryStart, InstrQueryStop), outside of the executor's
	 * own runs and before ExecutorFinish finalizes it.
	 */
	struct QueryInstrumentation *query_instr;	/* query level instrumentation */

	/* Private state of extensions; see GetQueryDescExtensionId() */
	void	  **extension_state;
	int			extension_state_allocated;
} QueryDesc;

/* in pquery.c */
extern QueryDesc *CreateQueryDesc(PlannedStmt *plannedstmt,
								  const char *sourceText,
								  Snapshot snapshot,
								  Snapshot crosscheck_snapshot,
								  DestReceiver *dest,
								  ParamListInfo params,
								  QueryEnvironment *queryEnv,
								  int instrument_options);

extern void FreeQueryDesc(QueryDesc *qdesc);

extern int	GetQueryDescExtensionId(const char *extension_name);
extern void *GetQueryDescExtensionState(QueryDesc *qdesc, int extension_id);
extern void SetQueryDescExtensionState(QueryDesc *qdesc, int extension_id,
									   void *opaque);

#endif							/* EXECDESC_H  */
