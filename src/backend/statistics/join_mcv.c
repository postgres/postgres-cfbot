/*-------------------------------------------------------------------------
 *
 * join_mcv.c
 *	  POSTGRES join MCV lists
 *
 * Join MCV statistics are MCV lists over the rows of a join.  The statistics
 * object belongs to none of the tables it joins, and ANALYZE STATISTICS
 * samples one of the tables and looks up the rows of the others through
 * indexes on their join columns.
 *
 * Portions Copyright (c) 1996-2026, PostgreSQL Global Development Group
 * Portions Copyright (c) 1994, Regents of the University of California
 *
 * IDENTIFICATION
 *	  src/backend/statistics/join_mcv.c
 *
 *-------------------------------------------------------------------------
 */
#include "postgres.h"

#include "access/amapi.h"
#include "access/genam.h"
#include "access/htup_details.h"
#include "access/sysattr.h"
#include "access/table.h"
#include "access/tableam.h"
#include "access/transam.h"
#include "catalog/pg_index.h"
#include "catalog/pg_statistic_ext.h"
#include "catalog/pg_type.h"
#include "common/hashfn.h"
#include "common/int.h"
#include "commands/vacuum.h"
#include "executor/tuptable.h"
#include "fmgr.h"
#include "nodes/nodeFuncs.h"
#include "optimizer/joininfo.h"
#include "optimizer/optimizer.h"
#include "optimizer/pathnode.h"
#include "optimizer/paths.h"
#include "rewrite/rewriteManip.h"
#include "statistics/extended_stats_internal.h"
#include "statistics/statistics.h"
#include "utils/datum.h"
#include "utils/lsyscache.h"
#include "utils/rel.h"
#include "utils/relcache.h"
#include "utils/sampling.h"
#include "utils/selfuncs.h"
#include "utils/snapmgr.h"
#include "utils/syscache.h"
#include "utils/typcache.h"


/*
 * One filter clause that join statistics can estimate.
 */
typedef struct JoinMCVFilter
{
	RestrictInfo *rinfo;		/* the filter clause */
	RelOptInfo *rel;			/* the relation it filters */
	Expr	   *stat_clause;	/* the clause with the stat's varnos */
} JoinMCVFilter;

/*
 * One relation of a join statistics object, as the query joins it.
 */
typedef struct JoinStatRel
{
	RelOptInfo *rel;			/* the relation in the query */
	Index		stat_varno;		/* its varno in the stat's definition */
	Bitmapset  *joinkeys;		/* its columns in the stat's join conditions,
								 * offset by
								 * FirstLowInvalidHeapAttributeNumber */
} JoinStatRel;

/*
 * One join condition of a join statistics object between two of its
 * relations, the first numbered before the other in the stat's definition,
 * as the planner matches it.
 */
typedef struct JoinStatCond
{
	Index		first_varno;	/* the first relation, by position */
	Index		other_varno;	/* the other relation, by position */
	AttrNumber	first_key;		/* the first relation's column */
	AttrNumber	other_key;		/* the other relation's column */
	Oid			opno;			/* operator for the (first, other) order */
	Oid			collid;			/* the condition's collation */
} JoinStatCond;

/*
 * A column of the join samples statext_join_mcv_build() draws: a column of
 * the stat, or the column of an earlier table in a condition a lookup
 * checks.  The columns are ordered by the step their table joins at, so
 * the sample of each step has a prefix of them.
 */
typedef struct JoinSampleColumn
{
	Index		varno;			/* its table, by position */
	AttrNumber	attnum;			/* its attnum in its table */
	int16		typlen;
	bool		typbyval;
} JoinSampleColumn;

/*
 * A sample of the join of the tables joined after some steps, stored by
 * column, the first ncols of the columns of the build.  A row's values are
 * values[col][row].  totalrows is the estimated number of rows of the join
 * the sample is drawn from, as acquire_sample_rows() returns a table's.
 */
typedef struct JoinSample
{
	int			numrows;
	int			ncols;
	Datum	  **values;
	bool	  **nulls;
	double		totalrows;
} JoinSample;

/*
 * Entries in the simplehash hash table JoinKeysTable, used by sample_index()
 * to group the rows of its input sample by their join values, one per key of
 * the lookup.
 */
typedef struct JoinKeysGroup
{
	Datum	   *values;			/* the join values */
	List	   *rows;			/* indexes of the input rows having them */
	uint32		hash;			/* hash code for the values */
	char		status;			/* status code used by simplehash.h */
} JoinKeysGroup;

/*
 * The private data of the JoinKeysTable and JoinScanTable hash tables: the
 * input sample's column of each of their first nkeys keys.
 */
typedef struct JoinKeysAttrs
{
	int			nkeys;
	JoinSampleColumn **cols;
} JoinKeysAttrs;

/*
 * Entries in the simplehash hash table JoinScanTable, used by sample_index()
 * to group the JoinKeysGroups by the values of the scan keys, which the
 * index is probed with.
 */
typedef struct JoinScanGroup
{
	Datum	   *values;			/* the values of the scan keys */
	List	   *keygroups;		/* the JoinKeysGroups having them */
	uint32		hash;			/* hash code for the values */
	char		status;			/* status code used by simplehash.h */
} JoinScanGroup;

/*
 * The reservoir that sample_index() draws the join sample into.
 */
typedef struct JoinReservoir
{
	JoinSample *in;				/* the sample whose rows are looked up */
	JoinSample *out;			/* the join sample, at most n rows */
	int			n;
	ReservoirStateData rstate;
	double		samplerows;		/* join rows seen so far */
	double		rowstoskip;		/* -1 means not set yet */
} JoinReservoir;

/* forward references */
typedef struct JoinKeysTable_hash JoinKeysTable_hash;
typedef struct JoinScanTable_hash JoinScanTable_hash;

static bool conds_equate_eclass(EquivalenceClass *ec,
								JoinStatRel *first, JoinStatRel *other,
								JoinStatCond *conds, Node **matches,
								int nconds);
static bool join_stats_order_from(Relation *rels, int nrels,
								  List *joinconds, Index start,
								  JoinStatsOrder *order, Var **missing);
static Oid	find_index_for_conds(Relation rel, Index varno, List *conds,
								 AttrNumber *indexcols);
static void fill_join_stats_lookup(JoinStatsLookup *lookup, Index varno,
								   List *conds, Oid indexoid,
								   AttrNumber *indexcols);
static void add_join_stats_key(JoinStatsLookup *lookup, OpExpr *cond,
							   AttrNumber indexcol);
static uint32 hash_join_values(JoinKeysAttrs *attrs, Datum *values);
static bool join_values_equal(JoinKeysAttrs *attrs, Datum *values0,
							  Datum *values1);

/* Define support routines for the join values hash table */
#define SH_PREFIX				JoinKeysTable
#define SH_ELEMENT_TYPE			JoinKeysGroup
#define SH_KEY_TYPE				Datum *
#define SH_KEY					values
#define SH_HASH_KEY(tab,key)	hash_join_values((tab)->private_data, key)
#define SH_EQUAL(tab,key0,key1) \
	join_values_equal((tab)->private_data, key0, key1)
#define SH_SCOPE				static inline
#define SH_STORE_HASH
#define SH_GET_HASH(tab,ent)	(ent)->hash
#define SH_DEFINE
#define SH_DECLARE
#include "lib/simplehash.h"

/* Define support routines for the scan key values hash table */
#define SH_PREFIX				JoinScanTable
#define SH_ELEMENT_TYPE			JoinScanGroup
#define SH_KEY_TYPE				Datum *
#define SH_KEY					values
#define SH_HASH_KEY(tab,key)	hash_join_values((tab)->private_data, key)
#define SH_EQUAL(tab,key0,key1) \
	join_values_equal((tab)->private_data, key0, key1)
#define SH_SCOPE				static inline
#define SH_STORE_HASH
#define SH_GET_HASH(tab,ent)	(ent)->hash
#define SH_DEFINE
#define SH_DECLARE
#include "lib/simplehash.h"


/*
 * find_index_for_conds
 *		Find the index to look up the rows of the table numbered varno in, by
 *		the conditions conds joining it to tables joined before.
 *
 * A condition can be looked up in the index if its column is a key column
 * of the index, with the condition's operator in that column's operator
 * family, as an index scan key needs the column on the left of the operator,
 * and if the index has a collation, the condition has the same collation,
 * as IndexCollMatchesExprColl() requires in the planner.  The index needs
 * such a condition on its first column.  A partial index would bias the
 * sample, as it has only the rows matching its predicate.
 *
 * An index unique on the columns looked up is chosen first, as it finds at
 * most one row per lookup, then the one with the most conditions looked up,
 * then one whose first column's condition is written first, then one with
 * fewer key columns.  An index unique on further columns does not count as
 * unique, as relation_has_unique_index_for() requires all key columns to be
 * matched.  Which condition is more selective is not known here, so the
 * order written decides between indexes on different columns.  Sets
 * indexcols[i] to the index column of the i-th condition of conds, or 0 if
 * it is not looked up.
 *
 * Returns InvalidOid if there is no such index.  Each index examined is left
 * locked with AccessShareLock, so the caller can use the index without
 * locking it again.
 */
static Oid
find_index_for_conds(Relation rel, Index varno, List *conds,
					 AttrNumber *indexcols)
{
	List	   *indexlist;
	ListCell   *lc;
	Oid			best_idx = InvalidOid;
	int			best_nscankeys = 0;
	bool		best_is_unique = false;
	int			best_nattnums = INT_MAX;
	int			best_first_cond = INT_MAX;
	AttrNumber *cols = palloc_array(AttrNumber, list_length(conds));

	indexlist = RelationGetIndexList(rel);

	foreach(lc, indexlist)
	{
		Oid			indexoid = lfirst_oid(lc);
		Relation	idxrel;
		Form_pg_index idxform;
		int			nscankeys = 0;
		int			first_cond = INT_MAX;
		Bitmapset  *lookup_cols = NULL;
		bool		is_unique;

		idxrel = index_open(indexoid, AccessShareLock);
		idxform = idxrel->rd_index;

		/*
		 * If the index cannot yet be used, ignore it.  See
		 * src/backend/access/heap/README.HOT for discussion.
		 */
		if (idxform->indcheckxmin &&
			!TransactionIdPrecedes(HeapTupleHeaderGetXmin(idxrel->rd_indextuple->t_data),
								   TransactionXmin))
		{
			index_close(idxrel, NoLock);
			continue;
		}

		if (!idxform->indisvalid || !idxform->indisready ||
			!idxform->indislive ||
			!heap_attisnull(idxrel->rd_indextuple, Anum_pg_index_indpred,
							NULL) ||
			(idxrel->rd_indam->amgetbatch == NULL &&
			 idxrel->rd_indam->amgettuple == NULL))
		{
			index_close(idxrel, NoLock);
			continue;
		}

		foreach_node(OpExpr, cond, conds)
		{
			int			i = foreach_current_index(cond);
			Var		   *lookup_var;
			Var		   *outer_var;
			Oid			opno;
			int			col;

			cols[i] = 0;
			join_stats_cond_orient(cond, varno, &lookup_var, &outer_var,
								   &opno);
			if (!OidIsValid(opno))
				continue;

			for (col = 0; col < idxform->indnkeyatts && cols[i] == 0; col++)
			{
				Oid			idxcollation = idxrel->rd_indcollation[col];

				if (idxform->indkey.values[col] == lookup_var->varattno &&
					(idxcollation == InvalidOid ||
					 idxcollation == cond->inputcollid) &&
					op_in_opfamily(opno, idxrel->rd_opfamily[col]))
					cols[i] = col + 1;
			}

			if (cols[i] != 0)
			{
				nscankeys++;
				lookup_cols = bms_add_member(lookup_cols, cols[i]);
			}
			if (cols[i] == 1)
				first_cond = Min(first_cond, i);
		}

		is_unique = idxform->indisunique &&
			bms_num_members(lookup_cols) == idxform->indnkeyatts;
		bms_free(lookup_cols);

		/* the index needs a condition on its first column */
		if (first_cond == INT_MAX)
		{
			index_close(idxrel, NoLock);
			continue;
		}

		if ((is_unique && !best_is_unique) ||
			(is_unique == best_is_unique &&
			 (nscankeys > best_nscankeys ||
			  (nscankeys == best_nscankeys &&
			   (first_cond < best_first_cond ||
				(first_cond == best_first_cond &&
				 idxform->indnkeyatts < best_nattnums))))))
		{
			best_idx = indexoid;
			best_nscankeys = nscankeys;
			best_is_unique = is_unique;
			best_nattnums = idxform->indnkeyatts;
			best_first_cond = first_cond;
			memcpy(indexcols, cols, list_length(conds) * sizeof(AttrNumber));
		}

		index_close(idxrel, NoLock);
	}

	list_free(indexlist);
	pfree(cols);
	return best_idx;
}

