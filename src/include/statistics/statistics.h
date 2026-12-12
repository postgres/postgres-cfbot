/*-------------------------------------------------------------------------
 *
 * statistics.h
 *	  Extended statistics and selectivity estimation functions.
 *
 * Portions Copyright (c) 1996-2026, PostgreSQL Global Development Group
 * Portions Copyright (c) 1994, Regents of the University of California
 *
 * src/include/statistics/statistics.h
 *
 *-------------------------------------------------------------------------
 */
#ifndef STATISTICS_H
#define STATISTICS_H

#include "commands/vacuum.h"
#include "nodes/pathnodes.h"

#define STATS_MAX_DIMENSIONS	8	/* max number of attributes */

/* Multivariate distinct coefficients */
#define STATS_NDISTINCT_MAGIC		0xA352BFA4	/* struct identifier */
#define STATS_NDISTINCT_TYPE_BASIC	1	/* struct version */

/* MVNDistinctItem represents a single combination of columns */
typedef struct MVNDistinctItem
{
	double		ndistinct;		/* ndistinct value for this combination */
	int			nattributes;	/* number of attributes */
	AttrNumber *attributes;		/* attribute numbers */
} MVNDistinctItem;

/* A MVNDistinct object, comprising all possible combinations of columns */
typedef struct MVNDistinct
{
	uint32		magic;			/* magic constant marker */
	uint32		type;			/* type of ndistinct (BASIC) */
	uint32		nitems;			/* number of items in the statistic */
	pg_attribute_counted_by(nitems) MVNDistinctItem items[FLEXIBLE_ARRAY_MEMBER];
} MVNDistinct;

/* Multivariate functional dependencies */
#define STATS_DEPS_MAGIC		0xB4549A2C	/* marks serialized bytea */
#define STATS_DEPS_TYPE_BASIC	1	/* basic dependencies type */

/*
 * Functional dependencies, tracking column-level relationships (values
 * in one column determine values in another one).
 */
typedef struct MVDependency
{
	double		degree;			/* degree of validity (0-1) */
	AttrNumber	nattributes;	/* number of attributes */
	pg_attribute_counted_by(nattributes) AttrNumber attributes[FLEXIBLE_ARRAY_MEMBER];	/* attribute numbers */
} MVDependency;

typedef struct MVDependencies
{
	uint32		magic;			/* magic constant marker */
	uint32		type;			/* type of MV Dependencies (BASIC) */
	uint32		ndeps;			/* number of dependencies */
	pg_attribute_counted_by(ndeps) MVDependency *deps[FLEXIBLE_ARRAY_MEMBER];	/* dependencies */
} MVDependencies;

/* used to flag stats serialized to bytea */
#define STATS_MCV_MAGIC			0xE1A651C2	/* marks serialized bytea */
#define STATS_MCV_TYPE_BASIC	1	/* basic MCV list type */

/* max items in MCV list */
#define STATS_MCVLIST_MAX_ITEMS        MAX_STATISTICS_TARGET

/*
 * Multivariate MCV (most-common value) lists
 *
 * A straightforward extension of MCV items - i.e. a list (array) of
 * combinations of attribute values, together with a frequency and null flags.
 */
typedef struct MCVItem
{
	double		frequency;		/* frequency of this combination */
	double		base_frequency; /* frequency if independent */
	bool	   *isnull;			/* NULL flags */
	Datum	   *values;			/* item values */
} MCVItem;

/* multivariate MCV list - essentially an array of MCV items */
typedef struct MCVList
{
	uint32		magic;			/* magic constant marker */
	uint32		type;			/* type of MCV list (BASIC) */
	uint32		nitems;			/* number of MCV items in the array */
	AttrNumber	ndimensions;	/* number of dimensions */
	Oid			types[STATS_MAX_DIMENSIONS];	/* OIDs of data types */
	pg_attribute_counted_by(nitems) MCVItem items[FLEXIBLE_ARRAY_MEMBER];	/* array of MCV items */
} MCVList;

/* avoid including extended_stats_internal.h here */
typedef struct JoinStatsOrder JoinStatsOrder;

