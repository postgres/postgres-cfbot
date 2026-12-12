/*-------------------------------------------------------------------------
 *
 * statscmds.c
 *	  Commands for creating and altering extended statistics objects
 *
 * Portions Copyright (c) 1996-2026, PostgreSQL Global Development Group
 * Portions Copyright (c) 1994, Regents of the University of California
 *
 *
 * IDENTIFICATION
 *	  src/backend/commands/statscmds.c
 *
 *-------------------------------------------------------------------------
 */
#include "postgres.h"

#include "access/genam.h"
#include "access/htup_details.h"
#include "access/relation.h"
#include "access/table.h"
#include "catalog/catalog.h"
#include "catalog/dependency.h"
#include "catalog/heap.h"
#include "catalog/indexing.h"
#include "catalog/namespace.h"
#include "catalog/objectaccess.h"
#include "catalog/pg_namespace.h"
#include "catalog/pg_operator.h"
#include "catalog/pg_statistic_ext.h"
#include "catalog/pg_statistic_ext_data.h"
#include "catalog/pg_statistic_ext_rel.h"
#include "commands/comment.h"
#include "commands/defrem.h"
#include "miscadmin.h"
#include "nodes/makefuncs.h"
#include "nodes/nodeFuncs.h"
#include "optimizer/optimizer.h"
#include "rewrite/rewriteManip.h"
#include "statistics/extended_stats_internal.h"
#include "statistics/statistics.h"
#include "utils/acl.h"
#include "utils/builtins.h"
#include "utils/fmgroids.h"
#include "utils/inval.h"
#include "utils/lsyscache.h"
#include "utils/rel.h"
#include "utils/syscache.h"
#include "utils/typcache.h"


static char *ChooseExtendedStatisticName(const char *name1, const char *name2,
										 const char *label, Oid namespaceid);
static char *ChooseExtendedStatisticNameAddition(List *exprs, Oid relid,
												 List *joinrels);
static void check_join_stats_rel(Relation rel);
static void check_join_stats_indexes(CreateStatsStmt *stmt);
static void check_join_stats_columns(CreateStatsStmt *stmt, List *stxexprs);
static void StoreStatisticsRelations(Oid statoid, List *relids);
static List *DeleteStatisticsRelations(Oid statoid);
static void record_join_stats_dependencies(const ObjectAddress *myself,
										   CreateStatsStmt *stmt,
										   List *stxexprs,
										   bool check_rights);

/*
 *		CREATE STATISTICS
 *
 * relids is a list of OIDs of relations specified in the FROM clause, on which
 * the statistics object is defined. We identify the target by the passed-in
 * OID rather than re-resolving stmt->relations by name, so that we operate
 * on exactly the relation the caller looked up.  For join statistics, relids
 * lists the tables by position, as parse analysis stored them in
 * stmt->joinrels.
 */