/*
 * join_stats_cond_vars
 *		Get the two columns compared by a join statistics condition.
 *
 * The parser wraps a column in a RelabelType when it compares it as a
 * binary-compatible type, such as a varchar column compared as text.  Look
 * through any such relabeling, as the planner does when it examines a
 * variable.
 *
 * Returns false if cond is not an operator with two column operands.
 */
bool
join_stats_cond_vars(Node *cond, Var **lvar, Var **rvar)
{
	OpExpr	   *op;
	Node	   *left;
	Node	   *right;

	if (!IsA(cond, OpExpr))
		return false;
	op = (OpExpr *) cond;
	if (list_length(op->args) != 2)
		return false;

	left = linitial(op->args);
	right = lsecond(op->args);
	while (IsA(left, RelabelType))
		left = (Node *) ((RelabelType *) left)->arg;
	while (IsA(right, RelabelType))
		right = (Node *) ((RelabelType *) right)->arg;
	if (!IsA(left, Var) || !IsA(right, Var))
		return false;

	*lvar = (Var *) left;
	*rvar = (Var *) right;
	return true;
}

/*
 * join_stats_cond_orient
 *		Get the columns of a stored join statistics condition, the one of the
 *		table numbered varno first, and the operator with that column as its
 *		left operand.
 *
 * ANALYZE passes the table it looks rows up in, as an index scan key on its
 * column needs that column on the left.  *opno is set to InvalidOid if the
 * operator would have to be commuted and has no commutator.
 *
 * Returns false if cond does not involve the table numbered varno.
 */
bool
join_stats_cond_orient(OpExpr *cond, Index varno, Var **this_var,
					   Var **other_var, Oid *opno)
{
	Var		   *lvar;
	Var		   *rvar;

	if (!join_stats_cond_vars((Node *) cond, &lvar, &rvar))
		elog(ERROR, "unexpected join statistics condition");
	Assert(lvar->varno != rvar->varno);

	if (lvar->varno == varno)
	{
		*this_var = lvar;
		*other_var = rvar;
		*opno = cond->opno;
	}
	else if (rvar->varno == varno)
	{
		*this_var = rvar;
		*other_var = lvar;
		*opno = get_commutator(cond->opno);
	}
	else
		return false;

	return true;
}

/*
 * join_stats_sampling_order
 *		Find an order in which ANALYZE can sample the join of join statistics:
 *		the first table's rows are sampled, and each later table's rows are
 *		looked up through an index on its column in a condition joining it
 *		to an earlier table, and checked against the other such conditions.
 *
 * relids and joinconds are the stat's tables, by position, and its join
 * conditions.  The order written is kept when it can be sampled.  Otherwise
 * each other table is tried as the first, in the order written, and from a
 * first table the tables are added in the order written too, each as soon
 * as it can be looked up.  Adding a table only brings more conditions to
 * look the others up by, so if any order starts from a table, this finds
 * one.
 *
 * The order is a chain rather than a bushy tree, as index-based sampling
 * "requires at least one base relation as input" at each step (Leis et al.,
 * CIDR 2017, Section 3.3).  Unlike the enumeration there, which samples
 * every connected subset of a query's tables, only the join of all the
 * stat's tables is sampled.
 *
 * XXX When several orders can be sampled, the cost of sampling, and maybe the
 * accuracy of the sample, could differ between them.  How to choose is open,
 * so the order written is preferred.
 *
 * Returns true and fills in *order if there is such an order.  Otherwise
 * returns false and sets *missing to a column that needs a suitable index
 * to let the order written proceed: in the first table found with none when
 * starting from the first table written, its column in the first condition
 * joining it to the tables before.
 *
 * The caller has locked the tables.  find_index_for_conds() leaves every
 * index it examines locked, including those of the orders not taken.
 */
bool
join_stats_sampling_order(List *relids, List *joinconds,
						  JoinStatsOrder *order, Var **missing)
{
	int			nrels = list_length(relids);
	Relation   *rels;
	bool		found = false;
	Index		start;
	int			i;
	ListCell   *lc;

	rels = palloc_array(Relation, nrels);
	foreach(lc, relids)
		rels[foreach_current_index(lc)] = table_open(lfirst_oid(lc), NoLock);

	order->lookups = palloc_array(JoinStatsLookup, nrels - 1);

	*missing = NULL;
	for (start = 1; start <= nrels && !found; start++)
		found = join_stats_order_from(rels, nrels, joinconds, start, order,
									  start == 1 ? missing : NULL);

	/* The tables are connected, so the first table has a condition to fail */
	Assert(found || *missing != NULL);

	for (i = 0; i < nrels; i++)
		table_close(rels[i], NoLock);
	pfree(rels);

	return found;
}

/*
 * join_stats_order_from
 *		Find an order for join_stats_sampling_order() that samples the table
 *		numbered start first.
 *
 * rels are the stat's tables, the one numbered varno at rels[varno - 1].  If
 * missing is not NULL, *missing is set, unless already set, to the column of
 * the first condition looked up in vain.
 */
static bool
join_stats_order_from(Relation *rels, int nrels, List *joinconds, Index start,
					  JoinStatsOrder *order, Var **missing)
{
	Relids		joined = bms_make_singleton(start);

	order->start = start;
	order->nlookups = 0;

	while (order->nlookups < nrels - 1)
	{
		bool		added = false;
		Index		varno;

		for (varno = 1; varno <= nrels && !added; varno++)
		{
			List	   *conds = NIL;
			AttrNumber *indexcols;
			Oid			indexoid;
			ListCell   *lc;

			if (bms_is_member(varno, joined))
				continue;

			/* the conditions joining this table to a joined one */
			foreach(lc, joinconds)
			{
				OpExpr	   *cond = lfirst_node(OpExpr, lc);
				Var		   *lookup_var;
				Var		   *outer_var;
				Oid			opno;

				if (join_stats_cond_orient(cond, varno, &lookup_var,
										   &outer_var, &opno) &&
					bms_is_member(outer_var->varno, joined))
					conds = lappend(conds, cond);
			}
			if (conds == NIL)
				continue;

			indexcols = palloc_array(AttrNumber, list_length(conds));
			indexoid = find_index_for_conds(rels[varno - 1], varno, conds,
											indexcols);
			if (!OidIsValid(indexoid))
			{
				if (missing != NULL && *missing == NULL)
				{
					Var		   *outer_var;
					Oid			opno;

					join_stats_cond_orient(linitial(conds), varno, missing,
										   &outer_var, &opno);
				}
				continue;
			}

			fill_join_stats_lookup(&order->lookups[order->nlookups++],
								   varno, conds, indexoid, indexcols);
			joined = bms_add_member(joined, varno);
			added = true;
		}

		if (!added)
			return false;
	}

	return true;
}

/*
 * fill_join_stats_lookup
 *		Fill in the lookup of the table numbered varno, whose keys are the
 *		conditions conds, through index indexoid.
 *
 * indexcols[i] is the index column of the i-th condition of conds, or 0 if
 * it is not looked up in the index.  The conditions looked up come first, in
 * the order of their index columns, as an index scan needs its scan keys,
 * and the others follow in the order written.
 *
 * XXX When the table has indexes on the columns of different conditions,
 * the one looking up the most is used.  An index on a more selective column
 * would read fewer rows, but which is more selective is not known here.
 * A poor choice costs more than the extra rows read, as each row read is
 * checked against every group of sampled rows looking it up.
 */
static void
fill_join_stats_lookup(JoinStatsLookup *lookup, Index varno, List *conds,
					   Oid indexoid, AttrNumber *indexcols)
{
	int			maxkeys = list_length(conds);
	AttrNumber	maxcol = 0;
	AttrNumber	col;
	int			i;

	lookup->varno = varno;
	lookup->nkeys = 0;
	lookup->nscankeys = 0;
	lookup->attnums = palloc_array(AttrNumber, maxkeys);
	lookup->outer_varnos = palloc_array(Index, maxkeys);
	lookup->outer_attnums = palloc_array(AttrNumber, maxkeys);
	lookup->opnos = palloc_array(Oid, maxkeys);
	lookup->commuted = palloc_array(bool, maxkeys);
	lookup->collids = palloc_array(Oid, maxkeys);
	lookup->indexoid = indexoid;
	lookup->indexcols = palloc_array(AttrNumber, maxkeys);
	lookup->index_opnos = palloc_array(Oid, maxkeys);

	for (i = 0; i < maxkeys; i++)
		maxcol = Max(maxcol, indexcols[i]);

	/* the scan keys, by index column, and then the others */
	for (col = 1; col <= maxcol; col++)
	{
		foreach_node(OpExpr, cond, conds)
		{
			if (indexcols[foreach_current_index(cond)] == col)
				add_join_stats_key(lookup, cond, col);
		}
	}
	lookup->nscankeys = lookup->nkeys;
	foreach_node(OpExpr, cond, conds)
	{
		if (indexcols[foreach_current_index(cond)] == 0)
			add_join_stats_key(lookup, cond, 0);
	}
}

/*
 * add_join_stats_key
 *		Add condition cond as the next key of lookup, looked up on index
 *		column indexcol, or checked on the rows found if indexcol is 0.
 */
static void
add_join_stats_key(JoinStatsLookup *lookup, OpExpr *cond, AttrNumber indexcol)
{
	Var		   *lookup_var;
	Var		   *outer_var;
	Oid			opno;
	int			key = lookup->nkeys++;

	join_stats_cond_orient(cond, lookup->varno, &lookup_var, &outer_var,
						   &opno);
	lookup->attnums[key] = lookup_var->varattno;
	lookup->outer_varnos[key] = outer_var->varno;
	lookup->outer_attnums[key] = outer_var->varattno;
	lookup->opnos[key] = cond->opno;
	lookup->collids[key] = cond->inputcollid;

	/*
	 * The operator is called with the table's column first unless commuted,
	 * so with the operands as written.  An operator that is its own
	 * commutator has the same type on both sides and may be given them either
	 * way.
	 */
	lookup->commuted[key] = (opno != cond->opno);

	if (indexcol != 0)
	{
		lookup->indexcols[key] = indexcol;
		lookup->index_opnos[key] = opno;
	}
}

/*
 * Support functions for the JoinKeysTable and JoinScanTable hash tables,
 * which group join values by their bytes.  attrs is their private data.
 */
