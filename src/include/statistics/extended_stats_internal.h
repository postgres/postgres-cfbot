/*-------------------------------------------------------------------------
 *
 * extended_stats_internal.h
 *	  POSTGRES extended statistics internal declarations
 *
 * Portions Copyright (c) 1996-2026, PostgreSQL Global Development Group
 * Portions Copyright (c) 1994, Regents of the University of California
 *
 * IDENTIFICATION
 *	  src/include/statistics/extended_stats_internal.h
 *
 *-------------------------------------------------------------------------
 */
#ifndef EXTENDED_STATS_INTERNAL_H
#define EXTENDED_STATS_INTERNAL_H

#include "statistics/statistics.h"
#include "utils/sortsupport.h"

typedef struct
{
	Oid			eqopr;			/* '=' operator for datatype, if any */
	Oid			eqfunc;			/* and associated function */
	Oid			ltopr;			/* '<' operator for datatype, if any */
} StdAnalyzeData;

typedef struct
{
	Datum		value;			/* a data value */
	int			tupno;			/* position index for tuple it came from */
} ScalarItem;

/* (de)serialization info */
typedef struct DimensionInfo
{
	int			nvalues;		/* number of deduplicated values */
	int			nbytes;			/* number of bytes (serialized) */
	int			nbytes_aligned; /* size of deserialized data with alignment */
	int			typlen;			/* pg_type.typlen */
	bool		typbyval;		/* pg_type.typbyval */
} DimensionInfo;

/* multi-sort */
typedef struct MultiSortSupportData
{
	int			ndims;			/* number of dimensions */
	/* sort support data for each dimension: */
	pg_attribute_counted_by(ndims) SortSupportData ssup[FLEXIBLE_ARRAY_MEMBER];
} MultiSortSupportData;

typedef MultiSortSupportData *MultiSortSupport;

typedef struct SortItem
{
	Datum	   *values;
	bool	   *isnull;
	int			count;
} SortItem;

/* a unified representation of the data the statistics is built on */
typedef struct StatsBuildData
{
	int			numrows;
	int			nattnums;
	AttrNumber *attnums;
	VacAttrStats **stats;
	Datum	  **values;
	bool	  **nulls;
} StatsBuildData;


extern MVNDistinct *statext_ndistinct_build(double totalrows, StatsBuildData *data);
extern bytea *statext_ndistinct_serialize(MVNDistinct *ndistinct);
extern MVNDistinct *statext_ndistinct_deserialize(bytea *data);
extern bool statext_ndistinct_validate(const MVNDistinct *ndistinct,
									   const Bitmapset *keys,
									   int numexprs, int elevel);
extern void statext_ndistinct_free(MVNDistinct *ndistinct);

extern MVDependencies *statext_dependencies_build(StatsBuildData *data);
extern bytea *statext_dependencies_serialize(MVDependencies *dependencies);
extern MVDependencies *statext_dependencies_deserialize(bytea *data);
extern bool statext_dependencies_validate(const MVDependencies *dependencies,
										  const Bitmapset *keys,
										  int numexprs, int elevel);
extern void statext_dependencies_free(MVDependencies *dependencies);

extern MCVList *statext_mcv_build(StatsBuildData *data,
								  double totalrows, int stattarget);
extern bytea *statext_mcv_serialize(MCVList *mcvlist, VacAttrStats **stats);
extern MCVList *statext_mcv_deserialize(bytea *data);
extern void statext_mcv_free(MCVList *mcvlist);
extern Datum statext_mcv_import(int elevel, int numattrs, Oid *atttypids,
								int32 *atttypmods, Oid *atttypcolls,
								int nitems, Datum *mcv_elems,
								bool *mcv_nulls, float8 *freqs,
								float8 *base_freqs);

/*
 * A table whose rows ANALYZE looks up while sampling the join of join
 * statistics: the rows joining those found so far, by the condition
 * comparing its column attnum with column outer_attnum of the table
 * numbered outer_varno, an earlier one, through index indexoid on attnum.
 */