ObjectAddress
CreateStatistics(List *relids, CreateStatsStmt *stmt, bool check_rights)
{
	int			numcols;
	char	   *namestr;
	NameData	stxname;
	Oid			statoid;
	Oid			namespaceId;
	Oid			stxowner = OidIsValid(stmt->owner) ? stmt->owner : GetUserId();
	HeapTuple	htup;
	Datum		values[Natts_pg_statistic_ext];
	bool		nulls[Natts_pg_statistic_ext];
	List	   *stxexprs = NIL;
	Bitmapset  *columns;
	List	   *usage_exprs = NIL;
	char	   *exprsString;
	Datum		exprsDatum;
	Relation	statrel;
	Relation	rel = NULL;
	Oid			relid = InvalidOid;
	ObjectAddress parentobject,
				myself;
	Datum		types[4];		/* one for each possible type of statistic */
	int			ntypes;
	ArrayType  *stxkind;
	bool		build_ndistinct;
	bool		build_dependencies;
	bool		build_mcv;
	bool		build_expressions;
	bool		has_simple_var = false;
	bool		requested_type = false;
	ListCell   *cell;
	ListCell   *cell2;
	ListCell   *lc;
	bool		isjoin = false;
	List	   *join_rels = NIL;

	Assert(IsA(stmt, CreateStatsStmt));

	/*
	 * The FROM clause is a single simple table, or the inner joins of join
	 * statistics, with relids listing their tables by position.  Examining
	 * the FROM clause is the caller's job, so all we do here is assert that
	 * the caller rejected what we can't support.
	 */
	Assert(list_length(stmt->relations) == 1);
	isjoin = IsA(linitial(stmt->relations), JoinExpr);
	Assert(isjoin ? list_length(relids) >= 2 : list_length(relids) == 1);
	Assert(!isjoin || stmt->transformed);

	foreach(cell, relids)
	{
		relid = lfirst_oid(cell);

		/*
		 * CREATE STATISTICS will influence future execution plans but does
		 * not interfere with currently executing plans.  So it should be
		 * enough to take only ShareUpdateExclusiveLock on relation,
		 * conflicting with ANALYZE and other DDL that sets statistical
		 * information, but not with normal queries.  Join statistics only
		 * read their tables, which parse analysis locked as a query would.
		 */
		rel = relation_open(relid, isjoin ? NoLock : ShareUpdateExclusiveLock);

		/*
		 * Restrict to allowed relation types.  XXX Join statistics do not
		 * support partitioned tables yet: ANALYZE cannot probe one through
		 * its index, and the planner does not choose between join statistics
		 * with and without the partitions.  Tables with inheritance children
		 * are accepted, as a child can be added at any time, and ANALYZE
		 * skips the statistics while one of their tables has children.
		 */
		if (rel->rd_rel->relkind != RELKIND_RELATION &&
			rel->rd_rel->relkind != RELKIND_MATVIEW &&
			rel->rd_rel->relkind != RELKIND_FOREIGN_TABLE &&
			(isjoin || rel->rd_rel->relkind != RELKIND_PARTITIONED_TABLE))
			ereport(ERROR,
					(errcode(ERRCODE_WRONG_OBJECT_TYPE),
					 errmsg("cannot define statistics for relation \"%s\"",
							RelationGetRelationName(rel)),
					 errdetail_relkind_not_supported(rel->rd_rel->relkind)));

		/*
		 * You must own the relation to create stats on it. Skip check if
		 * caller doesn't want it.
		 */
		if (check_rights && !isjoin &&
			!object_ownercheck(RelationRelationId, RelationGetRelid(rel), stxowner))
			aclcheck_error(ACLCHECK_NOT_OWNER, get_relkind_objtype(rel->rd_rel->relkind),
						   RelationGetRelationName(rel));

		/*
		 * Conflict log tables are system-managed tables used internally for
		 * logical replication conflict logging. Unlike user tables, they are
		 * not expected to have complex query usage, so to keep things simple,
		 * user-defined extended statistics are not required or supported at
		 * present.
		 */
		if (IsConflictLogTableClass(rel->rd_rel))
			ereport(ERROR,
					(errcode(ERRCODE_WRONG_OBJECT_TYPE),
					 errmsg("cannot create statistics on conflict log table \"%s\"",
							RelationGetRelationName(rel)),
					 errdetail("Conflict log tables are system-managed tables for logical replication conflicts.")));

		/* Creating statistics on system catalogs is not allowed */
		if (!allowSystemTableMods && IsSystemRelation(rel))
			ereport(ERROR,
					(errcode(ERRCODE_INSUFFICIENT_PRIVILEGE),
					 errmsg("permission denied: \"%s\" is a system catalog",
							RelationGetRelationName(rel))));

		if (isjoin)
		{
			check_join_stats_rel(rel);
			join_rels = lappend(join_rels, rel);
		}
	}

	/*
	 * The tables of join statistics can have different owners, so require
	 * privileges on each table rather than ownership.  ANALYZE STATISTICS and
	 * the planner check them too, as the owner or its privileges can change.
	 */
	if (check_rights && isjoin)
	{
		Oid			denied_relid;

		denied_relid = join_stats_check_privileges(stxowner, relids);
		if (OidIsValid(denied_relid))
			aclcheck_error(ACLCHECK_NO_PRIV,
						   get_relkind_objtype(get_rel_relkind(denied_relid)),
						   get_rel_name(denied_relid));
	}

	/* Join statistics belong to none of their tables: stxrelid is 0 */
	if (isjoin)
	{
		rel = NULL;
		relid = InvalidOid;
	}

	/*
	 * If the node has a name, split it up and determine creation namespace.
	 * If not, put the object in the same namespace as the relation, for join
	 * statistics the first table, and cons up a name for it.  (This can
	 * happen either via "CREATE STATISTICS ..." or via "CREATE TABLE ...
	 * (LIKE)".)
	 */
	if (stmt->defnames)
		namespaceId = QualifiedNameGetCreationNamespace(stmt->defnames,
														&namestr);
	else
	{
		namespaceId = RelationGetNamespace(isjoin ?
										   (Relation) linitial(join_rels) :
										   rel);

		/*
		 * Join stats have no single relation to use as a name prefix, so the
		 * qualified column list is the whole name.
		 */
		if (isjoin)
			namestr = ChooseExtendedStatisticName(ChooseExtendedStatisticNameAddition(stmt->exprs,
																					  relid,
																					  relids),
												  NULL,
												  "stat",
												  namespaceId);
		else
			namestr = ChooseExtendedStatisticName(RelationGetRelationName(rel),
												  ChooseExtendedStatisticNameAddition(stmt->exprs,
																					  relid,
																					  NIL),
												  "stat",
												  namespaceId);
	}
	namestrcpy(&stxname, namestr);

	/*
	 * Check we have creation rights in target namespace.  Skip check if
	 * caller doesn't want it.
	 */
	if (check_rights)
	{
		AclResult	aclresult;

		aclresult = object_aclcheck(NamespaceRelationId, namespaceId,
									GetUserId(), ACL_CREATE);
		if (aclresult != ACLCHECK_OK)
			aclcheck_error(aclresult, OBJECT_SCHEMA,
						   get_namespace_name(namespaceId));
	}

	/*
	 * Deal with the possibility that the statistics object already exists.
	 */
	if (SearchSysCacheExists2(STATEXTNAMENSP,
							  CStringGetDatum(namestr),
							  ObjectIdGetDatum(namespaceId)))
	{
		if (stmt->if_not_exists)
		{
			/*
			 * Since stats objects aren't members of extensions (see comments
			 * below), no need for checkMembershipInCurrentExtension here.
			 */
			ereport(NOTICE,
					(errcode(ERRCODE_DUPLICATE_OBJECT),
					 errmsg("statistics object \"%s\" already exists, skipping",
							namestr)));
			if (rel)
				relation_close(rel, NoLock);
			foreach(lc, join_rels)
				relation_close((Relation) lfirst(lc), NoLock);
			return InvalidObjectAddress;
		}

		ereport(ERROR,
				(errcode(ERRCODE_DUPLICATE_OBJECT),
				 errmsg("statistics object \"%s\" already exists", namestr)));
	}

	/*
	 * Make sure no more than STATS_MAX_DIMENSIONS columns are used. There
	 * might be duplicates and so on, but we'll deal with those later.
	 */
	numcols = list_length(stmt->exprs);
	if (numcols > STATS_MAX_DIMENSIONS)
		ereport(ERROR,
				(errcode(ERRCODE_TOO_MANY_COLUMNS),
				 errmsg("cannot have more than %d columns in statistics",
						STATS_MAX_DIMENSIONS)));

	/*
	 * Convert the expression list to a list of expression trees.  Simple
	 * column references are stored as Var nodes.  While at it, enforce some
	 * constraints - we don't allow extended statistics on system attributes,
	 * and we require the data type to have a less-than operator, if we're
	 * building multivariate statistics.
	 *
	 * There are many ways to "mask" a simple attribute reference as an
	 * expression, for example "(a+0)" etc. We can't possibly detect all of
	 * them, but we handle at least the simple case with the attribute in
	 * parens. There'll always be a way around this, if the user is determined
	 * (like the "(a+0)" example), but this makes it somewhat consistent with
	 * how indexes treat attributes/expressions.
	 */
	foreach(cell, stmt->exprs)
	{
		StatsElem  *selem = lfirst_node(StatsElem, cell);

		if (selem->name)		/* column reference */
		{
			char	   *attname;
			HeapTuple	atttuple;
			Form_pg_attribute attForm;
			TypeCacheEntry *type;

			/* Join stats require table-qualified column names */
			if (isjoin)
				ereport(ERROR,
						(errcode(ERRCODE_INVALID_COLUMN_REFERENCE),
						 errmsg("join statistics require table-qualified column names")));

			attname = selem->name;

			atttuple = SearchSysCacheAttName(relid, attname);
			if (!HeapTupleIsValid(atttuple))
				ereport(ERROR,
						(errcode(ERRCODE_UNDEFINED_COLUMN),
						 errmsg("column \"%s\" does not exist",
								attname)));
			attForm = (Form_pg_attribute) GETSTRUCT(atttuple);

			/* Disallow use of system attributes in extended stats */
			if (attForm->attnum <= 0)
				ereport(ERROR,
						(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
						 errmsg("statistics creation on system columns is not supported")));

			/*
			 * Disallow data types without a less-than operator in
			 * multivariate statistics.
			 */
			if (numcols > 1)
			{
				type = lookup_type_cache(attForm->atttypid, TYPECACHE_LT_OPR);
				if (type->lt_opr == InvalidOid)
					ereport(ERROR,
							(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
							 errmsg("cannot create multivariate statistics on column \"%s\"",
									attname),
							 errdetail("The type %s has no default btree operator class.",
									   format_type_be(attForm->atttypid))));
			}

			stxexprs = lappend(stxexprs,
							   (Node *) makeVar(1,
												attForm->attnum,
												attForm->atttypid,
												attForm->atttypmod,
												attForm->attcollation,
												0));
			has_simple_var = true;
			ReleaseSysCache(atttuple);
		}
		else if (IsA(selem->expr, Var)) /* column reference in parens */
		{
			Var		   *var = (Var *) selem->expr;
			TypeCacheEntry *type;

			/* Disallow use of system attributes in extended stats */
			if (var->varattno <= 0)
				ereport(ERROR,
						(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
						 errmsg("statistics creation on system columns is not supported")));

			/*
			 * Disallow data types without a less-than operator in
			 * multivariate statistics.  Join stats always need this because
			 * the MCV builder requires a sort operator.
			 */
			if (isjoin || numcols > 1)
			{
				Oid			col_relid;

				type = lookup_type_cache(var->vartype, TYPECACHE_LT_OPR);
				if (type->lt_opr == InvalidOid)
				{
					if (isjoin)
						col_relid = list_nth_oid(relids, var->varno - 1);
					else
						col_relid = relid;
					ereport(ERROR,
							(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
							 errmsg("cannot create multivariate statistics on column \"%s\"",
									get_attname(col_relid, var->varattno, false)),
							 errdetail("The type %s has no default btree operator class.",
									   format_type_be(var->vartype))));
				}
			}

			stxexprs = lappend(stxexprs, (Node *) var);
			has_simple_var = true;
		}
		else					/* expression */
		{
			Node	   *expr = selem->expr;
			Oid			atttype;
			TypeCacheEntry *type;
			Bitmapset  *attnums = NULL;
			int			k;

			Assert(expr != NULL);

			/* Join stats only support simple column references */
			if (isjoin)
				ereport(ERROR,
						(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
						 errmsg("join statistics do not support expressions")));

			pull_varattnos(expr, 1, &attnums);

			k = -1;
			while ((k = bms_next_member(attnums, k)) >= 0)
			{
				AttrNumber	attnum = k + FirstLowInvalidHeapAttributeNumber;

				/* Disallow expressions referencing system attributes. */
				if (attnum <= 0)
					ereport(ERROR,
							(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
							 errmsg("statistics creation on system columns is not supported")));
			}

			atttype = exprType(expr);

			/*
			 * The expression must be of a type that's safe to store in the
			 * statistics; e.g., not an anonymous record, whose typmod is only
			 * valid in the session that built the statistics.
			 */
			CheckAttributeType(NULL, atttype, exprCollation(expr), NIL, 0);

			/*
			 * Disallow data types without a less-than operator in
			 * multivariate statistics.
			 */
			if (numcols > 1)
			{
				type = lookup_type_cache(atttype, TYPECACHE_LT_OPR);
				if (type->lt_opr == InvalidOid)
					ereport(ERROR,
							(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
							 errmsg("cannot create multivariate statistics on this expression"),
							 errdetail("The type %s has no default btree operator class.",
									   format_type_be(atttype))));
			}

			stxexprs = lappend(stxexprs, expr);
		}
	}

	/*
	 * For join statistics, check the columns.  transformStatsStmt() already
	 * resolved and checked the join conditions.
	 */
	if (isjoin)
		check_join_stats_columns(stmt, stxexprs);

	/*
	 * Check that at least two columns were specified in the statement, or
	 * that we're building statistics on a single expression (or virtual
	 * generated column).  Join statistics are exempt since single-column MCV
	 * over a join captures cross-relation frequency data.
	 */
	if (numcols == 1 && !isjoin)
	{
		Node	   *single = (Node *) linitial(stxexprs);

		if (IsA(single, Var) &&
			get_attgenerated(relid, ((Var *) single)->varattno) != ATTRIBUTE_GENERATED_VIRTUAL)
			ereport(ERROR,
					errcode(ERRCODE_INVALID_OBJECT_DEFINITION),
					errmsg("cannot create extended statistics on a single non-virtual column"),
					errdetail("Univariate statistics are already built for each individual non-virtual table column."));

		/* statistics kinds are not allowed with univariate statistics */
		if (stmt->stat_types != NIL)
			ereport(ERROR,
					errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
					errmsg("cannot specify statistics kinds when building univariate statistics"));
	}

	build_ndistinct = false;
	build_dependencies = false;
	build_mcv = false;
	foreach(cell, stmt->stat_types)
	{
		char	   *type = strVal(lfirst(cell));

		if (strcmp(type, "ndistinct") == 0)
		{
			build_ndistinct = true;
			requested_type = true;
		}
		else if (strcmp(type, "dependencies") == 0)
		{
			build_dependencies = true;
			requested_type = true;
		}
		else if (strcmp(type, "mcv") == 0)
		{
			build_mcv = true;
			requested_type = true;
		}
		else
			ereport(ERROR,
					(errcode(ERRCODE_SYNTAX_ERROR),
					 errmsg("unrecognized statistics kind \"%s\"",
							type)));
	}

	/*
	 * If no statistic type was specified, build them all (but only when the
	 * statistics is defined on more than one column/expression).  Join
	 * statistics support only MCV lists, on any number of columns.
	 */
	if (!requested_type && isjoin)
		build_mcv = true;
	else if (!requested_type && numcols >= 2)
	{
		build_ndistinct = true;
		build_dependencies = true;
		build_mcv = true;
	}

	/*
	 * Build per-expression statistics automatically when the object covers
	 * anything that has no pg_statistic entry of its own: complex
	 * expressions, or virtual generated columns (stored as Var nodes, but
	 * like expressions they get no pg_statistic row, so they need
	 * per-expression stats).  Plain columns are skipped, since they already
	 * have univariate statistics in pg_statistic.  These give good estimates
	 * where per-clause estimates matter (e.g. functional dependencies). Join
	 * statistics cover plain columns only, so they build none.
	 */
	build_expressions = false;
	if (!isjoin)
	{
		foreach(cell, stxexprs)
		{
			Node	   *expr = (Node *) lfirst(cell);

			if (!IsA(expr, Var) ||
				get_attgenerated(relid, ((Var *) expr)->varattno) == ATTRIBUTE_GENERATED_VIRTUAL)
			{
				build_expressions = true;
				break;
			}
		}
	}

	/*
	 * Check for duplicate entries. We do two loops, counting the occurrences
	 * of each entry. This is O(N^2) but we only allow small number of entries
	 * and it's not executed often.
	 *
	 * XXX We don't cross-check attributes and expressions, because it does
	 * not seem worth it. In principle we could check that expressions aren't
	 * equivalent to trivial attribute references like "(a+0)", but the
	 * reasoning is similar to why we don't bother with extracting columns
	 * from expressions. It's either expensive or very easy to defeat for
	 * determined user, and there's no risk if we allow such statistics (the
	 * statistics is useless, but harmless).
	 */
	columns = statext_column_entries(stxexprs, relid);

	foreach(cell, stxexprs)
	{
		Node	   *expr1 = (Node *) lfirst(cell);
		int			cnt = 0;

		foreach(cell2, stxexprs)
		{
			Node	   *expr2 = (Node *) lfirst(cell2);

			if (equal(expr1, expr2))
				cnt += 1;
		}

		/* every entry should find at least itself */
		Assert(cnt >= 1);

		if (cnt > 1 && bms_is_member(foreach_current_index(cell), columns))
			ereport(ERROR,
					(errcode(ERRCODE_DUPLICATE_COLUMN),
					 errmsg("duplicate column name in statistics definition")));
		if (cnt > 1)
			ereport(ERROR,
					(errcode(ERRCODE_DUPLICATE_COLUMN),
					 errmsg("duplicate expression in statistics definition")));
	}

	/*
	 * For join statistics, only MCV is currently supported.
	 */
	if (isjoin && (build_ndistinct || build_dependencies || build_expressions))
		ereport(ERROR,
				(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
				 errmsg("join statistics support only the mcv kind"),
				 errdetail("The ndistinct and dependencies kinds require a single table.")));

	/* construct the char array of enabled statistic types */
	ntypes = 0;
	if (build_ndistinct)
		types[ntypes++] = CharGetDatum(STATS_EXT_NDISTINCT);
	if (build_dependencies)
		types[ntypes++] = CharGetDatum(STATS_EXT_DEPENDENCIES);
	if (build_mcv)
		types[ntypes++] = CharGetDatum(STATS_EXT_MCV);
	if (build_expressions)
		types[ntypes++] = CharGetDatum(STATS_EXT_EXPRESSIONS);
	Assert(ntypes > 0 && ntypes <= lengthof(types));
	stxkind = construct_array_builtin(types, ntypes, CHAROID);

	/* convert the expression list to a text datum */
	exprsString = nodeToString(stxexprs);
	exprsDatum = CStringGetTextDatum(exprsString);
	pfree(exprsString);

	statrel = table_open(StatisticExtRelationId, RowExclusiveLock);

	/*
	 * Everything seems fine, so let's build the pg_statistic_ext tuple.
	 */
	memset(values, 0, sizeof(values));
	memset(nulls, false, sizeof(nulls));

	statoid = GetNewOidWithIndex(statrel, StatisticExtOidIndexId,
								 Anum_pg_statistic_ext_oid);
	values[Anum_pg_statistic_ext_oid - 1] = ObjectIdGetDatum(statoid);
	values[Anum_pg_statistic_ext_stxrelid - 1] = ObjectIdGetDatum(relid);
	values[Anum_pg_statistic_ext_stxname - 1] = NameGetDatum(&stxname);
	values[Anum_pg_statistic_ext_stxnamespace - 1] = ObjectIdGetDatum(namespaceId);
	values[Anum_pg_statistic_ext_stxowner - 1] = ObjectIdGetDatum(stxowner);
	if (stmt->stxstattarget)
		values[Anum_pg_statistic_ext_stxstattarget - 1] =
			Int16GetDatum(intVal(stmt->stxstattarget));
	else
		nulls[Anum_pg_statistic_ext_stxstattarget - 1] = true;
	values[Anum_pg_statistic_ext_stxkind - 1] = PointerGetDatum(stxkind);
	values[Anum_pg_statistic_ext_stxexprs - 1] = exprsDatum;

	if (isjoin)
		values[Anum_pg_statistic_ext_stxjoinconds - 1] =
			CStringGetTextDatum(nodeToString(stmt->joinconds));
	else
		nulls[Anum_pg_statistic_ext_stxjoinconds - 1] = true;

	/* insert it into pg_statistic_ext */
	htup = heap_form_tuple(statrel->rd_att, values, nulls);
	CatalogTupleInsert(statrel, htup);
	heap_freetuple(htup);

	relation_close(statrel, RowExclusiveLock);

	if (isjoin)
		StoreStatisticsRelations(statoid, relids);

	/*
	 * We used to create the pg_statistic_ext_data tuple too, but it's not
	 * clear what value should the stxdinherit flag have (it depends on
	 * whether the rel is partitioned, contains data, etc.)
	 */

	InvokeObjectPostCreateHook(StatisticExtRelationId, statoid, 0);

	/*
	 * Invalidate relcache so that others see the new statistics object.  A
	 * join statistics object can be found from each of its tables, so all of
	 * them need it.
	 */
	if (isjoin)
	{
		foreach(lc, join_rels)
		{
			Relation	jrel = (Relation) lfirst(lc);

			CacheInvalidateRelcache(jrel);
			relation_close(jrel, NoLock);
		}
	}
	else
	{
		CacheInvalidateRelcache(rel);
		relation_close(rel, NoLock);
	}

	/*
	 * Add an AUTO dependency on each column used in the stats, so that the
	 * stats object goes away if any or all of them get dropped.
	 */
	ObjectAddressSet(myself, StatisticExtRelationId, statoid);

	/*
	 * If there are no dependencies on a column, give the statistics object an
	 * auto dependency on the whole table.  In most cases, this will be
	 * redundant, but it might not be if the statistics expressions contain no
	 * Vars (which might seem strange but possible). This is consistent with
	 * what we do for indexes in index_create.
	 *
	 * XXX We intentionally don't consider the expressions before adding this
	 * dependency, because recordDependencyOnSingleRelExpr may not create any
	 * dependencies for whole-row Vars.
	 */
	if (!has_simple_var)
	{
		ObjectAddressSet(parentobject, RelationRelationId, relid);
		recordDependencyOn(&myself, &parentobject, DEPENDENCY_AUTO);
	}

	/*
	 * Store dependencies on anything mentioned in statistics expressions,
	 * just like we do for index expressions.  As for index columns, a plain
	 * column needs no USAGE privilege on its type.  Join statistics store
	 * them table by table.
	 */
	if (isjoin)
		record_join_stats_dependencies(&myself, stmt, stxexprs, check_rights);
	else
	{
		if (check_rights)
		{
			foreach(cell, stxexprs)
			{
				if (!bms_is_member(foreach_current_index(cell), columns))
					usage_exprs = lappend(usage_exprs, lfirst(cell));
			}
			CheckUsageOnTypesInSingleRelExpr((Node *) usage_exprs, relid,
											 GetUserId());
		}

		recordDependencyOnSingleRelExpr(&myself,
										(Node *) stxexprs,
										relid,
										DEPENDENCY_NORMAL,
										DEPENDENCY_AUTO, false);
	}

	/*
	 * Also add dependencies on namespace and owner.  These are required
	 * because the stats object might have a different namespace and/or owner
	 * than the underlying table(s).
	 */
	ObjectAddressSet(parentobject, NamespaceRelationId, namespaceId);
	recordDependencyOn(&myself, &parentobject, DEPENDENCY_NORMAL);

	recordDependencyOnOwner(StatisticExtRelationId, statoid, stxowner);

	/*
	 * XXX probably there should be a recordDependencyOnCurrentExtension call
	 * here too, but we'd have to add support for ALTER EXTENSION ADD/DROP
	 * STATISTICS, which is more work than it seems worth.
	 */

	/*
	 * Warn about a missing index only once the object passed every check, as
	 * the warning concerns what ANALYZE will do with it.
	 */
	if (isjoin)
		check_join_stats_indexes(stmt);

	/* Add any requested comment */
	if (stmt->stxcomment != NULL)
		CreateComments(statoid, StatisticExtRelationId, 0,
					   stmt->stxcomment);

	/* Return stats object's address */
	return myself;
}