static uint32
hash_join_values(JoinKeysAttrs *attrs, Datum *values)
{
	uint32		hash = 0;
	int			key;

	for (key = 0; key < attrs->nkeys; key++)
		hash = hash_combine(hash,
							datum_image_hash(values[key],
											 attrs->cols[key]->typbyval,
											 attrs->cols[key]->typlen));

	return hash;
}

static bool
join_values_equal(JoinKeysAttrs *attrs, Datum *values0, Datum *values1)
{
	int			key;

	for (key = 0; key < attrs->nkeys; key++)
	{
		if (!datum_image_eq(values0[key], values1[key],
							attrs->cols[key]->typbyval,
							attrs->cols[key]->typlen))
			return false;
	}

	return true;
}

/*
 * store_join_row
 *		Store a row of the join sample built by sample_index() as row k of
 *		out.
 *
 * The row is row number row of in, joined to the row of the looked-up table
 * in slot.  The values from in belong to in, so they are not copied, and
 * not freed.  The values from slot are copied, and those already stored in
 * row k are freed first, as the reservoir replaces rows.
 */
static void
store_join_row(JoinSample *out, int k, JoinSampleColumn *cols,
			   JoinSample *in, int row, TupleTableSlot *slot)
{
	int			col;

	for (col = 0; col < in->ncols; col++)
	{
		out->values[col][k] = in->values[col][row];
		out->nulls[col][k] = in->nulls[col][row];
	}

	for (col = in->ncols; col < out->ncols; col++)
	{
		Datum		value;
		bool		isnull;

		if (k < out->numrows && !out->nulls[col][k] && !cols[col].typbyval)
			pfree(DatumGetPointer(out->values[col][k]));

		value = slot_getattr(slot, cols[col].attnum, &isnull);
		if (!isnull && !cols[col].typbyval)
			value = datumCopy(value, false, cols[col].typlen);

		out->values[col][k] = value;
		out->nulls[col][k] = isnull;
	}
}

/*
 * join_row_matches
 *		Does the row in slot meet keys first_key up to end_key of lookup,
 *		compared with the join values values?
 *
 * key_fns are the functions of the keys' operators.  The comparisons may
 * leak, so they run in rowcontext, which is reset first.
 */
static bool
join_row_matches(TupleTableSlot *slot, JoinStatsLookup *lookup,
				 FmgrInfo *key_fns, Datum *values, int first_key,
				 int end_key, MemoryContext rowcontext)
{
	MemoryContext oldcontext;
	bool		matches = true;
	int			key;

	MemoryContextReset(rowcontext);
	oldcontext = MemoryContextSwitchTo(rowcontext);

	for (key = first_key; key < end_key; key++)
	{
		Datum		value;
		bool		isnull;
		Datum		result;

		value = slot_getattr(slot, lookup->attnums[key], &isnull);
		if (isnull)
		{
			matches = false;
			break;
		}

		if (lookup->commuted[key])
			result = FunctionCall2Coll(&key_fns[key], lookup->collids[key],
									   values[key], value);
		else
			result = FunctionCall2Coll(&key_fns[key], lookup->collids[key],
									   value, values[key]);
		if (!DatumGetBool(result))
		{
			matches = false;
			break;
		}
	}

	MemoryContextSwitchTo(oldcontext);

	return matches;
}

/*
 * add_join_pairs
 *		Add the pairs of the row in slot with the rows of res->in numbered in
 *		rows to the reservoir res.
 *
 * The pairs fill the reservoir first.  After that, each pair the sampler
 * selects replaces a random one in the reservoir, and the pairs in between
 * are skipped without being looked at.
 */
static void
add_join_pairs(JoinReservoir *res, List *rows, TupleTableSlot *slot,
			   JoinSampleColumn *cols)
{
	int			nrows = list_length(rows);
	int			j = 0;

	while (j < nrows)
	{
		int			k;

		if (res->out->numrows < res->n)
		{
			store_join_row(res->out, res->out->numrows, cols, res->in,
						   list_nth_int(rows, j), slot);
			res->out->numrows++;
		}
		else
		{
			/*
			 * t in Vitter's paper is the number of records already processed,
			 * here samplerows, all the pairs before the j-th pair of this
			 * row.
			 */
			if (res->rowstoskip < 0)
				res->rowstoskip = reservoir_get_next_S(&res->rstate,
													   res->samplerows,
													   res->n);

			/* Skip the rest of this row's pairs? */
			if (res->rowstoskip >= nrows - j)
			{
				res->rowstoskip -= nrows - j;
				res->samplerows += nrows - j;
				break;
			}

			j += (int) res->rowstoskip;
			res->samplerows += res->rowstoskip;
			res->rowstoskip = -1;

			k = (int) (res->n * sampler_random_fract(&res->rstate.randstate));
			Assert(k >= 0 && k < res->n);
			store_join_row(res->out, k, cols, res->in,
						   list_nth_int(rows, j), slot);
		}

		j++;
		res->samplerows += 1;
	}
}

/*
 * sample_index
 *		Build a random sample of the join result using an index.
 *
 * Given a sample S of a table, or of the join of the tables joined so far,
 * and an index I on another table, this produces a sample of the join of S
 * with the other table, as Algorithm 1 from Leis et al., CIDR 2017, Section
 * 3.1 does: if the join has N rows and the caller asks for at most n, it is
 * a random sample of min(N, n) of them, drawn without replacement.  lookup
 * is the other table and the conditions joining it to S, its keys, whose
 * values in S are in its columns keycols[].  The rows are looked up in I by
 * its scan keys and checked against the other keys.
 *
 * Many rows of S may have the same join values, and they all join the same
 * rows of the other table.  So rather than probing I once per row of S, we
 * group the rows of S by join values, and the groups by the values of the
 * scan keys, and probe I once per scan key values, reading each matching row
 * only once.  Each row is checked against the other keys once per group.
 * Rows with a NULL join value join nothing and are skipped.
 *
 * The rows are grouped by the bytes of their join values (datum_image_eq),
 * not by equality operators, so grouping can never disagree with the
 * operators.  Values that are equal but stored differently, such as numeric
 * 1.0 and 1.00, form separate groups, which costs extra work but does not
 * change the sample.
 *
 * The join is sampled in one pass with reservoir sampling, as
 * acquire_sample_rows() samples a table.  A row read from the other table
 * pairs with every row of S in each group it matches, and a skip drawn from
 * Vitter's Algorithm Z passes over all those pairs in one step.  So the work
 * grows with the rows read from the other table and the groups they are
 * checked against, not with the size of the join.
 *
 * Returns the sample, with the first ncols of the columns cols, those of S
 * followed by the other table's, or NULL if no row of S joins.  Its
 * totalrows scales the join rows the rows of S make up to the join S is
 * drawn from, as acquire_sample_rows() scales up a table's sampled rows.
 */
static JoinSample *
sample_index(JoinSample *in, JoinSampleColumn *cols, int ncols, int *keycols,
			 JoinStatsLookup *lookup,
			 Relation heap_rel, Relation idx_rel, int n)
{
	IndexScanDesc iscan;
	ScanKeyData *skeys;
	FmgrInfo   *key_fns;
	TupleTableSlot *slot;
	MemoryContext rowcontext;
	int			key;
	int			i;

	/* the rows of S grouped by join values, and those by the scan keys' */
	JoinKeysAttrs keyattrs;
	JoinKeysAttrs scanattrs;
	JoinKeysTable_hash *keygroups;
	JoinKeysTable_iterator keyiter;
	JoinKeysGroup *keygroup;
	JoinScanTable_hash *groups;
	JoinScanTable_iterator iter;
	JoinScanGroup *group;
	Datum	   *values;

	JoinReservoir res;

	keyattrs.nkeys = lookup->nkeys;
	keyattrs.cols = palloc_array(JoinSampleColumn *, lookup->nkeys);
	key_fns = palloc_array(FmgrInfo, lookup->nkeys);
	for (key = 0; key < lookup->nkeys; key++)
	{
		Assert(keycols[key] < in->ncols);
		keyattrs.cols[key] = &cols[keycols[key]];
		fmgr_info(get_opcode(lookup->opnos[key]), &key_fns[key]);
	}
	scanattrs.nkeys = lookup->nscankeys;
	scanattrs.cols = keyattrs.cols;

	keygroups = JoinKeysTable_create(CurrentMemoryContext, in->numrows,
									 &keyattrs);

	values = palloc_array(Datum, lookup->nkeys);
	for (i = 0; i < in->numrows; i++)
	{
		bool		isnull = false;
		bool		found;

		for (key = 0; key < lookup->nkeys && !isnull; key++)
		{
			values[key] = in->values[keycols[key]][i];
			isnull = in->nulls[keycols[key]][i];
		}
		if (isnull)
			continue;

		keygroup = JoinKeysTable_insert(keygroups, values, &found);
		if (!found)
		{
			/*
			 * Detoast once here rather than in every comparison, as
			 * ExecIndexEvalRuntimeKeys() does.  The bytes, and so the group,
			 * stay the same.
			 */
			keygroup->values = palloc_array(Datum, lookup->nkeys);
			for (key = 0; key < lookup->nkeys; key++)
			{
				if (keyattrs.cols[key]->typlen == -1)
					keygroup->values[key] =
						PointerGetDatum(PG_DETOAST_DATUM(values[key]));
				else
					keygroup->values[key] = values[key];
			}
			keygroup->rows = NIL;
		}
		keygroup->rows = lappend_int(keygroup->rows, i);
	}
	pfree(values);

	/* Done if every row has a NULL join value */
	if (keygroups->members == 0)
		return NULL;

	/*
	 * Groups that differ only in the keys not looked up join rows with the
	 * same values of the scan keys, so group them by those values.  No more
	 * groups are added, so they no longer move in their table.
	 */
	groups = JoinScanTable_create(CurrentMemoryContext, keygroups->members,
								  &scanattrs);
	JoinKeysTable_start_iterate(keygroups, &keyiter);
	while ((keygroup = JoinKeysTable_iterate(keygroups, &keyiter)) != NULL)
	{
		bool		found;

		group = JoinScanTable_insert(groups, keygroup->values, &found);
		if (!found)
			group->keygroups = NIL;
		group->keygroups = lappend(group->keygroups, keygroup);
	}

	/*
	 * Each scan key compares its index column with a sampled join value by
	 * the join condition's operator, as ExecIndexBuildScanKeys() builds a
	 * scan key from an index qual.  Only their arguments change per group.
	 */
	skeys = palloc_array(ScanKeyData, lookup->nscankeys);
	for (key = 0; key < lookup->nscankeys; key++)
	{
		AttrNumber	indexcol = lookup->indexcols[key];
		int			strategy;
		Oid			lefttype;
		Oid			righttype;

		get_op_opfamily_properties(lookup->index_opnos[key],
								   idx_rel->rd_opfamily[indexcol - 1], false,
								   &strategy, &lefttype, &righttype);
		ScanKeyEntryInitialize(&skeys[key], 0, indexcol, strategy, righttype,
							   lookup->collids[key],
							   get_opcode(lookup->index_opnos[key]),
							   (Datum) 0);
	}

	/* ANALYZE runs with an active snapshot, which the index scan uses */
	Assert(ActiveSnapshotSet());

	slot = MakeSingleTupleTableSlot(RelationGetDescr(heap_rel),
									&TTSOpsBufferHeapTuple);
	iscan = index_beginscan(heap_rel, idx_rel, false, GetActiveSnapshot(),
							NULL, lookup->nscankeys, 0, 0);

	rowcontext = AllocSetContextCreate(CurrentMemoryContext,
									   "join sample row",
									   ALLOCSET_SMALL_SIZES);

	/* The reservoir: at most n join rows */
	res.in = in;
	res.out = palloc_object(JoinSample);
	res.out->numrows = 0;
	res.out->ncols = ncols;
	res.out->values = palloc_array(Datum *, ncols);
	res.out->nulls = palloc_array(bool *, ncols);
	for (i = 0; i < ncols; i++)
	{
		res.out->values[i] = palloc_array(Datum, n);
		res.out->nulls[i] = palloc_array(bool, n);
	}

	res.n = n;
	reservoir_init_selection_state(&res.rstate, n);
	res.samplerows = 0;
	res.rowstoskip = -1;

	JoinScanTable_start_iterate(groups, &iter);
	while ((group = JoinScanTable_iterate(groups, &iter)) != NULL)
	{
		ListCell   *lc;

		/* I.lookup(t), for every row t of the groups */
		for (key = 0; key < lookup->nscankeys; key++)
			skeys[key].sk_argument = group->values[key];
		index_rescan(iscan, skeys, lookup->nscankeys, NULL, 0);

		while (table_index_getnext_slot(iscan, ForwardScanDirection, slot))
		{
			vacuum_delay_point(true);

			/* a lossy index, such as hash, returns rows to recheck */
			if (iscan->xs_recheck &&
				!join_row_matches(slot, lookup, key_fns, group->values, 0,
								  lookup->nscankeys, rowcontext))
				continue;

			foreach(lc, group->keygroups)
			{
				keygroup = (JoinKeysGroup *) lfirst(lc);

				if (join_row_matches(slot, lookup, key_fns, keygroup->values,
									 lookup->nscankeys, lookup->nkeys,
									 rowcontext))
					add_join_pairs(&res, keygroup->rows, slot, cols);
			}
		}

		foreach(lc, group->keygroups)
			list_free(((JoinKeysGroup *) lfirst(lc))->rows);
		list_free(group->keygroups);
	}

	JoinScanTable_destroy(groups);
	JoinKeysTable_destroy(keygroups);
	MemoryContextDelete(rowcontext);
	index_endscan(iscan);
	ExecDropSingleTupleTableSlot(slot);

	if (res.out->numrows == 0)
		return NULL;

	res.out->totalrows = in->totalrows * res.samplerows / in->numrows;
	return res.out;
}