extern MVNDistinct *statext_ndistinct_load(Oid mvoid, bool inh);
extern MVDependencies *statext_dependencies_load(Oid mvoid, bool inh);
extern MCVList *statext_mcv_load(Oid mvoid, bool inh);

extern void BuildRelationExtStatistics(Relation onerel, bool inh, double totalrows,
									   int numrows, HeapTuple *rows,
									   int natts, VacAttrStats **vacattrstats);
extern bool HasRelationExtStatistics(Relation onerel);
extern int	ComputeExtStatisticsRows(Relation onerel,
									 int natts, VacAttrStats **vacattrstats);
extern int	ComputeJoinExtStatisticsRows(Oid statOid, Oid *sampled_relid,
										 JoinStatsOrder **order);
extern void BuildJoinExtStatistics(Oid statOid, JoinStatsOrder *order,
								   Relation rel, double totalrows,
								   int numrows, HeapTuple *rows);
extern bool statext_is_kind_built(HeapTuple htup, char type);
extern Selectivity dependencies_clauselist_selectivity(PlannerInfo *root,
													   List *clauses,
													   int varRelid,
													   JoinType jointype,
													   SpecialJoinInfo *sjinfo,
													   RelOptInfo *rel,
													   Bitmapset **estimatedclauses);
extern Selectivity statext_clauselist_selectivity(PlannerInfo *root,
												  List *clauses,
												  int varRelid,
												  JoinType jointype,
												  SpecialJoinInfo *sjinfo,
												  RelOptInfo *rel,
												  Bitmapset **estimatedclauses,
												  bool is_or);
extern bool has_stats_of_kind(List *stats, char requiredkind);
extern StatisticExtInfo *choose_best_statistics(List *stats, char requiredkind,
												bool inh,
												Bitmapset **clause_attnums,
												List **clause_exprs,
												int nclauses);
extern HeapTuple statext_expressions_load(Oid stxoid, bool inh, int idx);
extern List *statext_get_stxexprs(HeapTuple htup, Relation rel,
								  Bitmapset **columns);
extern List *statext_get_join_stxexprs(HeapTuple htup, Bitmapset **columns,
									   List **joinconds);
extern Bitmapset *statext_column_entries(List *exprs, Oid relid);
extern bool stat_covers_attnum(StatisticExtInfo *stat, AttrNumber attnum);
extern int	stat_num_expressions(StatisticExtInfo *stat);
extern Node *stat_nth_expression(StatisticExtInfo *stat, int n);

extern bool import_relation_statistics(Relation rel,
									   const NullableDatum *version,
									   const NullableDatum *relpages,
									   const NullableDatum *reltuples,
									   const NullableDatum *relallvisible,
									   const NullableDatum *relallfrozen);
extern bool import_attribute_statistics(Relation rel,
										AttrNumber attnum, bool inherited,
										const NullableDatum *version,
										const NullableDatum *null_frac,
										const NullableDatum *avg_width,
										const NullableDatum *n_distinct,
										const NullableDatum *most_common_vals,
										const NullableDatum *most_common_freqs,
										const NullableDatum *histogram_bounds,
										const NullableDatum *correlation,
										const NullableDatum *most_common_elems,
										const NullableDatum *most_common_elem_freqs,
										const NullableDatum *elem_count_histogram,
										const NullableDatum *range_length_histogram,
										const NullableDatum *range_empty_frac,
										const NullableDatum *range_bounds_histogram);
extern bool delete_attribute_statistics(Relation rel,
										AttrNumber attnum, bool inherited);

/* Join MCV statistics functions */
extern bool join_stats_cond_vars(Node *cond, Var **lvar, Var **rvar);
extern bool join_stats_cond_orient(OpExpr *cond, Index varno,
								   Var **this_var, Var **other_var,
								   Oid *opno);
extern Selectivity join_mcv_join_selectivity(PlannerInfo *root,
											 Relids outer_relids,
											 Relids inner_relids,
											 List *clauses,
											 Selectivity join_sel);
extern Selectivity join_mcv_restriction_selectivity(PlannerInfo *root,
													RestrictInfo *rinfo,
													int varRelid,
													Selectivity sel);

extern Oid	join_stats_check_privileges(Oid stxowner, List *relids);

#endif							/* STATISTICS_H */