/*
 *		ALTER STATISTICS
 */
ObjectAddress
AlterStatistics(AlterStatsStmt *stmt)
{
	Relation	rel;
	Oid			stxoid;
	HeapTuple	oldtup;
	HeapTuple	newtup;
	Datum		repl_val[Natts_pg_statistic_ext];
	bool		repl_null[Natts_pg_statistic_ext];
	bool		repl_repl[Natts_pg_statistic_ext];
	ObjectAddress address;
	int			newtarget = 0;
	bool		newtarget_default;

	/* -1 was used in previous versions for the default setting */
	if (stmt->stxstattarget && intVal(stmt->stxstattarget) != -1)
	{
		newtarget = intVal(stmt->stxstattarget);
		newtarget_default = false;
	}
	else
		newtarget_default = true;

	if (!newtarget_default)
	{
		/* Limit statistics target to a sane range */
		if (newtarget < 0)
		{
			ereport(ERROR,
					(errcode(ERRCODE_INVALID_PARAMETER_VALUE),
					 errmsg("statistics target %d is too low",
							newtarget)));
		}
		else if (newtarget > MAX_STATISTICS_TARGET)
		{
			newtarget = MAX_STATISTICS_TARGET;
			ereport(WARNING,
					(errcode(ERRCODE_INVALID_PARAMETER_VALUE),
					 errmsg("lowering statistics target to %d",
							newtarget)));
		}
	}

	/* lookup OID of the statistics object */
	stxoid = get_statistics_object_oid(stmt->defnames, stmt->missing_ok);

	/*
	 * If we got here and the OID is not valid, it means the statistics object
	 * does not exist, but the command specified IF EXISTS. So report this as
	 * a simple NOTICE and we're done.
	 */
	if (!OidIsValid(stxoid))
	{
		char	   *schemaname;
		char	   *statname;

		Assert(stmt->missing_ok);

		DeconstructQualifiedName(stmt->defnames, &schemaname, &statname);

		if (schemaname)
			ereport(NOTICE,
					(errmsg("statistics object \"%s.%s\" does not exist, skipping",
							schemaname, statname)));
		else
			ereport(NOTICE,
					(errmsg("statistics object \"%s\" does not exist, skipping",
							statname)));

		return InvalidObjectAddress;
	}

	/* Search pg_statistic_ext */
	rel = table_open(StatisticExtRelationId, RowExclusiveLock);

	oldtup = SearchSysCache1(STATEXTOID, ObjectIdGetDatum(stxoid));
	if (!HeapTupleIsValid(oldtup))
		elog(ERROR, "cache lookup failed for extended statistics object %u", stxoid);

	/* Must be owner of the existing statistics object */
	if (!object_ownercheck(StatisticExtRelationId, stxoid, GetUserId()))
		aclcheck_error(ACLCHECK_NOT_OWNER, OBJECT_STATISTIC_EXT,
					   NameListToString(stmt->defnames));

	/* Build new tuple. */
	memset(repl_val, 0, sizeof(repl_val));
	memset(repl_null, false, sizeof(repl_null));
	memset(repl_repl, false, sizeof(repl_repl));

	/* replace the stxstattarget column */
	repl_repl[Anum_pg_statistic_ext_stxstattarget - 1] = true;
	if (!newtarget_default)
		repl_val[Anum_pg_statistic_ext_stxstattarget - 1] = Int16GetDatum(newtarget);
	else
		repl_null[Anum_pg_statistic_ext_stxstattarget - 1] = true;

	newtup = heap_modify_tuple(oldtup, RelationGetDescr(rel),
							   repl_val, repl_null, repl_repl);

	/* Update system catalog. */
	CatalogTupleUpdate(rel, &newtup->t_self, newtup);

	InvokeObjectPostAlterHook(StatisticExtRelationId, stxoid, 0);

	ObjectAddressSet(address, StatisticExtRelationId, stxoid);

	/*
	 * NOTE: because we only support altering the statistics target, not the
	 * other fields, there is no need to update dependencies.
	 */

	heap_freetuple(newtup);
	ReleaseSysCache(oldtup);

	table_close(rel, RowExclusiveLock);

	return address;
}