/*
 * add_join_sample_column
 *		Add column attnum of the table numbered varno to the columns cols of
 *		the join samples, unless there, and return its position.
 */
static int
add_join_sample_column(JoinSampleColumn *cols, int *ncols, Relation *rels,
					   Index varno, AttrNumber attnum)
{
	Form_pg_attribute attr;
	int			col;

	for (col = 0; col < *ncols; col++)
	{
		if (cols[col].varno == varno && cols[col].attnum == attnum)
			return col;
	}

	attr = TupleDescAttr(RelationGetDescr(rels[varno - 1]), attnum - 1);
	cols[col].varno = varno;
	cols[col].attnum = attnum;
	cols[col].typlen = attr->attlen;
	cols[col].typbyval = attr->attbyval;
	(*ncols)++;

	return col;
}

/*
 * statext_join_mcv_build
 *		Build join MCV statistics using index-based join sampling.
 *
 * Samples the join of the sample rows of sampled_rel, the table order starts
 * from, with the other tables, looking their rows up one table per step as
 * order says, and builds an MCV list from the sample of the last step.
 *
 * relids and exprs are the stat's tables, by position, and its columns, and
 * order is as join_stats_sampling_order() found it.  rows are the numrows
 * rows sampled from sampled_rel, and totalrows the estimated number of its
 * rows.
 *
 * The samples carry the stat's columns of the tables joined so far, and the
 * columns later steps look tables up by.  Each step's sample is drawn from
 * the previous one, so it is not exactly a sample of its join: a row of the
 * previous sample stands for the rows of the previous join, which may have
 * different numbers of matches.  Each step's estimate of the size of its
 * join is unbiased, as each scales its join rows by the share of the
 * previous join the previous sample is.
 *
 * Returns NULL if no MCV list is built, as when the join is empty.
 */
MCVList *
statext_join_mcv_build(Relation sampled_rel,
					   List *relids, List *exprs,
					   JoinStatsOrder *order,
					   int stattarget,
					   int numrows, HeapTuple *rows,
					   double totalrows,
					   VacAttrStats ***result_stats)
{
	int			nrels = list_length(relids);
	int			nexprs = list_length(exprs);
	TupleDesc	sampled_desc = RelationGetDescr(sampled_rel);
	Relation   *rels;
	JoinSampleColumn *cols;
	int			ncols = 0;
	int			maxcols = nexprs;
	int		   *stepcols;
	int		   *statcols;
	int		  **keycols;
	JoinSample *sample;
	StatsBuildData *data;
	MCVList    *mcv;
	int			step;
	int			key;
	int			col;
	int			i;

	/* the caller locked the tables, and the indexes */
	rels = palloc_array(Relation, nrels);
	rels[order->start - 1] = sampled_rel;
	for (step = 0; step < order->nlookups; step++)
	{
		Index		varno = order->lookups[step].varno;

		rels[varno - 1] = table_open(list_nth_oid(relids, varno - 1),
									 NoLock);
		maxcols += order->lookups[step].nkeys;
	}

	/*
	 * The columns, those of the table joined at each step, step 0 the sampled
	 * table, after those of the tables joined before.  stepcols[step] is the
	 * number of columns of the tables joined by then.
	 */
	cols = palloc_array(JoinSampleColumn, maxcols);
	stepcols = palloc_array(int, order->nlookups + 1);
	statcols = palloc_array(int, nexprs);
	keycols = palloc_array(int *, order->nlookups);
	for (step = 0; step <= order->nlookups; step++)
	{
		Index		varno;
		int			later;

		varno = (step == 0) ? order->start : order->lookups[step - 1].varno;

		foreach_node(Var, var, exprs)
		{
			if (var->varno == varno)
				statcols[foreach_current_index(var)] =
					add_join_sample_column(cols, &ncols, rels, varno,
										   var->varattno);
		}

		for (later = step; later < order->nlookups; later++)
		{
			JoinStatsLookup *lookup = &order->lookups[later];

			for (key = 0; key < lookup->nkeys; key++)
			{
				if (lookup->outer_varnos[key] == varno)
					add_join_sample_column(cols, &ncols, rels, varno,
										   lookup->outer_attnums[key]);
			}
		}

		stepcols[step] = ncols;
	}

	for (step = 0; step < order->nlookups; step++)
	{
		JoinStatsLookup *lookup = &order->lookups[step];

		/* the columns are there, so they are found, not added */
		keycols[step] = palloc_array(int, lookup->nkeys);
		for (key = 0; key < lookup->nkeys; key++)
		{
			keycols[step][key] =
				add_join_sample_column(cols, &ncols, rels,
									   lookup->outer_varnos[key],
									   lookup->outer_attnums[key]);
		}
	}

	/*
	 * The sample of step 0, the sampled rows.  The values point into the
	 * rows, which outlive the build.
	 */
	sample = palloc_object(JoinSample);
	sample->numrows = numrows;
	sample->ncols = stepcols[0];
	sample->values = palloc_array(Datum *, sample->ncols);
	sample->nulls = palloc_array(bool *, sample->ncols);
	sample->totalrows = totalrows;
	for (col = 0; col < sample->ncols; col++)
	{
		int			row;

		sample->values[col] = palloc_array(Datum, numrows);
		sample->nulls[col] = palloc_array(bool, numrows);
		for (row = 0; row < numrows; row++)
			sample->values[col][row] = heap_getattr(rows[row],
													cols[col].attnum,
													sampled_desc,
													&sample->nulls[col][row]);
	}

	/*
	 * Each step but the last keeps as many rows as step 0 samples, so that
	 * steps losing rows to unmatched join values still leave the last step
	 * enough input.
	 *
	 * XXX ANALYZE samples 300 rows per unit of statistics target for
	 * single-table statistics, and the last step keeps 100.  Whether the join
	 * sample should match is open.
	 */
	for (step = 0; step < order->nlookups && sample != NULL; step++)
	{
		JoinStatsLookup *lookup = &order->lookups[step];
		Relation	idx_rel = index_open(lookup->indexoid, NoLock);

		sample = sample_index(sample, cols, stepcols[step + 1],
							  keycols[step], lookup,
							  rels[lookup->varno - 1], idx_rel,
							  (step + 1 < order->nlookups) ?
							  stattarget * 300 : stattarget * 100);
		index_close(idx_rel, NoLock);
	}

	if (sample == NULL)
	{
		for (step = 0; step < order->nlookups; step++)
			table_close(rels[order->lookups[step].varno - 1], NoLock);
		return NULL;
	}

	/*
	 * The stat's columns of the last sample.  The columns come from several
	 * tables, so their attnums can collide.  Number them by their position
	 * instead.
	 *
	 * statext_mcv_build() and statext_mcv_serialize() need an array of
	 * pointers to VacAttrStats records, but only a few fields within those
	 * records have to be filled out.
	 */
	data = palloc_object(StatsBuildData);
	data->nattnums = nexprs;
	data->numrows = sample->numrows;
	data->attnums = palloc_array(AttrNumber, nexprs);
	data->stats = palloc0_array(VacAttrStats *, nexprs);
	data->values = palloc_array(Datum *, nexprs);
	data->nulls = palloc_array(bool *, nexprs);
	foreach_node(Var, var, exprs)
	{
		Form_pg_attribute attr;
		HeapTuple	typtuple;

		i = foreach_current_index(var);
		data->attnums[i] = i + 1;
		data->values[i] = sample->values[statcols[i]];
		data->nulls[i] = sample->nulls[statcols[i]];

		attr = TupleDescAttr(RelationGetDescr(rels[var->varno - 1]),
							 var->varattno - 1);
		typtuple = SearchSysCacheCopy1(TYPEOID,
									   ObjectIdGetDatum(attr->atttypid));
		if (!HeapTupleIsValid(typtuple))
			elog(ERROR, "cache lookup failed for type %u", attr->atttypid);

		data->stats[i] = palloc0_object(VacAttrStats);
		data->stats[i]->attrtype = (Form_pg_type) GETSTRUCT(typtuple);
		data->stats[i]->attrtypid = attr->atttypid;
		data->stats[i]->attrcollid = attr->attcollation;
	}

	for (step = 0; step < order->nlookups; step++)
		table_close(rels[order->lookups[step].varno - 1], NoLock);

	/* the size of the join, of which the last sample is drawn */
	mcv = statext_mcv_build(data, sample->totalrows, stattarget);

	*result_stats = data->stats;
	return mcv;
}

/*
 * join_mcv_base_selectivity -
 *	  Sum of the base frequencies of the matching MCV items.
 *
 * The base frequency of an item is the share of the join that would hold
 * its values if its columns were unrelated to the join: the product, over
 * the dimensions, of the standard estimate of "column = value" on the
 * column's table.  The single-table code reads base_frequency from the MCV
 * list, the product of the per-column frequencies in the same sample.  Here
 * the sample is the join, while the shares the standard estimate assumes are
 * those in the tables.
 *
 * rels are the nrels relations of the stat, as the query joins them, and
 * matched[] marks the items that match the filters.
 */