typedef struct JoinStatsLookup
{
	Index		varno;			/* the table looked up */
	AttrNumber	attnum;			/* its column in the condition */
	Index		outer_varno;	/* the earlier table it is joined to */
	AttrNumber	outer_attnum;	/* that table's column in the condition */
	Oid			opno;			/* the operator, attnum on its left */
	Oid			collid;			/* the condition's collation */
	Oid			indexoid;		/* the index it is looked up in */
} JoinStatsLookup;

/*
 * An order in which ANALYZE samples the join of join statistics, found by
 * join_stats_sampling_order().  The rows of table start are sampled, and the
 * other tables are looked up in the order of lookups, each by a condition
 * joining it to start or to a table looked up before it.
 */
typedef struct JoinStatsOrder
{
	Index		start;			/* the table whose rows are sampled */
	int			nlookups;		/* the number of other tables */
	JoinStatsLookup *lookups;	/* the other tables, in the order looked up */
} JoinStatsOrder;

extern Oid	find_index_for_operator(Relation rel, AttrNumber attnum,
									Oid eq_op, Oid collid);
extern bool join_stats_sampling_order(List *relids, List *joinconds,
									  JoinStatsOrder *order, Var **missing);

extern MCVList *statext_join_mcv_build(Relation sampled_rel,
									   List *relids, List *exprs,
									   JoinStatsOrder *order,
									   int stattarget,
									   int numrows, HeapTuple *rows,
									   double totalrows,
									   VacAttrStats ***result_stats);

extern MultiSortSupport multi_sort_init(int ndims);
extern void multi_sort_add_dimension(MultiSortSupport mss, int sortdim,
									 Oid oper, Oid collation);
extern int	multi_sort_compare(const void *a, const void *b, void *arg);
extern int	multi_sort_compare_dim(int dim, const SortItem *a,
								   const SortItem *b, MultiSortSupport mss);
extern int	multi_sort_compare_dims(int start, int end, const SortItem *a,
									const SortItem *b, MultiSortSupport mss);
extern int	compare_scalars_simple(const void *a, const void *b, void *arg);
extern int	compare_datums_simple(Datum a, Datum b, SortSupport ssup);
extern int	compare_attnums(const void *a, const void *b);

extern SortItem *build_sorted_items(StatsBuildData *data, int *nitems,
									MultiSortSupport mss,
									int numattrs, AttrNumber *attnums);

extern bool statext_is_compatible_clause_internal(PlannerInfo *root,
												  Node *clause, Index relid,
												  Bitmapset **attnums,
												  List **exprs,
												  bool *leakproof);

extern bool examine_opclause_args(List *args, Node **exprp,
								  Const **cstp, bool *expronleftp);

extern bool *mcv_get_match_bitmap(PlannerInfo *root, List *clauses,
								  List *exprs, MCVList *mcvlist, bool is_or);

extern Selectivity mcv_combine_selectivities(Selectivity simple_sel,
											 Selectivity mcv_sel,
											 Selectivity mcv_basesel,
											 Selectivity mcv_totalsel);

extern Selectivity mcv_clauselist_selectivity(PlannerInfo *root,
											  StatisticExtInfo *stat,
											  List *clauses,
											  int varRelid,
											  JoinType jointype,
											  SpecialJoinInfo *sjinfo,
											  RelOptInfo *rel,
											  Selectivity *basesel,
											  Selectivity *totalsel);

extern Selectivity mcv_clause_selectivity_or(PlannerInfo *root,
											 StatisticExtInfo *stat,
											 MCVList *mcv,
											 Node *clause,
											 bool **or_matches,
											 Selectivity *basesel,
											 Selectivity *overlap_mcvsel,
											 Selectivity *overlap_basesel,
											 Selectivity *totalsel);

#endif							/* EXTENDED_STATS_INTERNAL_H */