/*
 * Delete entry in pg_statistic_ext_data catalog. We don't know if the row
 * exists, so don't error out.
 */
void
RemoveStatisticsDataById(Oid statsOid, bool inh)
{
	Relation	relation;
	HeapTuple	tup;

	relation = table_open(StatisticExtDataRelationId, RowExclusiveLock);

	tup = SearchSysCache2(STATEXTDATASTXOID, ObjectIdGetDatum(statsOid),
						  BoolGetDatum(inh));

	/* We don't know if the data row for inh value exists. */
	if (HeapTupleIsValid(tup))
	{
		CatalogTupleDelete(relation, &tup->t_self);

		ReleaseSysCache(tup);
	}

	table_close(relation, RowExclusiveLock);
}

/*
 * Guts of statistics object deletion.
 */
void
RemoveStatisticsById(Oid statsOid)
{
	Relation	relation;
	Relation	rel = NULL;
	HeapTuple	tup;
	Form_pg_statistic_ext statext;
	Oid			relid;
	List	   *relids;
	ListCell   *lc;

	/*
	 * Delete the pg_statistic_ext tuple.  Also send out a cache inval on the
	 * associated table, so that dependent plans will be rebuilt.
	 */
	relation = table_open(StatisticExtRelationId, RowExclusiveLock);

	tup = SearchSysCache1(STATEXTOID, ObjectIdGetDatum(statsOid));

	if (!HeapTupleIsValid(tup)) /* should not happen */
		elog(ERROR, "cache lookup failed for statistics object %u", statsOid);

	statext = (Form_pg_statistic_ext) GETSTRUCT(tup);
	relid = statext->stxrelid;

	/*
	 * Delete the pg_statistic_ext_data tuples holding the actual statistical
	 * data. There might be data with/without inheritance, so attempt deleting
	 * both. We lock the user table first, to prevent other processes (e.g.
	 * DROP STATISTICS) from removing the row concurrently.
	 */
	if (OidIsValid(relid))
		rel = table_open(relid, ShareUpdateExclusiveLock);

	RemoveStatisticsDataById(statsOid, true);
	RemoveStatisticsDataById(statsOid, false);

	/*
	 * Join statistics have no table of their own to lock.  The lock on the
	 * statistics object, which DROP STATISTICS and the deletion of dependent
	 * objects take before getting here, keeps others from removing it.  Each
	 * of their tables can find them, so each needs the cache inval.
	 */
	if (OidIsValid(relid))
		CacheInvalidateRelcacheByRelid(relid);
	else
	{
		relids = DeleteStatisticsRelations(statsOid);
		foreach(lc, relids)
			CacheInvalidateRelcacheByRelid(lfirst_oid(lc));
	}

	CatalogTupleDelete(relation, &tup->t_self);

	ReleaseSysCache(tup);

	/* Keep lock until the end of the transaction. */
	if (rel)
		table_close(rel, NoLock);

	table_close(relation, RowExclusiveLock);
}