static Selectivity
join_mcv_base_selectivity(PlannerInfo *root,
						  StatisticExtInfo *stat,
						  JoinStatRel *rels,
						  int nrels,
						  MCVList *mcvlist,
						  bool *matched)
{
	Selectivity basesel = 0.0;
	VariableStatData *vardatas;
	VarEqConstState **eqstates;
	Selectivity *nullsels;
	int			nmatched = 0;
	ListCell   *lc;
	int			dim;
	int			i;

	vardatas = palloc_array(VariableStatData, mcvlist->ndimensions);
	eqstates = palloc_array(VarEqConstState *, mcvlist->ndimensions);
	nullsels = palloc_array(Selectivity, mcvlist->ndimensions);

	for (i = 0; i < mcvlist->nitems; i++)
	{
		if (matched[i])
			nmatched++;
	}

	/* The dimensions of the MCV list are the stat's columns, in order */
	dim = 0;
	foreach(lc, stat->exprs)
	{
		Var		   *var;
		TypeCacheEntry *typentry;

		/* join statistics have no expressions */
		if (!bms_is_member(foreach_current_index(lc), stat->columns))
			continue;

		/* the stat's columns carry its varnos, and rels are in varno order */
		var = copyObject(lfirst_node(Var, lc));
		Assert(var->varno >= 1 && var->varno <= nrels &&
			   rels[var->varno - 1].stat_varno == var->varno);
		ChangeVarNodes((Node *) var, var->varno,
					   rels[var->varno - 1].rel->relid, 0);

		examine_variable(root, (Node *) var, 0, &vardatas[dim]);

		/* the MCV list is built with the type's btree opclass, which has = */
		typentry = lookup_type_cache(mcvlist->types[dim], TYPECACHE_EQ_OPR);
		Assert(OidIsValid(typentry->eq_opr));

		eqstates[dim] = var_eq_const_init(&vardatas[dim], typentry->eq_opr,
										  var->varcollid, true, false,
										  nmatched);
		nullsels[dim] = nulltestsel(root, IS_NULL, (Node *) var, 0,
									JOIN_INNER, NULL);

		dim++;
	}
	Assert(dim == mcvlist->ndimensions);

	for (i = 0; i < mcvlist->nitems; i++)
	{
		MCVItem    *item = &mcvlist->items[i];
		Selectivity itemsel = 1.0;

		if (!matched[i])
			continue;

		for (dim = 0; dim < mcvlist->ndimensions; dim++)
		{
			if (item->isnull[dim])
				itemsel *= nullsels[dim];
			else
				itemsel *= var_eq_const_lookup(eqstates[dim],
											   item->values[dim]);
		}

		basesel += itemsel;
	}

	for (dim = 0; dim < mcvlist->ndimensions; dim++)
	{
		var_eq_const_free(eqstates[dim]);
		ReleaseVariableStats(vardatas[dim]);
	}
	pfree(vardatas);
	pfree(eqstates);
	pfree(nullsels);

	return basesel;
}

/*
 * join_mcv_clauselist_selectivity -
 *	  Estimate the share of the join that satisfies the filters.
 *
 * Returns the sum of the frequencies of the items of the stat's MCV list that
 * match every filter in filters, a List of JoinMCVFilter.  An item's
 * frequency is a fraction of the sampled join, not of a table's rows.
 * Dimensions no filter covers are left unconstrained, so with statistics on
 * (category, color) a filter on color alone matches every item storing that
 * color.
 *
 * rels are the nrels relations of the stat, as the query joins them.
 * *basesel and *totalsel are set as mcv_clauselist_selectivity() sets them
 * for the single-table code, for mcv_combine_selectivities().
 */
static Selectivity
join_mcv_clauselist_selectivity(PlannerInfo *root,
								StatisticExtInfo *stat,
								JoinStatRel *rels,
								int nrels,
								List *filters,
								Selectivity *basesel,
								Selectivity *totalsel)
{
	MCVList    *mcvlist;
	Selectivity sel = 0.0;
	List	   *clauses = NIL;
	bool	   *matched;
	int			i;

	mcvlist = statext_mcv_load(stat->statOid, stat->inherit);

	*totalsel = 0.0;
	for (i = 0; i < mcvlist->nitems; i++)
		*totalsel += mcvlist->items[i].frequency;

	/* the filters carry the stat's varnos, as the MCV list's columns do */
	foreach_ptr(JoinMCVFilter, filter, filters)
		clauses = lappend(clauses, filter->stat_clause);

	matched = mcv_get_match_bitmap(root, clauses, stat->exprs, mcvlist, false);

	for (i = 0; i < mcvlist->nitems; i++)
		if (matched[i])
			sel += mcvlist->items[i].frequency;

	*basesel = join_mcv_base_selectivity(root, stat, rels, nrels, mcvlist,
										 matched);

	return sel;
}

/*
 * filter_rows_selectable -
 *	  Could the user read the rows that a filter's join MCV values come from?
 *
 * Those values come from the rows of the relations that join, so the user
 * must be able to read every relation's join keys and filter_attnums, the
 * plain attnums of the filtered columns of filter_rel, with no RLS or
 * security barrier quals on any of the relations.  This is the join
 * counterpart of the all_rows_selectable() check in
 * statext_is_compatible_clause().
 */
static bool
filter_rows_selectable(PlannerInfo *root, JoinStatRel *rels, int nrels,
					   JoinStatRel *filter_rel, Bitmapset *filter_attnums)
{
	int			i;

	for (i = 0; i < nrels; i++)
	{
		Bitmapset  *attnums;
		bool		selectable;

		attnums = bms_copy(rels[i].joinkeys);
		if (&rels[i] == filter_rel)
			attnums = bms_join(attnums,
							   bms_offset_members(bms_copy(filter_attnums),
												  0 - FirstLowInvalidHeapAttributeNumber));

		selectable = all_rows_selectable(root, rels[i].rel->relid, attnums);
		bms_free(attnums);
		if (!selectable)
			return false;
	}

	return true;
}

/*
 * stat_covers_column -
 *	  Is column attnum of the stat's relation stat_varno a column of the stat?
 */
static bool
stat_covers_column(StatisticExtInfo *stat, Index stat_varno, AttrNumber attnum)
{
	ListCell   *lc;

	foreach(lc, stat->exprs)
	{
		Var		   *var = (Var *) lfirst(lc);

		/* join statistics have no expressions */
		if (!bms_is_member(foreach_current_index(lc), stat->columns))
			continue;

		if (var->varno == stat_varno && var->varattno == attnum)
			return true;
	}

	return false;
}

/*
 * match_filters_for_rel -
 *	  Find the filters on one relation of the join that the stat can estimate.
 *
 * Appends to *filters a JoinMCVFilter for each restriction clause of
 * statrel, one of the nrels relations in rels, that is on columns of the stat
 * and that the single-table MCV code could estimate.  Estimation calls the
 * clause's operator on the stored values, so a leaky operator is used only if
 * the user could read the rows those values come from.
 */
static void
match_filters_for_rel(PlannerInfo *root,
					  StatisticExtInfo *stat,
					  JoinStatRel *rels,
					  int nrels,
					  JoinStatRel *statrel,
					  List **filters)
{
	RelOptInfo *rel = statrel->rel;
	Index		stat_varno = statrel->stat_varno;
	ListCell   *lc;

	foreach(lc, rel->baserestrictinfo)
	{
		RestrictInfo *ri = lfirst_node(RestrictInfo, lc);
		JoinMCVFilter *filter;
		Bitmapset  *attnums = NULL;
		List	   *exprs = NIL;
		bool		leakproof = true;
		bool		covered = true;
		int			attnum = -1;

		if (!statext_is_compatible_clause_internal(root, (Node *) ri->clause,
												   rel->relid, &attnums,
												   &exprs, &leakproof))
			continue;

		/* join statistics have no expressions */
		if (exprs != NIL || bms_is_empty(attnums))
			continue;

		while ((attnum = bms_next_member(attnums, attnum)) >= 0)
		{
			if (!stat_covers_column(stat, stat_varno, attnum))
			{
				covered = false;
				break;
			}
		}
		if (!covered)
			continue;

		/* Skip a leaky operator unless the user could read the rows anyway */
		if (!leakproof &&
			!filter_rows_selectable(root, rels, nrels, statrel, attnums))
			continue;

		filter = palloc_object(JoinMCVFilter);
		filter->rinfo = ri;
		filter->rel = rel;

		/* the stat's columns carry its varnos, not the query's */
		filter->stat_clause = copyObject(ri->clause);
		ChangeVarNodes((Node *) filter->stat_clause, rel->relid,
					   stat_varno, 0);

		*filters = lappend(*filters, filter);
	}
}

/*
 * clause_is_join_condition -
 *	  Does a clause of the query equate the columns of a stat's condition?
 *
 * The clause must be "Var op Var" between first_relids and other_relids on
 * the condition's columns, with the condition's operator or its commutator,
 * and a collation that agrees with the condition's on equality.
 * Nulling bits on the Vars are ignored, as for a foreign key column in
 * match_foreign_keys_to_quals().
 */
static bool
clause_is_join_condition(Expr *clause,
						 Relids first_relids, Relids other_relids,
						 JoinStatCond *cond)
{
	Var		   *lvar;
	Var		   *rvar;
	Oid			clause_opno;

	if (!join_stats_cond_vars((Node *) clause, &lvar, &rvar))
		return false;
	clause_opno = ((OpExpr *) clause)->opno;

	/* Orient the clause as (first, other) */
	if (bms_is_member(lvar->varno, other_relids))
	{
		Var		   *tmp = lvar;

		lvar = rvar;
		rvar = tmp;
		clause_opno = get_commutator(clause_opno);
	}

	return bms_is_member(lvar->varno, first_relids) &&
		bms_is_member(rvar->varno, other_relids) &&
		lvar->varattno == cond->first_key &&
		rvar->varattno == cond->other_key &&
		clause_opno == cond->opno &&
		collations_agree_on_equality(((OpExpr *) clause)->inputcollid,
									 cond->collid);
}

/*
 * ec_has_join_condition -
 *	  Does an EquivalenceClass equate the two columns of a stat's condition?
 *
 * Both columns must be members of the class, as plain Vars matched by varno
 * and attno (nulling bits are ignored), and the class's operator families
 * must be those of the condition's operator, as
 * match_eclasses_to_foreign_key_col() matches a foreign key column.
 */
static bool
ec_has_join_condition(EquivalenceClass *ec,
					  RelOptInfo *first_rel, RelOptInfo *other_rel,
					  JoinStatCond *cond)
{
	EquivalenceMemberIterator it;
	EquivalenceMember *em;
	Relids		join_relids;
	bool		first_found = false;
	bool		other_found = false;

	/*
	 * A class with a constant generates restrictions instead of join clauses,
	 * as generate_join_implied_equalities() skips it.
	 */
	if (ec->ec_has_const)
		return false;

	if (!collations_agree_on_equality(ec->ec_collation, cond->collid))
		return false;

	join_relids = bms_union(first_rel->relids, other_rel->relids);
	setup_eclass_member_iterator(&it, ec, join_relids);
	while ((em = eclass_member_iterator_next(&it)) != NULL)
	{
		Var		   *var = (Var *) em->em_expr;

		while (var && IsA(var, RelabelType))
			var = (Var *) ((RelabelType *) var)->arg;
		if (!(var && IsA(var, Var)))
			continue;

		if (bms_is_member(var->varno, first_rel->relids) &&
			var->varattno == cond->first_key)
			first_found = true;
		else if (bms_is_member(var->varno, other_rel->relids) &&
				 var->varattno == cond->other_key)
			other_found = true;
	}
	bms_free(join_relids);

	if (!first_found || !other_found)
		return false;

	return equal(get_mergejoin_opfamilies(cond->opno), ec->ec_opfamilies);
}