/*
 * check_join_stats_rel -
 *		Check what only join statistics require of a table, beyond the
 *		checks CreateStatistics() makes of every table.
 */
static void
check_join_stats_rel(Relation rel)
{
	/*
	 * Join statistics are built by whoever runs ANALYZE STATISTICS or a
	 * database-wide ANALYZE, in any session, and no session can read the
	 * temporary tables of another.
	 */
	if (rel->rd_rel->relpersistence == RELPERSISTENCE_TEMP)
		ereport(ERROR,
				(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
				 errmsg("join statistics must not use temporary tables"),
				 errdetail("Table \"%s\" is a temporary table.",
						   RelationGetRelationName(rel))));
}

/*
 * check_join_stats_indexes -
 *		Warn if ANALYZE cannot sample the join for lack of indexes.
 *
 * ANALYZE samples one table and looks the rows of the others up through
 * indexes on their join columns, in an order join_stats_sampling_order()
 * finds.  Without one, warn about the index that would let the order
 * written proceed.  The object is created anyway: ANALYZE skips it while
 * there is no such order and uses any suitable indexes it finds, so no
 * dependency on an index is recorded.
 */
static void
check_join_stats_indexes(CreateStatsStmt *stmt)
{
	JoinStatsOrder order;
	Var		   *missing;
	Oid			missing_relid;

	if (join_stats_sampling_order(stmt->joinrels, stmt->joinconds, &order,
								  &missing))
		return;

	missing_relid = list_nth_oid(stmt->joinrels, missing->varno - 1);
	ereport(WARNING,
			(errcode(ERRCODE_OBJECT_NOT_IN_PREREQUISITE_STATE),
			 errmsg("no suitable index on \"%s\" column \"%s\" for join statistics",
					get_rel_name(missing_relid),
					get_attname(missing_relid, missing->varattno, false)),
			 errdetail("ANALYZE skips the statistics object while the table has no suitable index."),
			 errhint("Create an index on the join column.")));
}

/*
 * check_join_stats_columns -
 *		Refuse the columns join statistics cannot be built on, in the column
 *		list or in the join conditions.
 *
 * XXX A virtual generated column is an expression, as single-table
 * statistics treat it, and join statistics do not support expressions yet.
 */
static void
check_join_stats_columns(CreateStatsStmt *stmt, List *stxexprs)
{
	List	   *vars;
	ListCell   *lc;

	vars = list_concat(pull_var_clause((Node *) stmt->joinconds, 0),
					   stxexprs);
	foreach(lc, vars)
	{
		Var		   *var = lfirst_node(Var, lc);
		Oid			key_relid;

		key_relid = list_nth_oid(stmt->joinrels, var->varno - 1);

		if (get_attgenerated(key_relid, var->varattno) == ATTRIBUTE_GENERATED_VIRTUAL)
			ereport(ERROR,
					(errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
					 errmsg("statistics creation on virtual generated columns is not supported"),
					 errdetail("Column \"%s\" of relation \"%s\" is a virtual generated column.",
							   get_attname(key_relid, var->varattno, false),
							   get_rel_name(key_relid))));
	}
}

/*
 * StoreStatisticsRelations -
 *		Store the tables of a join statistics object in pg_statistic_ext_rel,
 *		one row per position.
 */