/*
 * find_join_condition -
 *	  Find the clause, or the EquivalenceClass of a clause, among clauses
 *	  that enforces a stat's join condition between first_rel and other_rel.
 *
 * A clause enforces the condition if it is the condition itself, or comes
 * from an EquivalenceClass equating the two columns.  For a join the planner
 * generates one clause per class, between whichever two members it picks, so
 * the class rather than the clause shows the condition holds.
 *
 * Returns the clause's RestrictInfo or the class, or NULL if there is none.
 */
static Node *
find_join_condition(List *clauses,
					RelOptInfo *first_rel, RelOptInfo *other_rel,
					JoinStatCond *cond)
{
	ListCell   *lc;

	foreach(lc, clauses)
	{
		RestrictInfo *rinfo;
		EquivalenceClass *ec;

		if (!IsA(lfirst(lc), RestrictInfo))
			continue;
		rinfo = (RestrictInfo *) lfirst(lc);

		/*
		 * A generated clause records its class in parent_ec.  A source clause
		 * of a class, reused as it is, has the class as both left_ec and
		 * right_ec, and may still point at a class merged into another since.
		 * A clause of a class is decided by the class, which may equate more
		 * than the clause shows.
		 */
		ec = rinfo->parent_ec;
		if (ec == NULL && rinfo->left_ec != NULL &&
			rinfo->left_ec == rinfo->right_ec)
			ec = rinfo->left_ec;
		if (ec != NULL)
		{
			while (ec->ec_merged)
				ec = ec->ec_merged;
			if (ec_has_join_condition(ec, first_rel, other_rel, cond))
				return (Node *) ec;
		}
		else if (clause_is_join_condition(rinfo->clause,
										  first_rel->relids,
										  other_rel->relids, cond))
			return (Node *) rinfo;
	}

	return NULL;
}

/*
 * stat_join_conditions -
 *	  Can a stat describe the join of its nrels relations rels, as the query
 *	  joins them?
 *
 * The query must join each pair of the relations on the stat's conditions
 * between them and on no other, so a pair the stat does not join directly
 * must have no join clause.  Each condition is a clause of the query, as for
 * an outer join, or an equality of an EquivalenceClass, which may be implied
 * by others.  Conditions on the same column of one relation are equalities
 * of one class, as in the query, which generates one join clause for the
 * class and restricts the other relation to rows where its columns are
 * equal.
 *
 * XXX A class equating columns of three of the relations generates a join
 * clause between each pair of them.  A stat with conditions between two of
 * the pairs implies the third, but is not used, as that pair has a join
 * clause and no condition.
 *
 * Sets *conds to the stat's *nconds conditions.
 */
static bool
stat_join_conditions(PlannerInfo *root,
					 StatisticExtInfo *stat,
					 JoinStatRel *rels,
					 int nrels,
					 JoinStatCond **conds,
					 int *nconds)
{
	Node	  **matches;
	Index		first_varno;
	Index		other_varno;
	ListCell   *lc;

	*nconds = list_length(stat->joinconds);
	*conds = palloc_array(JoinStatCond, *nconds);
	matches = palloc_array(Node *, *nconds);

	foreach(lc, stat->joinconds)
	{
		OpExpr	   *stat_cond = lfirst_node(OpExpr, lc);
		JoinStatCond *cond = &(*conds)[foreach_current_index(lc)];
		Var		   *lvar;
		Var		   *rvar;
		Var		   *first_var;
		Var		   *other_var;
		RelOptInfo *first_rel;
		RelOptInfo *other_rel;
		Node	   *match;
		int			i;

		/* the operator for the (first, other) order */
		if (!join_stats_cond_vars((Node *) stat_cond, &lvar, &rvar) ||
			!join_stats_cond_orient(stat_cond, Min(lvar->varno, rvar->varno),
									&first_var, &other_var, &cond->opno))
			elog(ERROR, "unexpected join statistics condition");
		if (!OidIsValid(cond->opno))
			return false;

		cond->first_varno = first_var->varno;
		cond->other_varno = other_var->varno;
		cond->first_key = first_var->varattno;
		cond->other_key = other_var->varattno;
		cond->collid = stat_cond->inputcollid;

		first_rel = rels[cond->first_varno - 1].rel;
		other_rel = rels[cond->other_varno - 1].rel;
		match = find_join_condition(first_rel->joininfo, first_rel,
									other_rel, cond);
		i = -1;
		while (match == NULL &&
			   (i = bms_next_member(first_rel->eclass_indexes, i)) >= 0)
		{
			EquivalenceClass *ec = list_nth_node(EquivalenceClass,
												 root->eq_classes, i);

			if (ec_has_join_condition(ec, first_rel, other_rel, cond))
				match = (Node *) ec;
		}

		if (match == NULL)
			return false;
		matches[foreach_current_index(lc)] = match;
	}

	for (first_varno = 1; first_varno <= nrels; first_varno++)
	{
		for (other_varno = first_varno + 1; other_varno <= nrels;
			 other_varno++)
		{
			RelOptInfo *first_rel = rels[first_varno - 1].rel;
			RelOptInfo *other_rel = rels[other_varno - 1].rel;
			List	   *matched = NIL;
			int			i;

			for (i = 0; i < *nconds; i++)
			{
				if ((*conds)[i].first_varno == first_varno &&
					(*conds)[i].other_varno == other_varno)
					matched = list_append_unique_ptr(matched, matches[i]);
			}

			/* the conditions are all the join clauses of the two relations */
			if (list_length(matched) !=
				count_relevant_joinclauses(root, first_rel, other_rel))
				return false;

			/* and equate all that their classes equate on the two relations */
			foreach_ptr(Node, match, matched)
			{
				if (IsA(match, EquivalenceClass) &&
					!conds_equate_eclass((EquivalenceClass *) match,
										 &rels[first_varno - 1],
										 &rels[other_varno - 1],
										 *conds, matches, *nconds))
					return false;
			}
			list_free(matched);
		}
	}

	return true;
}

/*
 * conds_equate_eclass -
 *	  Do the conditions of a stat between first and other matched to an
 *	  EquivalenceClass equate all that the class equates on the two?
 *
 * matches[i] is what conds[i] matched.  The class equates all its members,
 * so a class with another column of the two relations, or an expression on
 * them, joins them on a further condition or restricts one of them, which
 * the stat's join does not.  The conditions must connect all the columns, as
 * a chain of equalities does.
 */
static bool
conds_equate_eclass(EquivalenceClass *ec,
					JoinStatRel *first, JoinStatRel *other,
					JoinStatCond *conds, Node **matches, int nconds)
{
	RelOptInfo *first_rel = first->rel;
	RelOptInfo *other_rel = other->rel;
	EquivalenceMemberIterator it;
	EquivalenceMember *em;
	Relids		join_relids;
	Bitmapset  *first_cols = NULL;
	Bitmapset  *other_cols = NULL;
	Bitmapset  *first_reached = NULL;
	Bitmapset  *other_reached = NULL;
	bool		changed = true;
	int			i;

	/* the columns of the two relations the class equates */
	join_relids = bms_union(first_rel->relids, other_rel->relids);
	setup_eclass_member_iterator(&it, ec, join_relids);
	while ((em = eclass_member_iterator_next(&it)) != NULL)
	{
		Var		   *var = (Var *) em->em_expr;
		bool		on_first = bms_overlap(em->em_relids, first_rel->relids);
		bool		on_other = bms_overlap(em->em_relids, other_rel->relids);

		if (!on_first && !on_other)
			continue;

		while (var && IsA(var, RelabelType))
			var = (Var *) ((RelabelType *) var)->arg;
		if (!(var && IsA(var, Var)) || (on_first && on_other))
			return false;

		if (on_first)
			first_cols = bms_add_member(first_cols, var->varattno -
										FirstLowInvalidHeapAttributeNumber);
		else
			other_cols = bms_add_member(other_cols, var->varattno -
										FirstLowInvalidHeapAttributeNumber);
	}
	bms_free(join_relids);

	/*
	 * The columns the conditions connect, from those of the first: add the
	 * columns of a condition with a column already reached until none is
	 * left.
	 */
	while (changed)
	{
		changed = false;
		for (i = 0; i < nconds; i++)
		{
			JoinStatCond *cond = &conds[i];
			int			first_bit;
			int			other_bit;

			if (matches[i] != (Node *) ec ||
				cond->first_varno != first->stat_varno ||
				cond->other_varno != other->stat_varno)
				continue;

			first_bit = cond->first_key - FirstLowInvalidHeapAttributeNumber;
			other_bit = cond->other_key - FirstLowInvalidHeapAttributeNumber;
			if (first_reached != NULL &&
				bms_is_member(first_bit, first_reached) ==
				bms_is_member(other_bit, other_reached))
				continue;

			first_reached = bms_add_member(first_reached, first_bit);
			other_reached = bms_add_member(other_reached, other_bit);
			changed = true;
		}
	}

	return bms_equal(first_reached, first_cols) &&
		bms_equal(other_reached, other_cols);
}

/*
 * clauses_have_join_conditions -
 *	  Do the join clauses estimated at a join step enforce the conditions of
 *	  a stat between its relations rels on the two sides of the step?
 *
 * outer_relids are the relations of one side.  A condition between two
 * relations on one side was enforced at a step below.
 */
static bool
clauses_have_join_conditions(List *clauses, RelOptInfo **rels,
							 JoinStatCond *conds, int nconds,
							 Relids outer_relids)
{
	int			i;

	for (i = 0; i < nconds; i++)
	{
		RelOptInfo *first_rel = rels[conds[i].first_varno - 1];
		RelOptInfo *other_rel = rels[conds[i].other_varno - 1];

		if (bms_is_subset(first_rel->relids, outer_relids) ==
			bms_is_subset(other_rel->relids, outer_relids))
			continue;

		if (find_join_condition(clauses, first_rel, other_rel,
								&conds[i]) == NULL)
			return false;
	}

	return true;
}

/*
 * join_mcv_combine_selectivities
 *		Combine a join clause's selectivity with the join MCV selectivity
 *		estimates of the filters.
 *
 * join_sel is an estimate of the join clause alone: the standard one for an
 * ordinary join, or the foreign key's in get_foreign_key_join_selectivity().
 * The join MCV statistics do not replace it: their frequencies are fractions
 * of the joined rows, so what they estimate is how often the covered filters
 * hold among the rows that join.
 *
 * covered_join_sel is that estimate, the selectivity of the covered filters
 * over the joined rows, P(covered_filters | join).  covered_rels_sel is the
 * product, over the joined relations, of the selectivity of each relation's
 * covered filters over that relation.  The planner computes:
 *
 *     nrows = rows(rel_1) * rows(rel_2) * ... * sel(clause)
 *
 * where each relation's rows already reflect its base restrictions, the
 * covered filters among them.  Of the rows of the join without filters,
 * covered_join_sel satisfy the covered filters.  Dividing out the share of
 * the relations' rows the covered filters account for gives:
 *
 *     sel = join_sel * covered_join_sel / covered_rels_sel
 *
 * The quotient is 1 if the filters are unrelated to the join.  The result is
 * not clamped (see join_mcv_join_selectivity()).
 */
static Selectivity
join_mcv_combine_selectivities(Selectivity join_sel,
							   Selectivity covered_join_sel,
							   Selectivity covered_rels_sel)
{
	Assert(covered_rels_sel > 0);

	return join_sel * covered_join_sel / covered_rels_sel;
}

/*
 * A join stat that may correct the join of its relations, as the query joins
 * them, with everything about it that does not depend on the join step: the
 * filters it covers and their selectivities.  Whether a step's clauses
 * enforce its join conditions is left to check at each step.
 */
typedef struct JoinMCVCandidate
{
	Relids		relids;			/* the relations' relids */
	int			nrels;
	RelOptInfo **rels;			/* the relations, by position in the stat */
	int			nconds;			/* number of the stat's join conditions */
	JoinStatCond *conds;		/* the conditions */
	List	   *filters;		/* the RestrictInfos of the filters covered */
	bool		full;			/* covers all filters of its relations */
	bool		usable_partial; /* not ruled out by the one-row floor */
	int			ncovered;		/* number of filters covered */
	Selectivity covered_join_sel;
	Selectivity covered_rels_sel;
	int			seq;			/* the order it was built in */
	bool		chosen;			/* the one used for its relations */
	Selectivity replaced;		/* the corrections it replaces */
} JoinMCVCandidate;

/*
 * build_join_mcv_candidate
 *		Compute whether a join stat may correct the join of the relations
 *		rels, the one at rels[i] as its table numbered i + 1, at any join
 *		step.
 *
 * Returns NULL if it cannot.  The candidate is allocated in cxt.  Scratch
 * allocations stay in the current memory context.
 */
static JoinMCVCandidate *
build_join_mcv_candidate(PlannerInfo *root,
						 StatisticExtInfo *stat,
						 RelOptInfo **rels,
						 MemoryContext cxt)
{
	int			nrels = list_length(stat->joinrels);
	Relids		relids;
	JoinStatRel *statrels;
	List	   *filters;
	Selectivity covered_join_sel;
	Selectivity covered_rels_sel;
	Selectivity mcv_basesel;
	Selectivity mcv_totalsel;
	JoinStatCond *conds;
	int			nconds;
	int			ncovered;		/* number of filters the stat covers */
	int			nfilters;		/* total filters on the relations */
	bool		floored = false;	/* is a relation at the one-row floor? */
	int			i;
	MemoryContext oldcxt;
	JoinMCVCandidate *cand;

	/*
	 * Skip statistics with mismatching stxdinherit value.  The data describe
	 * every table of the join, so all must match.
	 */
	for (i = 0; i < nrels; i++)
	{
		if (stat->inherit != root->simple_rte_array[rels[i]->relid]->inh)
			return NULL;
	}

	relids = NULL;
	for (i = 0; i < nrels; i++)
		relids = bms_add_members(relids, rels[i]->relids);

	/*
	 * Not across a semi or anti join, whose right-hand side may be made
	 * unique before the join and whose selectivity is no join frequency.  A
	 * stat on relations within its right-hand side is fine.
	 *
	 * Across an outer join, only if all the relations are in the outer join's
	 * minimum sides.  Then none joins either side below the outer join, so
	 * the outer join is the step joining them all, and no null-extended rows
	 * enter that step.
	 */
	foreach_node(SpecialJoinInfo, sjinfo, root->join_info_list)
	{
		if (!bms_overlap(relids, sjinfo->syn_righthand) ||
			bms_is_subset(relids, sjinfo->syn_righthand))
			continue;

		if (sjinfo->jointype == JOIN_SEMI || sjinfo->jointype == JOIN_ANTI)
			return NULL;

		if (bms_overlap(relids, sjinfo->syn_lefthand) &&
			!bms_is_subset(relids, bms_union(sjinfo->min_lefthand,
											 sjinfo->min_righthand)))
			return NULL;
	}

	/* the stat's definition numbers the relation at rels[i] i + 1 */
	statrels = palloc_array(JoinStatRel, nrels);
	for (i = 0; i < nrels; i++)
	{
		statrels[i].rel = rels[i];
		statrels[i].stat_varno = i + 1;
		statrels[i].joinkeys = NULL;
	}

	if (!stat_join_conditions(root, stat, statrels, nrels, &conds, &nconds))
		return NULL;

	for (i = 0; i < nconds; i++)
	{
		JoinStatRel *first = &statrels[conds[i].first_varno - 1];
		JoinStatRel *other = &statrels[conds[i].other_varno - 1];

		first->joinkeys = bms_add_member(first->joinkeys,
										 conds[i].first_key -
										 FirstLowInvalidHeapAttributeNumber);
		other->joinkeys = bms_add_member(other->joinkeys,
										 conds[i].other_key -
										 FirstLowInvalidHeapAttributeNumber);
	}

	/*
	 * Which filters does it cover?  Without at least one, the stat cannot
	 * improve on the standard join selectivity estimate.
	 */
	filters = NIL;
	for (i = 0; i < nrels; i++)
		match_filters_for_rel(root, stat, statrels, nrels, &statrels[i],
							  &filters);
	if (filters == NIL)
		return NULL;
	ncovered = list_length(filters);

	/*
	 * A restriction a class generates from a join condition, as s.a = s.b for
	 * (s.a = i.a AND s.b = i.a), is part of the join the stat measures, so it
	 * is no filter.  The stat's conditions equate all such classes, those
	 * equating columns of two of its relations.  Such a restriction is not
	 * redundant, so it has the class as left_ec and right_ec, not as
	 * parent_ec, as generate_base_implied_equalities_no_const() marks it.
	 *
	 * covered_rels_sel is the selectivity of each relation's covered filters,
	 * through clauselist_selectivity() so that single-table extended
	 * statistics are used, as they were for the relation's rows.  It is at
	 * least one row, as set_baserel_size_estimates() clamps the rows to at
	 * least one.  The restrictions of the join are in the relation's rows
	 * too, so the clamp applies to them and the covered filters together, and
	 * their own selectivity is divided out.  When the covered filters and the
	 * restrictions of the join are all of the relation's restrictions, this
	 * is that clamp exactly.
	 */
	nfilters = 0;
	covered_rels_sel = 1.0;
	for (i = 0; i < nrels; i++)
	{
		RelOptInfo *rel = statrels[i].rel;
		List	   *rinfos = NIL;
		List	   *joinrinfos = NIL;
		Selectivity sel = 1.0;
		Selectivity join_restrict_sel = 1.0;

		foreach_node(RestrictInfo, rinfo, rel->baserestrictinfo)
		{
			EquivalenceClass *ec = rinfo->left_ec;
			int			nspanned = 0;
			int			j;

			if (ec != NULL && ec == rinfo->right_ec && !ec->ec_has_const)
			{
				for (j = 0; j < nrels; j++)
				{
					if (bms_overlap(ec->ec_relids, statrels[j].rel->relids))
						nspanned++;
				}
			}

			if (nspanned < 2)
				nfilters++;
			else
				joinrinfos = lappend(joinrinfos, rinfo);
		}

		foreach_ptr(JoinMCVFilter, filter, filters)
		{
			if (filter->rel == rel)
				rinfos = lappend(rinfos, filter->rinfo);
		}

		if (joinrinfos != NIL)
			join_restrict_sel = clauselist_selectivity(root, joinrinfos, 0,
													   JOIN_INNER, NULL);
		rinfos = list_concat(rinfos, joinrinfos);
		if (rinfos != NIL)
			sel = clauselist_selectivity(root, rinfos, 0, JOIN_INNER, NULL);
		covered_rels_sel *= Max(sel, 1.0 / rel->tuples) /
			Max(join_restrict_sel, 1.0 / rel->tuples);

		if (rel->rows <= 1.0)
			floored = true;
	}

	/*
	 * Combine the share of the join the matching items measure with the
	 * standard estimate for the rest of the join, as
	 * mcv_combine_selectivities() does for the single-table code. The
	 * standard estimate here is covered_rels_sel, the share of the join the
	 * filters select if they are unrelated to it.
	 */
	covered_join_sel = join_mcv_clauselist_selectivity(root, stat,
													   statrels, nrels,
													   filters,
													   &mcv_basesel,
													   &mcv_totalsel);
	covered_join_sel = mcv_combine_selectivities(covered_rels_sel,
												 covered_join_sel,
												 mcv_basesel,
												 mcv_totalsel);

	oldcxt = MemoryContextSwitchTo(cxt);
	cand = palloc_object(JoinMCVCandidate);
	cand->relids = bms_copy(relids);
	cand->rels = palloc_array(RelOptInfo *, nrels);
	memcpy(cand->rels, rels, nrels * sizeof(RelOptInfo *));
	cand->conds = palloc_array(JoinStatCond, nconds);
	memcpy(cand->conds, conds, nconds * sizeof(JoinStatCond));
	cand->filters = NIL;
	foreach_ptr(JoinMCVFilter, filter, filters)
		cand->filters = lappend(cand->filters, filter->rinfo);
	MemoryContextSwitchTo(oldcxt);

	cand->nrels = nrels;
	cand->nconds = nconds;
	cand->ncovered = ncovered;
	cand->full = (ncovered >= nfilters);
	cand->covered_join_sel = covered_join_sel;
	cand->covered_rels_sel = covered_rels_sel;
	cand->seq = 0;
	cand->chosen = false;
	cand->replaced = 1.0;

	/*
	 * With a relation's rows at the one-row floor, the uncovered filters are
	 * seen only through that clamped value, so a partial result that raises
	 * the estimate would divide out the covered filters alone and inflate it.
	 * A result that lowers the estimate is kept: adding the uncovered filters
	 * cannot make the covered ones more common in the join.
	 */
	cand->usable_partial = !(covered_join_sel > covered_rels_sel && floored);

	return cand;
}

/*
 * has_join_stats
 *		Is any of the statistics in the list join statistics?
 */
static bool
has_join_stats(List *stats)
{
	foreach_ptr(StatisticExtInfo, stat, stats)
	{
		if (stat->joinrels != NIL)
			return true;
	}

	return false;
}

/*
 * join_stats_tables_joined
 *		Does the query join rel, for the stat's table numbered nassigned + 1,
 *		to each relation assigned to a table the stat joins that one to?
 */
static bool
join_stats_tables_joined(PlannerInfo *root, StatisticExtInfo *stat,
						 RelOptInfo **assigned, int nassigned,
						 RelOptInfo *rel)
{
	foreach_node(OpExpr, stat_cond, stat->joinconds)
	{
		Var		   *lvar;
		Var		   *rvar;
		Index		earlier;

		if (!join_stats_cond_vars((Node *) stat_cond, &lvar, &rvar))
			elog(ERROR, "unexpected join statistics condition");

		if (lvar->varno == nassigned + 1 && rvar->varno <= nassigned)
			earlier = rvar->varno;
		else if (rvar->varno == nassigned + 1 && lvar->varno <= nassigned)
			earlier = lvar->varno;
		else
			continue;

		/* have_relevant_joinclause() looks at the classes of base rels only */
		if (rel->reloptkind == RELOPT_BASEREL &&
			assigned[earlier - 1]->reloptkind == RELOPT_BASEREL &&
			!have_relevant_joinclause(root, assigned[earlier - 1], rel))
			return false;
	}

	return true;
}

/*
 * add_join_mcv_candidates
 *		Add the candidates of a join stat for each way of assigning its
 *		tables numbered nassigned + 1 and on to relations among rels.
 *
 * assigned[i] is the relation assigned to the stat's table numbered i + 1.
 * A table may be any relation of the query on it not assigned yet, so a
 * self-join may give several ways.  A relation is skipped if the query has
 * no join clause between it and a relation assigned to a table the stat
 * joins it to, so the ways tried grow with the joins of the query, not with
 * its relations.
 */