static void
StoreStatisticsRelations(Oid statoid, List *relids)
{
	Relation	relrel;
	ListCell   *lc;

	relrel = table_open(StatisticExtRelRelationId, RowExclusiveLock);

	foreach(lc, relids)
	{
		Datum		values[Natts_pg_statistic_ext_rel];
		bool		nulls[Natts_pg_statistic_ext_rel];
		HeapTuple	tuple;

		memset(nulls, false, sizeof(nulls));
		values[Anum_pg_statistic_ext_rel_stxoid - 1] = ObjectIdGetDatum(statoid);
		values[Anum_pg_statistic_ext_rel_stxrpos - 1] =
			Int32GetDatum(foreach_current_index(lc) + 1);
		values[Anum_pg_statistic_ext_rel_stxrrelid - 1] =
			ObjectIdGetDatum(lfirst_oid(lc));

		tuple = heap_form_tuple(RelationGetDescr(relrel), values, nulls);
		CatalogTupleInsert(relrel, tuple);
		heap_freetuple(tuple);
	}

	table_close(relrel, RowExclusiveLock);
}

/*
 * DeleteStatisticsRelations -
 *		Delete the pg_statistic_ext_rel rows of a join statistics object.
 *
 * Returns the OIDs of its tables.
 */
static List *
DeleteStatisticsRelations(Oid statoid)
{
	Relation	relrel;
	ScanKeyData key;
	SysScanDesc scan;
	HeapTuple	tuple;
	List	   *relids = NIL;

	relrel = table_open(StatisticExtRelRelationId, RowExclusiveLock);
	ScanKeyInit(&key,
				Anum_pg_statistic_ext_rel_stxoid,
				BTEqualStrategyNumber, F_OIDEQ,
				ObjectIdGetDatum(statoid));
	scan = systable_beginscan(relrel, StatisticExtRelStxoidPosIndexId, true,
							  NULL, 1, &key);
	while (HeapTupleIsValid(tuple = systable_getnext(scan)))
	{
		Form_pg_statistic_ext_rel form = (Form_pg_statistic_ext_rel) GETSTRUCT(tuple);

		relids = lappend_oid(relids, form->stxrrelid);
		CatalogTupleDelete(relrel, &tuple->t_self);
	}
	systable_endscan(scan);
	table_close(relrel, RowExclusiveLock);

	return relids;
}

/*
 * add_join_stats_dependency_node -
 *		Add a column or a condition operand of table varno, numbered 1 as
 *		recordDependencyOnSingleRelExpr() expects, to the nodes of its table.
 */
static void
add_join_stats_dependency_node(List **relnodes, int nrels, Node *node,
							   Index varno)
{
	Assert(varno >= 1 && varno <= nrels);
	node = copyObject(node);
	ChangeVarNodes(node, varno, 1, 0);
	relnodes[varno - 1] = lappend(relnodes[varno - 1], node);
}

/*
 * record_join_stats_dependencies -
 *		Record the dependencies of a join statistics object: AUTO ones on the
 *		columns it uses, in its join conditions and its column list, and
 *		NORMAL ones on everything else they use, such as a type a column is
 *		cast to, and on the operators of its join conditions, as foreign keys
 *		have on theirs.
 *
 * Each column and each operand of a condition belongs to one table, so the
 * dependencies are recorded table by table, as for statistics on one table.
 * If check_rights, the current user needs USAGE on the types used by
 * anything but a plain column, as for statistics on one table.
 */
static void
record_join_stats_dependencies(const ObjectAddress *myself,
							   CreateStatsStmt *stmt, List *stxexprs,
							   bool check_rights)
{
	int			nrels = list_length(stmt->joinrels);
	List	  **relnodes = palloc0_array(List *, nrels);
	ObjectAddresses *operators = new_object_addresses();
	ObjectAddress referenced;

	foreach_node(OpExpr, opexpr, stmt->joinconds)
	{
		Var		   *lvar;
		Var		   *rvar;

		if (!join_stats_cond_vars((Node *) opexpr, &lvar, &rvar))
			elog(ERROR, "unexpected join statistics condition");
		ObjectAddressSet(referenced, OperatorRelationId, opexpr->opno);
		add_exact_object_address(&referenced, operators);
		add_join_stats_dependency_node(relnodes, nrels, linitial(opexpr->args),
									   lvar->varno);
		add_join_stats_dependency_node(relnodes, nrels, lsecond(opexpr->args),
									   rvar->varno);
	}

	foreach_node(Var, var, stxexprs)
		add_join_stats_dependency_node(relnodes, nrels, (Node *) var,
									   var->varno);

	for (int i = 0; i < nrels; i++)
	{
		Oid			relid = list_nth_oid(stmt->joinrels, i);
		List	   *usage_nodes = NIL;

		if (relnodes[i] == NIL)
			continue;
		if (check_rights)
		{
			foreach_ptr(Node, node, relnodes[i])
			{
				if (!IsA(node, Var))
					usage_nodes = lappend(usage_nodes, node);
			}
			CheckUsageOnTypesInSingleRelExpr((Node *) usage_nodes, relid,
											 GetUserId());
		}
		recordDependencyOnSingleRelExpr(myself, (Node *) relnodes[i], relid,
										DEPENDENCY_NORMAL, DEPENDENCY_AUTO,
										false);
	}

	record_object_address_dependencies(myself, operators, DEPENDENCY_NORMAL);
	free_object_addresses(operators);
}