static void
add_join_mcv_candidates(PlannerInfo *root, StatisticExtInfo *stat,
						List *rels, RelOptInfo **assigned, int nassigned)
{
	Oid			relid;

	if (nassigned == list_length(stat->joinrels))
	{
		JoinMCVCandidate *cand;
		MemoryContext oldcxt;

		cand = build_join_mcv_candidate(root, stat, assigned,
										root->planner_cxt);
		if (cand == NULL)
			return;

		oldcxt = MemoryContextSwitchTo(root->planner_cxt);
		cand->seq = list_length(root->join_mcv_candidates);
		root->join_mcv_candidates = lappend(root->join_mcv_candidates, cand);
		MemoryContextSwitchTo(oldcxt);
		return;
	}

	relid = list_nth_oid(stat->joinrels, nassigned);
	foreach_ptr(RelOptInfo, rel, rels)
	{
		bool		used = false;
		int			i;

		if (root->simple_rte_array[rel->relid]->relid != relid)
			continue;
		for (i = 0; i < nassigned; i++)
		{
			if (assigned[i] == rel)
				used = true;
		}
		if (used || !join_stats_tables_joined(root, stat, assigned, nassigned,
											  rel))
			continue;

		assigned[nassigned] = rel;
		add_join_mcv_candidates(root, stat, rels, assigned, nassigned + 1);
	}
}

/*
 * cmp_join_mcv_candidates
 *		list_sort comparator putting the candidates for the same relations
 *		next to each other, in the order built.
 */
static int
cmp_join_mcv_candidates(const ListCell *a, const ListCell *b)
{
	JoinMCVCandidate *ca = (JoinMCVCandidate *) lfirst(a);
	JoinMCVCandidate *cb = (JoinMCVCandidate *) lfirst(b);
	int			cmp = bms_compare(ca->relids, cb->relids);

	if (cmp != 0)
		return cmp;
	return pg_cmp_s32(ca->seq, cb->seq);
}

/*
 * choose_join_mcv_candidates
 *		Choose the candidate used for each set of relations, and compute the
 *		corrections each candidate replaces.
 *
 * Of the candidates for the same relations, one covering all the filters is
 * used, and otherwise the one covering the most.  Ties go to the first.
 *
 * A candidate chosen for some of the relations of a larger one is applied
 * once at a step below or at the step the larger one is, whatever the join
 * order.  If the larger one covers all the filters the smaller one covers,
 * its correction is the whole correction of those filters, so it divides out
 * what the smaller one applied: the smaller one's correction, less what that
 * one replaced in turn.  Smaller candidates covering a filter the larger one
 * does not are left alone.
 *
 * XXX Those then correct for the correlation of the filters both cover a
 * second time.  So do two chosen candidates sharing some relations, neither
 * a subset of the other, for the filters on the relations they share.
 */
static void
choose_join_mcv_candidates(List *cands)
{
	JoinMCVCandidate *best = NULL;
	int			maxrels = 0;
	int			nrels;

	foreach_ptr(JoinMCVCandidate, cand, cands)
	{
		if (best != NULL && !bms_equal(cand->relids, best->relids))
		{
			best->chosen = true;
			best = NULL;
		}

		/* Full coverage, or partial coverage better than the previous best */
		if ((best == NULL || !best->full) &&
			(cand->full ||
			 (cand->usable_partial &&
			  (best == NULL || cand->ncovered > best->ncovered))))
			best = cand;

		maxrels = Max(maxrels, cand->nrels);
	}
	if (best != NULL)
		best->chosen = true;

	/* smaller candidates first, as larger ones use what they replaced */
	for (nrels = 3; nrels <= maxrels; nrels++)
	{
		foreach_ptr(JoinMCVCandidate, cand, cands)
		{
			if (cand->nrels != nrels)
				continue;

			foreach_ptr(JoinMCVCandidate, sub, cands)
			{
				bool		subsumed = true;

				if (!sub->chosen || sub->nrels >= nrels ||
					!bms_is_subset(sub->relids, cand->relids))
					continue;

				foreach_ptr(RestrictInfo, rinfo, sub->filters)
				{
					if (!list_member_ptr(cand->filters, rinfo))
						subsumed = false;
				}
				if (!subsumed)
					continue;

				/*
				 * A smaller one estimating no rows leaves nothing to divide
				 * out, and nothing for the larger one to correct.
				 */
				if (sub->covered_join_sel <= 0)
				{
					cand->chosen = false;
					break;
				}

				cand->replaced *= sub->covered_join_sel /
					(sub->covered_rels_sel * sub->replaced);
			}
		}
	}
}

/*
 * get_join_mcv_candidates
 *		Return the candidates for every set of relations a join stat may
 *		describe, computing and remembering them on first use.
 *
 * Nothing the candidates depend on changes during the join search: the base
 * relations' restrictions, sizes and statlists are fixed by then.  The list
 * lives in the planner's own context, so GEQO, which builds each plan it
 * evaluates in a context it then resets, reuses it.
 *
 * Each stat is in the statlist of each of its tables.  Its candidates are
 * built from the relations its first table may be, so each is built once.
 * The candidates for the same relations are next to each other, in the order
 * built.
 */
static List *
get_join_mcv_candidates(PlannerInfo *root)
{
	List	   *rels = NIL;

	if (root->joinMCVCandidatesBuilt)
		return root->join_mcv_candidates;

	Assert(root->planner_cxt != NULL);

	/*
	 * Collect the relations with join statistics, as a join statistics object
	 * is in the statlist of each of its tables.  The other relations, such as
	 * partitions with statistics of their own, would only multiply the pairs.
	 * Relations with no tuples are skipped, as the floors on the covered
	 * selectivities divide by tuples.
	 */
	for (int i = 1; i < root->simple_rel_array_size; i++)
	{
		RelOptInfo *rel = root->simple_rel_array[i];

		if (rel == NULL || rel->rtekind != RTE_RELATION ||
			rel->tuples <= 0 || !has_join_stats(rel->statlist))
			continue;
		rels = lappend(rels, rel);
	}

	foreach_ptr(RelOptInfo, rel, rels)
	{
		Oid			relid = root->simple_rte_array[rel->relid]->relid;

		foreach_ptr(StatisticExtInfo, stat, rel->statlist)
		{
			RelOptInfo **assigned;

			if (stat->joinrels == NIL || stat->kind != STATS_EXT_MCV ||
				linitial_oid(stat->joinrels) != relid)
				continue;

			assigned = palloc_array(RelOptInfo *,
									list_length(stat->joinrels));
			assigned[0] = rel;
			add_join_mcv_candidates(root, stat, rels, assigned, 1);
			pfree(assigned);
		}
	}

	list_sort(root->join_mcv_candidates, cmp_join_mcv_candidates);
	choose_join_mcv_candidates(root->join_mcv_candidates);

	root->joinMCVCandidatesBuilt = true;

	return root->join_mcv_candidates;
}

/*
 * join_mcv_join_selectivity
 *		Correct the selectivity of a join step with join MCV statistics.
 *
 * outer_relids and inner_relids are the relations joined at this step,
 * clauses the join clauses estimated at it (all of them, including any a
 * foreign key accounts for), and join_sel the planner's estimate of those
 * clauses: the product of their standard selectivities and of any foreign
 * key's, or their estimate as restrictions for a parameterized scan.  For
 * each set of base relations across the two sides whose join a stat
 * describes, join_sel is corrected for the filters the stat covers, with
 * join_mcv_combine_selectivities().  Returns the corrected selectivity.
 *
 * A stat is applied at the step first joining all its relations, whose
 * clauses enforce its join conditions across the two sides, so its
 * correction enters the join's estimate once, whatever the join order and
 * however the conditions appear: as clauses of the step, removed by a
 * foreign key, generated by EquivalenceClasses, or pushed down into a
 * parameterized scan, which is then corrected instead of the join above it.
 * The corrections of the sets are multiplied.
 *
 * The result is not clamped to 1.  A join of inputs estimated too low by
 * the planner, as the join of two of a stat's relations is when the stat
 * corrects only the join of all of them, may need more rows than the product
 * of its inputs' rows.  Clamping would drop the excess at one join order and
 * not at another.  calc_joinrel_size_estimate() keeps the result for an inner
 * join, and for an outer join raises the rows to at least those of its
 * non-nullable side.
 *
 * The candidate used for a set of relations, and the corrections of smaller
 * ones it replaces, were chosen with the candidates, independent of the
 * step, so the estimate of a join relation does not depend on the pair of
 * inputs it is estimated for.
 */
Selectivity
join_mcv_join_selectivity(PlannerInfo *root,
						  Relids outer_relids,
						  Relids inner_relids,
						  List *clauses,
						  Selectivity join_sel)
{
	List	   *cands;
	Relids		join_relids;

	/* Nothing to search for if no relation of the query has join stats */
	if (!root->hasJoinStats)
		return join_sel;

	cands = get_join_mcv_candidates(root);
	if (cands == NIL)
		return join_sel;

	join_relids = bms_union(outer_relids, inner_relids);

	foreach_ptr(JoinMCVCandidate, cand, cands)
	{
		if (!cand->chosen)
			continue;

		/* only at the step first joining the candidate's relations */
		if (!bms_is_subset(cand->relids, join_relids) ||
			bms_is_subset(cand->relids, outer_relids) ||
			bms_is_subset(cand->relids, inner_relids))
			continue;

		if (!clauses_have_join_conditions(clauses, cand->rels, cand->conds,
										  cand->nconds, outer_relids))
			continue;

		/* dividing out the corrections it replaces */
		join_sel = join_mcv_combine_selectivities(join_sel,
												  cand->covered_join_sel,
												  cand->covered_rels_sel *
												  cand->replaced);
	}

	return join_sel;
}

/*
 * join_mcv_restriction_selectivity
 *		Correct the selectivity of join clauses estimated as restrictions.
 *
 * Join clauses are estimated as restrictions on varRelid when a scan of
 * that relation applies them, parameterized by the other relations they
 * mention: get_parameterized_baserel_size() estimates the scan's rows that
 * way, and the index cost estimators the quals of its indexes.  sel is the
 * estimate of clauses, which may hold restrictions on varRelid too, but only
 * the join clauses, those also mentioning other relations, show the joins
 * the scan enforces.  Their join statistics apply here, to sel.  The join
 * above the scan does not see the clauses and does not correct for them
 * again.  The result, a selectivity of the scan's rows, is clamped to 1.
 *
 * No candidate spans the two sides of a semi join, whose right-hand side
 * may be made unique before the join (see build_join_mcv_candidate()).
 */
Selectivity
join_mcv_restriction_selectivity(PlannerInfo *root,
								 List *clauses,
								 int varRelid,
								 Selectivity sel)
{
	RelOptInfo *rel;
	List	   *joinclauses = NIL;
	Relids		outer_relids = NULL;
	ListCell   *lc;

	if (!root->hasJoinStats)
		return sel;

	rel = find_base_rel_ignore_join(root, varRelid);
	if (rel == NULL)
		return sel;

	foreach(lc, clauses)
	{
		RestrictInfo *rinfo;

		if (!IsA(lfirst(lc), RestrictInfo))
			continue;
		rinfo = (RestrictInfo *) lfirst(lc);
		if (bms_is_subset(rinfo->clause_relids, rel->relids))
			continue;
		joinclauses = lappend(joinclauses, rinfo);
		outer_relids = bms_add_members(outer_relids, rinfo->clause_relids);
	}
	if (joinclauses == NIL)
		return sel;
	outer_relids = bms_del_members(outer_relids, rel->relids);

	sel = join_mcv_join_selectivity(root, outer_relids, rel->relids,
									joinclauses, sel);
	CLAMP_PROBABILITY(sel);

	return sel;
}