/*
 * Select a nonconflicting name for a new statistics object.
 *
 * name1, name2, and label are used the same way as for makeObjectName(),
 * except that the label can't be NULL; digits will be appended to the label
 * if needed to create a name that is unique within the specified namespace.
 *
 * Returns a palloc'd string.
 *
 * Note: it is theoretically possible to get a collision anyway, if someone
 * else chooses the same name concurrently.  This is fairly unlikely to be
 * a problem in practice, especially if one is holding a share update
 * exclusive lock on the relation identified by name1.  However, if choosing
 * multiple names within a single command, you'd better create the new object
 * and do CommandCounterIncrement before choosing the next one!
 */
static char *
ChooseExtendedStatisticName(const char *name1, const char *name2,
							const char *label, Oid namespaceid)
{
	int			pass = 0;
	char	   *stxname = NULL;
	char		modlabel[NAMEDATALEN];

	/* try the unmodified label first */
	strlcpy(modlabel, label, sizeof(modlabel));

	for (;;)
	{
		Oid			existingstats;

		stxname = makeObjectName(name1, name2, modlabel);

		existingstats = GetSysCacheOid2(STATEXTNAMENSP, Anum_pg_statistic_ext_oid,
										PointerGetDatum(stxname),
										ObjectIdGetDatum(namespaceid));
		if (!OidIsValid(existingstats))
			break;

		/* found a conflict, so try a new name component */
		pfree(stxname);
		snprintf(modlabel, sizeof(modlabel), "%s%d", label, ++pass);
	}

	return stxname;
}

/*
 * Generate "name2" for a new statistics object given the list of column
 * names for it.  This will be passed to ChooseExtendedStatisticName along
 * with the parent table name and a suitable label.
 *
 * For a join statistics object (joinrels != NIL) the columns are qualified
 * with their relation name and the result is used as "name1" instead, since a
 * bare column name would not identify which relation it came from.  The
 * relation name is written only when it differs from the previous column's,
 * so (t1.a, t1.b, t2.c, t2.d) gives t1_a_b_t2_c_d.
 *
 * We know that less than NAMEDATALEN characters will actually be used,
 * so we can truncate the result once we've generated that many.
 *
 * XXX see also ChooseForeignKeyConstraintNameAddition and
 * ChooseIndexNameAddition.
 */
static char *
ChooseExtendedStatisticNameAddition(List *exprs, Oid relid, List *joinrels)
{
	char		buf[NAMEDATALEN * 2];
	int			buflen = 0;
	Oid			prevrelid = InvalidOid;
	ListCell   *lc;

	buf[0] = '\0';
	foreach(lc, exprs)
	{
		StatsElem  *selem = (StatsElem *) lfirst(lc);
		char		qualbuf[NAMEDATALEN * 2];
		const char *name;

		/* It should be one of these, but just skip if it happens not to be */
		if (!IsA(selem, StatsElem))
			continue;

		name = selem->name;

		/*
		 * A simple column reference resolves to a bare Var; use the column
		 * name.  For a join object, qualify it with the relation name when
		 * the relation differs from the previous column's.
		 */
		if (!name && selem->expr && IsA(selem->expr, Var))
		{
			Var		   *var = (Var *) selem->expr;
			Oid			colrelid = joinrels ? list_nth_oid(joinrels, var->varno - 1) : relid;

			name = get_attname(colrelid, var->varattno, true);

			if (name && joinrels && colrelid != prevrelid)
			{
				char	   *relname = get_rel_name(colrelid);

				if (relname)
				{
					snprintf(qualbuf, sizeof(qualbuf), "%s_%s", relname, name);
					name = qualbuf;
				}
				else
					name = NULL;	/* defensive: fall back to "expr" */
			}

			prevrelid = name ? colrelid : InvalidOid;
		}
		else
			prevrelid = InvalidOid;

		/*
		 * We use fixed 'expr' for expressions, which have empty column names.
		 * For indexes this is handled in ChooseIndexColumnNames, but we have
		 * no such function for stats and it does not seem worth adding. If a
		 * better name is needed, the user can specify it explicitly.
		 */
		if (!name)
			name = "expr";

		if (buflen > 0)
			buf[buflen++] = '_';	/* insert _ between names */

		/*
		 * At this point we have buflen <= NAMEDATALEN.  name should be less
		 * than NAMEDATALEN already, but use strlcpy for paranoia.
		 */
		strlcpy(buf + buflen, name, NAMEDATALEN);
		buflen += strlen(buf + buflen);
		if (buflen >= NAMEDATALEN)
			break;
	}
	return pstrdup(buf);
}

/*
 * StatisticsGetRelation: given a statistics object's OID, get the OID of
 * the relation it is defined on.  Uses the system cache.
 */
Oid
StatisticsGetRelation(Oid statId, bool missing_ok)
{
	HeapTuple	tuple;
	Form_pg_statistic_ext stx;
	Oid			result;

	tuple = SearchSysCache1(STATEXTOID, ObjectIdGetDatum(statId));
	if (!HeapTupleIsValid(tuple))
	{
		if (missing_ok)
			return InvalidOid;
		elog(ERROR, "cache lookup failed for statistics object %u", statId);
	}
	stx = (Form_pg_statistic_ext) GETSTRUCT(tuple);
	Assert(stx->oid == statId);

	result = stx->stxrelid;
	ReleaseSysCache(tuple);
	return result;
}

/*
 * StatisticsGetJoinRelations -
 *		Get the tables of a join statistics object, by position.
 *
 * Returns NIL for statistics on a single table.
 */
List *
StatisticsGetJoinRelations(Oid statId)
{
	Relation	relrel;
	ScanKeyData key;
	SysScanDesc scan;
	HeapTuple	tuple;
	List	   *relids = NIL;

	relrel = table_open(StatisticExtRelRelationId, AccessShareLock);
	ScanKeyInit(&key,
				Anum_pg_statistic_ext_rel_stxoid,
				BTEqualStrategyNumber, F_OIDEQ,
				ObjectIdGetDatum(statId));
	scan = systable_beginscan(relrel, StatisticExtRelStxoidPosIndexId, true,
							  NULL, 1, &key);

	/* the index returns the rows in position order */
	while (HeapTupleIsValid(tuple = systable_getnext(scan)))
	{
		Form_pg_statistic_ext_rel form = (Form_pg_statistic_ext_rel) GETSTRUCT(tuple);

		Assert(form->stxrpos == list_length(relids) + 1);
		relids = lappend_oid(relids, form->stxrrelid);
	}
	systable_endscan(scan);
	table_close(relrel, AccessShareLock);

	return relids;
}
