/*-------------------------------------------------------------------------
 *
 * planorexpand.c
 *	  Consider whether join OR clauses can be expanded to UNION ALL
 *	  (Append) paths.
 *
 * This module looks for top-level WHERE OR clauses whose arms reference
 * multiple relations, and tries to generate paths representing conversion of
 * such an OR clause into a UNION ALL operation.  For example,
 *
 *		SELECT ... FROM a, b WHERE (cond-on-A OR cond-on-B) AND other-conds
 *
 * can be implemented as
 *
 *		SELECT ... FROM a, b WHERE cond-on-A AND other-conds
 *		UNION ALL
 *		SELECT ... FROM a, b WHERE cond-on-B AND other-conds
 *			AND ((cond-on-A) IS NOT TRUE)
 *
 * Ordinarily, PostgreSQL plans cross-relation disjunctions as a single join
 * tree with the entire OR clause evaluated as a join filter.  That prevents
 * the planner from pushing branch-specific restrictions down into individual
 * index scans, pruning unneeded partitions, or choosing join orders tailored
 * to each branch.  By expanding each branch into an independent query ("arm"),
 * each arm can be planned with restriction clauses specific to that arm,
 * often allowing fast index scans, branch-specific partition pruning, or
 * index-based joins that would otherwise be impossible.
 *
 * To avoid emitting duplicate rows without incurring the overhead of an
 * expensive deduplication step, each branch after the first includes
 * null-safe exclusion conditions:
 *
 *		AND ((earlier-branch-condition) IS NOT TRUE)
 *
 * These exclusion clauses preserve the three-valued logic of the original OR:
 * a subsequent branch excludes only those rows that were already produced by
 * an earlier branch, while correctly retaining rows where earlier conditions
 * evaluated to NULL or false.  Consequently, the arm paths can be combined
 * directly with an Append node without any top-level sort or hashing.  As
 * with any other WHERE clause, the guards and the arm's own disjunct may be
 * evaluated in any order.
 *
 * Expansion is prepared before query_planner() and attached afterward in
 * grouping_planner().  Before query_planner() mutates the query tree (via
 * inheritance expansion, join removal, self-join elimination, and lateral
 * analysis), prepare_or_expansion() checks query-level safety and snapshots
 * the unmutated state when at least one eligible OR clause exists.  After
 * query_planner(), add_or_expansion_paths() bails out unless the result is
 * a valid non-dummy join relation; otherwise, each branch is planned in an
 * independent PlannerInfo subroot via query_planner() (dropping provably
 * empty arms along with their exclusion guards).  Each live arm is wrapped
 * in a synthetic RTE_SUBQUERY / SubqueryScan path, aligned to
 * joinrel->reltarget, and combined into competing Append and Parallel Append
 * paths via add_paths_to_append_rel().
 *
 * Only top-level WHERE disjunctions of the outermost query level are
 * expanded.  Clauses inside JoinExpr->quals are left for future work:
 * outer-join ON clauses and semijoin-wrapped ORs (such as IN/EXISTS pulled
 * up under a JoinExpr) interact with outer-join nulling and semijoin
 * unique-ification, while inner-join ON clauses remain inside JoinExpr nodes
 * prior to jointree deconstruction.  We also reject non-SELECT queries, row
 * marks, nested subqueries, volatile expressions, subplans (including in
 * PlaceHolderVars), TABLESAMPLE, unreduced FULL joins, active unflattened
 * subqueries, and materialized, recursive, or data-modifying CTEs.
 *
 * Planning overhead is bounded by or_expansion_limit, which caps total arms
 * planned per query (values below 2 disable expansion).  When an OR clause
 * exceeds the remaining budget, trailing disjuncts are fused into a single
 * residual OR arm, and any remaining OR clauses are left unexpanded.
 *
 *
 * Portions Copyright (c) 1996-2026, PostgreSQL Global Development Group
 * Portions Copyright (c) 1994, Regents of the University of California
 *
 *
 * IDENTIFICATION
 *	  src/backend/optimizer/plan/planorexpand.c
 *
 *-------------------------------------------------------------------------
 */
#include "postgres.h"

#include "miscadmin.h"
#include "nodes/makefuncs.h"
#include "nodes/nodeFuncs.h"
#include "optimizer/clauses.h"
#include "optimizer/cost.h"
#include "optimizer/optimizer.h"
#include "optimizer/pathnode.h"
#include "optimizer/paths.h"
#include "optimizer/planmain.h"
#include "optimizer/planner.h"
#include "optimizer/prep.h"
#include "optimizer/subselect.h"
#include "optimizer/tlist.h"
#include "parser/parsetree.h"

/* GUC parameter: maximum total OR arms planned per query (0/1 disables) */
int			or_expansion_limit;

/*
 * Pre-query_planner() snapshot of unmutated query state needed to plan
 * OR-expansion arms after query_planner() finishes.
 */
struct OrExpansionState
{
	Query	   *parse;			/* unmutated copy of root->parse */
	List	   *processed_tlist;	/* unmutated copy of root->processed_tlist */
	List	   *append_rel_list;	/* unmutated copy of root->append_rel_list */
	bool		hasLateralRTEs; /* pre-query_planner() root->hasLateralRTEs */
};

/*
 * State for one planned OR-expansion arm.
 */
typedef struct OrExpansionArm
{
	PlannerInfo *subroot;		/* arm's PlannerInfo */
	RelOptInfo *final_rel;		/* arm's top-level RelOptInfo */
	Path	   *arm_path;		/* arm's cheapest fractional/total path */
} OrExpansionArm;

static bool is_multirel_clause(PlannerInfo *root, Query *parse, Node *clause);
static bool contain_unsafe_phv(Node *node);
static bool contain_unsafe_phv_walker(Node *node, void *context);
static bool is_query_safe_for_or_expansion(PlannerInfo *root);
static bool has_outer_joins(Node *jtnode);
static void or_expansion_qp_callback(PlannerInfo *root, void *extra);
static List *plan_or_expansion_candidate(PlannerInfo *root,
										 OrExpansionState *or_state,
										 List *common_quals,
										 List *disjuncts,
										 int num_arms);
static bool match_target_expr(Node *want, Node *have);
static Path *or_expansion_align_path(PlannerInfo *root, RelOptInfo *joinrel,
									 Path *arm, PathTarget *target);
static PathTarget *create_subquery_pathtarget(PlannerInfo *root, Index varno,
											  PathTarget *subtarget);
static List *build_arm_subquery_colnames(int nattrs);
static bool attach_or_expansion_candidate(PlannerInfo *root,
										  RelOptInfo *joinrel,
										  List *cand_arms,
										  int nattrs,
										  bool consider_parallel);

/*
 * is_multirel_clause
 *	  Return true if clause references at least two non-join, non-group
 *	  relations in parse->rtable.
 */
static bool
is_multirel_clause(PlannerInfo *root, Query *parse, Node *clause)
{
	Relids		varnos;
	int			nrelations = 0;
	int			x = -1;

	varnos = pull_varnos(root, clause);
	while ((x = bms_next_member(varnos, x)) >= 0)
	{
		if (x >= 1 && x <= list_length(parse->rtable))
		{
			RangeTblEntry *rte = rt_fetch(x, parse->rtable);

			if (rte->rtekind == RTE_JOIN || rte->rtekind == RTE_GROUP)
				continue;
			nrelations++;
			if (nrelations >= 2)
				break;
		}
	}
	bms_free(varnos);

	return (nrelations >= 2);
}

/*
 * contain_unsafe_phv
 *	  Return true if node contains any PlaceHolderVar whose expression harbors
 *	  a SubPlan, AlternativeSubPlan, SubLink, or volatile function.
 *
 * Unlike plain targetlist/HAVING expressions (which execute above the Append),
 * PlaceHolderVars are evaluated below the Append inside each arm's scan/join.
 * Duplicating a SubPlan or AlternativeSubPlan inside a PHV across arm subroots
 * that share PlannerGlobal would corrupt subplan resolution, and duplicating a
 * volatile function would execute it multiple times.
 */
static bool
contain_unsafe_phv(Node *node)
{
	return contain_unsafe_phv_walker(node, NULL);
}

static bool
contain_unsafe_phv_walker(Node *node, void *context)
{
	if (node == NULL)
		return false;
	if (IsA(node, PlaceHolderVar))
	{
		PlaceHolderVar *phv = (PlaceHolderVar *) node;

		if (contain_subplans((Node *) phv->phexpr) ||
			contain_volatile_functions((Node *) phv->phexpr))
			return true;

		/* contain_subplans / contain_volatile_functions already walked phexpr */
		return false;
	}
	return expression_tree_walker(node, contain_unsafe_phv_walker, context);
}

/*
 * is_query_safe_for_or_expansion
 *	  Verify query-level safety gates for OR expansion.
 */
static bool
is_query_safe_for_or_expansion(PlannerInfo *root)
{
	Query	   *parse = root->parse;
	ListCell   *lc;

	/*
	 * Reject queries with volatile expressions in the jointree.  Duplicating
	 * volatile functions across arms can alter execution counts or produce
	 * inconsistent results between arm evaluation and exclusion guards.
	 */
	if (contain_volatile_functions((Node *) parse->jointree))
		return false;

	/*
	 * Reject queries whose jointree contains any SubPlan, AlternativeSubPlan,
	 * or SubLink.  Uncorrelated sublinks were already converted to InitPlans
	 * represented by PARAM_EXEC Params, which are safely evaluated once at
	 * query startup and shared across arms.  Correlated subplans cannot be
	 * duplicated across arm subroots that share PlannerGlobal.
	 */
	if (contain_subplans((Node *) parse->jointree))
		return false;

	/*
	 * PlaceHolderVars in targetList or havingQual are evaluated inside each
	 * arm rather than above the Append, so reject any PHV carrying subplans
	 * or volatile functions.  Non-PHV SubPlans in targetList/havingQual are
	 * safe because build_base_rel_tlists() only pulls their argument Vars and
	 * the SubPlan itself executes above the Append.
	 */
	if (contain_unsafe_phv((Node *) parse->targetList) ||
		contain_unsafe_phv((Node *) parse->havingQual))
		return false;

	/*
	 * Check range table entries for features that are unsafe to replicate
	 * across multiple arms.
	 */
	foreach(lc, parse->rtable)
	{
		RangeTblEntry *rte = (RangeTblEntry *) lfirst(lc);

		switch (rte->rtekind)
		{
			case RTE_RELATION:

				/*
				 * Disallow TABLESAMPLE because arms planned independently
				 * would sample different random subsets of rows.
				 */
				if (rte->tablesample != NULL)
					return false;
				break;

			case RTE_JOIN:

				/*
				 * Disallow queries with unreduced FULL joins.  Addition of
				 * branch restriction clauses in individual arms can cause
				 * reduce_outer_joins() to simplify a FULL join into a LEFT or
				 * INNER join in some arms but not others, leading to
				 * asymmetric join reduction across arms.
				 */
				if (rte->jointype == JOIN_FULL)
					return false;
				break;

			case RTE_VALUES:
				if (contain_volatile_functions((Node *) rte->values_lists) ||
					contain_subplans((Node *) rte->values_lists))
					return false;
				break;

			case RTE_FUNCTION:
				if (contain_volatile_functions((Node *) rte->functions) ||
					contain_subplans((Node *) rte->functions))
					return false;
				break;

			case RTE_TABLEFUNC:
				if (contain_volatile_functions((Node *) rte->tablefunc) ||
					contain_subplans((Node *) rte->tablefunc))
					return false;
				break;

			case RTE_SUBQUERY:

				/*
				 * Allow flattened subqueries (subquery == NULL) and pulled-up
				 * UNION ALL append relations (rte->inh == true).  Reject
				 * active unflattened subqueries because each arm would plan
				 * and execute an independent SubqueryScan.
				 */
				if (rte->subquery != NULL && !rte->inh)
					return false;
				break;

			case RTE_GROUP:
			case RTE_RESULT:
				break;

			default:

				/*
				 * Reject other RTE kinds, particularly materialized RTE_CTE
				 * entries, which cannot be duplicated cleanly across arms.
				 */
				return false;
		}

		/*
		 * Security barrier quals must not contain volatile functions or
		 * subplans.
		 */
		if (contain_volatile_functions((Node *) rte->securityQuals) ||
			contain_subplans((Node *) rte->securityQuals))
			return false;
	}

	/*
	 * Append relations (such as pulled-up UNION ALL subqueries) can harbor
	 * expressions in their translation lists that will be substituted into
	 * arm quals during planning.  Ensure that translated expressions contain
	 * no volatile functions or subplans.
	 */
	foreach(lc, root->append_rel_list)
	{
		AppendRelInfo *appinfo = (AppendRelInfo *) lfirst(lc);

		if (contain_volatile_functions((Node *) appinfo->translated_vars) ||
			contain_subplans((Node *) appinfo->translated_vars))
			return false;
	}

	return true;
}

/*
 * has_outer_joins
 *	  Recursively search the jointree for outer joins.  Returns true if any
 *	  JoinExpr satisfies IS_OUTER_JOIN (such as JOIN_LEFT or JOIN_ANTI).
 */
static bool
has_outer_joins(Node *jtnode)
{
	check_stack_depth();

	if (jtnode == NULL)
		return false;
	if (IsA(jtnode, FromExpr))
	{
		FromExpr   *f = (FromExpr *) jtnode;
		ListCell   *lc;

		foreach(lc, f->fromlist)
		{
			if (has_outer_joins(lfirst(lc)))
				return true;
		}
		return false;
	}
	if (IsA(jtnode, JoinExpr))
	{
		JoinExpr   *j = (JoinExpr *) jtnode;

		if (IS_OUTER_JOIN(j->jointype))
			return true;
		return has_outer_joins(j->larg) || has_outer_joins(j->rarg);
	}

	return false;
}

/*
 * or_expansion_qp_callback
 *	  Query planner callback for subroot arm planning.
 */
static void
or_expansion_qp_callback(PlannerInfo *root, void *extra)
{
	/*
	 * Arms are planned without pathkeys, since Append does not preserve any
	 * sort order across arms.  Using MergeAppend over sorted arms is left for
	 * future work.
	 */
	root->group_pathkeys = NIL;
	root->window_pathkeys = NIL;
	root->distinct_pathkeys = NIL;
	root->sort_pathkeys = NIL;
	root->query_pathkeys = NIL;
}

/*
 * plan_or_expansion_candidate
 *	  Plan up to num_arms independent arms for a candidate disjunction
 *	  (common_quals AND (disjuncts[0] OR ... OR disjuncts[M-1])).
 *
 * When num_arms < list_length(disjuncts), the first num_arms - 1 disjuncts are
 * planned individually and the remaining disjuncts are fused into the final
 * residual arm.
 *
 * Returns a List of OrExpansionArm for all live arms, or NIL if any arm fails
 * or all arms are provably empty.
 */
static List *
plan_or_expansion_candidate(PlannerInfo *root,
							OrExpansionState *or_state,
							List *common_quals,
							List *disjuncts,
							int num_arms)
{
	int			num_disjuncts = list_length(disjuncts);
	List	   *live_arms = NIL;
	bool	   *arm_is_dummy = palloc0_array(bool, num_arms);
	int			k;

	Assert(num_arms >= 2 && num_arms <= num_disjuncts);

	for (k = 0; k < num_arms; k++)
	{
		PlannerInfo *subroot;
		Query	   *parse;
		List	   *arm_quals;
		RelOptInfo *final_rel;
		Path	   *arm_path;
		OrExpansionArm *arm;
		int			j;

		/* Build a clean PlannerInfo cloned from the unmutated snapshot */
		subroot = makeNode(PlannerInfo);
		subroot->parse = parse = (Query *) copyObject(or_state->parse);
		subroot->glob = root->glob;
		subroot->query_level = root->query_level + 1;
		subroot->plan_name = choose_plan_name(root->glob, "orexpand", true);
		subroot->alternative_plan_name = root->plan_name;
		subroot->parent_root = root;
		subroot->planner_cxt = CurrentMemoryContext;
		subroot->processed_tlist = (List *) copyObject(or_state->processed_tlist);
		subroot->append_rel_list = (List *) copyObject(or_state->append_rel_list);
		subroot->qual_security_level = root->qual_security_level;
		subroot->hasLateralRTEs = or_state->hasLateralRTEs;
		subroot->hasJoinRTEs = root->hasJoinRTEs;
		subroot->group_rtindex = root->group_rtindex;
		subroot->wt_param_id = -1;
		subroot->join_domains = list_make1(makeNode(JoinDomain));

		/*
		 * If there is no ORDER BY, aggregation, grouping, HAVING, DISTINCT,
		 * window, or SRF above the scan/join, the Append directly feeds any
		 * LIMIT node, so propagate tuple_fraction and limit_tuples.
		 */
		if (or_state->parse->sortClause == NIL &&
			!or_state->parse->hasAggs &&
			or_state->parse->groupClause == NIL &&
			!root->hasHavingQual &&
			or_state->parse->distinctClause == NIL &&
			or_state->parse->groupingSets == NIL &&
			!or_state->parse->hasWindowFuncs &&
			!or_state->parse->hasTargetSRFs)
		{
			subroot->tuple_fraction = root->tuple_fraction;
			subroot->limit_tuples = root->limit_tuples;
		}
		else
		{
			subroot->tuple_fraction = 0.0;
			subroot->limit_tuples = -1.0;
		}

		/*
		 * Build arm quals: common_quals AND arm_k AND ((prev_j) IS NOT TRUE)
		 * ...
		 *
		 * Skip exclusion guards for any earlier arm j that was proven empty
		 * (IS_DUMMY_REL): if common_quals AND prev_j yields zero rows, then
		 * (prev_j IS NOT TRUE) is just a tautology on all rows satisfying
		 * common_quals.
		 */
		arm_quals = (List *) copyObject(common_quals);

		if (k < num_arms - 1 || num_disjuncts == num_arms)
		{
			Node	   *arm_k = (Node *) copyObject(list_nth(disjuncts, k));

			arm_quals = list_concat(arm_quals,
									make_ands_implicit((Expr *) arm_k));
		}
		else
		{
			/*
			 * Residual arm: fuse the remaining disjuncts into a single OR.
			 */
			List	   *residual_args = NIL;
			Node	   *residual_or;
			int			i;

			for (i = num_arms - 1; i < num_disjuncts; i++)
				residual_args = lappend(residual_args,
										copyObject(list_nth(disjuncts, i)));

			residual_or = (Node *) make_orclause(residual_args);
			residual_or = (Node *) canonicalize_qual((Expr *) residual_or,
													 false);
			arm_quals = list_concat(arm_quals,
									make_ands_implicit((Expr *) residual_or));
		}

		for (j = 0; j < k; j++)
		{
			Node	   *prev_arm;
			BooleanTest *btest;

			if (arm_is_dummy[j])
				continue;

			prev_arm = (Node *) copyObject(list_nth(disjuncts, j));

			btest = makeNode(BooleanTest);
			btest->arg = (Expr *) prev_arm;
			btest->booltesttype = IS_NOT_TRUE;
			btest->location = -1;

			arm_quals = lappend(arm_quals, btest);
		}

		parse->jointree->quals = (Node *) arm_quals;

		/* Re-run reduce_outer_joins if jointree contains outer joins */
		if (has_outer_joins((Node *) parse->jointree))
		{
			reduce_outer_joins(subroot);

			/*
			 * reduce_outer_joins() may update parse->targetList via
			 * remove_nulling_relids().  Re-sync processed_tlist so that
			 * varnullingrels stay consistent during arm plan creation.
			 */
			subroot->processed_tlist = (List *) copyObject(subroot->parse->targetList);
		}

		/* Plan this arm */
		final_rel = query_planner(subroot, or_expansion_qp_callback, NULL);

		if (final_rel == NULL || final_rel->cheapest_total_path == NULL ||
			final_rel->cheapest_total_path->param_info != NULL)
			return NIL;

		/*
		 * Skip provably empty arms rather than inserting a dummy Result child
		 * into the Append, and omit their exclusion guard in later arms.
		 */
		if (IS_DUMMY_REL(final_rel))
		{
			arm_is_dummy[k] = true;
			continue;
		}

		/*
		 * Invariant: no SubPlan, AlternativeSubPlan, or SubLink may enter an
		 * arm's final_rel targetlist (arm subroots share PlannerGlobal).
		 */
		Assert(!contain_subplans((Node *) final_rel->reltarget->exprs));

		/* Cope with params and initplans used within this subquery */
		SS_identify_outer_params(subroot);
		SS_charge_for_initplans(subroot, final_rel);
		set_cheapest(final_rel);

		arm_path = get_cheapest_fractional_path(final_rel,
												subroot->tuple_fraction);

		arm = palloc0_object(OrExpansionArm);
		arm->subroot = subroot;
		arm->final_rel = final_rel;
		arm->arm_path = arm_path;

		live_arms = lappend(live_arms, arm);
	}

	return live_arms;
}

/*
 * prepare_or_expansion
 *	  Pre-query_planner() entry point for OR-clause expansion.
 *
 * Checks query-level eligibility and safety gates, and if at least one
 * top-level multi-relation WHERE OR clause exists, returns a snapshot of the
 * unmutated query state so arms can be planned after query_planner() finishes.
 * Returns NULL if OR expansion cannot apply.
 */
OrExpansionState *
prepare_or_expansion(PlannerInfo *root)
{
	Query	   *parse = root->parse;
	List	   *quals;
	ListCell   *lc;
	bool		found_candidate = false;
	OrExpansionState *or_state;

	/*
	 * Bail out cheaply if disabled, or inside a subquery (expanding nested
	 * subqueries risks exponential planning overhead).
	 */
	if (or_expansion_limit < 2 || root->parent_root != NULL)
		return NULL;

	Assert(parse->setOperations == NULL && !root->hasRecursion);

	if (parse->commandType != CMD_SELECT ||
		parse->rowMarks != NIL)
		return NULL;

	/*
	 * Reject materialized, recursive, or data-modifying CTEs (which have
	 * non-negative subplan IDs in root->cte_plan_ids).  Inlined and
	 * unreferenced SELECT CTEs have plan_id == -1: inlined CTEs have already
	 * been converted to plain RTE_SUBQUERY entries and pulled up, with no
	 * volatility, recursion, or DML side effects.
	 */
	foreach_int(plan_id, root->cte_plan_ids)
	{
		if (plan_id >= 0)
			return NULL;
	}

	if (list_length(parse->rtable) < 2)
		return NULL;

	if (parse->jointree == NULL || parse->jointree->quals == NULL)
		return NULL;

	quals = (List *) parse->jointree->quals;

	foreach(lc, quals)
	{
		Node	   *qual = (Node *) lfirst(lc);

		if (is_orclause(qual) &&
			list_length(((BoolExpr *) qual)->args) >= 2 &&
			is_multirel_clause(root, parse, qual))
		{
			found_candidate = true;
			break;
		}
	}

	if (!found_candidate)
		return NULL;

	if (!is_query_safe_for_or_expansion(root))
		return NULL;

	or_state = palloc_object(OrExpansionState);
	or_state->parse = (Query *) copyObject(root->parse);
	or_state->processed_tlist = (List *) copyObject(root->processed_tlist);
	or_state->append_rel_list = (List *) copyObject(root->append_rel_list);
	or_state->hasLateralRTEs = root->hasLateralRTEs;

	return or_state;
}

/*
 * match_target_expr
 *	  Check if two targetlist expressions match, ignoring varnullingrels
 *	  (or phnullingrels) differences that may arise from outer join
 *	  reduction in subroot.
 */
static bool
match_target_expr(Node *want, Node *have)
{
	if (want == have)
		return true;
	if (want == NULL || have == NULL)
		return false;
	if (nodeTag(want) != nodeTag(have))
		return false;

	if (IsA(want, Var))
	{
		Var		   *v1 = (Var *) want;
		Var		   *v2 = (Var *) have;

		return (v1->varno == v2->varno &&
				v1->varattno == v2->varattno &&
				v1->varlevelsup == v2->varlevelsup);
	}

	if (IsA(want, PlaceHolderVar))
	{
		PlaceHolderVar *p1 = (PlaceHolderVar *) want;
		PlaceHolderVar *p2 = (PlaceHolderVar *) have;

		return (p1->phid == p2->phid &&
				p1->phlevelsup == p2->phlevelsup);
	}

	return equal(want, have);
}

/*
 * or_expansion_align_path
 *	  Ensure the arm path emits columns in the exact order needed by target.
 *	  If column order differs, wrap with a projection using the arm's own
 *	  expressions.  Returns NULL if targets do not have the same length or
 *	  any required column cannot be matched.
 */
static Path *
or_expansion_align_path(PlannerInfo *root, RelOptInfo *joinrel,
						Path *arm, PathTarget *target)
{
	List	   *want = target->exprs;
	List	   *have = arm->pathtarget->exprs;
	List	   *new_exprs = NIL;
	ListCell   *lc_want;
	PathTarget *newtarget;

	/* Identical target lists */
	if (equal(want, have))
		return arm;

	if (list_length(want) != list_length(have))
		return NULL;

	foreach(lc_want, want)
	{
		Node	   *want_node = (Node *) lfirst(lc_want);
		Node	   *matched = NULL;
		ListCell   *lc;

		/* Prefer an exact match before ignoring varnullingrels differences */
		foreach(lc, have)
		{
			Node	   *have_node = (Node *) lfirst(lc);

			if (equal(want_node, have_node))
			{
				matched = have_node;
				break;
			}
		}

		if (matched == NULL)
		{
			foreach(lc, have)
			{
				Node	   *have_node = (Node *) lfirst(lc);

				if (match_target_expr(want_node, have_node))
				{
					matched = have_node;
					break;
				}
			}
		}

		if (matched == NULL)
			return NULL;

		new_exprs = lappend(new_exprs, matched);
	}

	if (equal(new_exprs, have))
		return arm;

	newtarget = create_empty_pathtarget();
	newtarget->exprs = new_exprs;
	set_pathtarget_cost_width(root, newtarget);

	/* Apply projection in-place if we can, or wrap with a ProjectionPath */
	return apply_projection_to_path(root, joinrel, arm, newtarget);
}

/*
 * create_subquery_pathtarget
 *	  Build a PathTarget for a synthetic subquery relation containing identity
 *	  Vars referencing the subpath's output columns (varno, 1..n).
 */
static PathTarget *
create_subquery_pathtarget(PlannerInfo *root, Index varno, PathTarget *subtarget)
{
	PathTarget *target = create_empty_pathtarget();
	int			attno = 0;
	ListCell   *lc;

	foreach(lc, subtarget->exprs)
	{
		Node	   *expr = (Node *) lfirst(lc);
		Var		   *var;

		attno++;
		var = makeVar(varno,
					  attno,
					  exprType(expr),
					  exprTypmod(expr),
					  exprCollation(expr),
					  0);
		target->exprs = lappend(target->exprs, var);
	}

	return set_pathtarget_cost_width(root, target);
}

/*
 * build_arm_subquery_colnames
 *	  Construct dummy column names for a synthetic subquery RTE.
 *
 * build_simple_rel() expects eref->colnames to have as many entries as the
 * subquery emits in order to set max_attr and allocate attribute arrays.
 * Because the synthetic SubqueryScan has a trivial targetlist and will be
 * removed from the final plan, dummy column names suffice.
 */
static List *
build_arm_subquery_colnames(int nattrs)
{
	List	   *colnames = NIL;
	int			i;

	for (i = 0; i < nattrs; i++)
		colnames = lappend(colnames, makeString(pstrdup("?column?")));

	return colnames;
}

/*
 * attach_or_expansion_candidate
 *	  Align a candidate's live arms to joinrel->reltarget, wrap them in
 *	  synthetic RTE_SUBQUERY / SubqueryScan paths, and add competing Append
 *	  and Parallel Append paths to joinrel.
 *
 * Returns true if paths were added, false if any arm failed alignment.
 */
static bool
attach_or_expansion_candidate(PlannerInfo *root, RelOptInfo *joinrel,
							  List *cand_arms, int nattrs,
							  bool consider_parallel)
{
	int			num_live = list_length(cand_arms);
	Path	  **aligned_totals;
	List	   *live_childrels = NIL;
	ListCell   *lc_arm;
	int			idx = 0;

	Assert(num_live > 0);

	/*
	 * First verify every arm's cheapest path aligns to joinrel->reltarget
	 * before adding any synthetic RTEs to root->parse->rtable.
	 */
	aligned_totals = palloc0_array(Path *, num_live);
	foreach(lc_arm, cand_arms)
	{
		OrExpansionArm *arm = (OrExpansionArm *) lfirst(lc_arm);
		Path	   *aligned_total;

		aligned_total = or_expansion_align_path(arm->subroot,
												arm->final_rel,
												arm->arm_path,
												joinrel->reltarget);
		if (aligned_total == NULL)
			return false;

		aligned_totals[idx++] = aligned_total;
	}

	/*
	 * Wrap each live arm in a synthetic RTE_SUBQUERY and SubqueryScanPath, so
	 * each arm keeps its own range table and the trivial SubqueryScan nodes
	 * are removed from the final plan.
	 */
	expand_planner_arrays(root, num_live);

	idx = 0;
	foreach(lc_arm, cand_arms)
	{
		OrExpansionArm *arm = (OrExpansionArm *) lfirst(lc_arm);
		Path	   *aligned_total = aligned_totals[idx++];
		RangeTblEntry *rte;
		Index		arm_rti;
		RelOptInfo *arm_rel;
		Path	   *sq_total;

		/* Synchronize subroot tlist with the arm's actual output target */
		arm->subroot->processed_tlist =
			arm->subroot->parse->targetList =
			make_tlist_from_pathtarget(aligned_total->pathtarget);

		rte = makeNode(RangeTblEntry);
		rte->rtekind = RTE_SUBQUERY;
		rte->subquery = arm->subroot->parse;
		rte->alias = NULL;
		rte->eref = makeAlias(arm->subroot->plan_name,
							  build_arm_subquery_colnames(nattrs));
		rte->lateral = false;
		rte->inh = false;
		rte->inFromCl = false;

		root->parse->rtable = lappend(root->parse->rtable, rte);
		arm_rti = list_length(root->parse->rtable);
		root->simple_rte_array[arm_rti] = rte;

		arm_rel = build_simple_rel(root, arm_rti, NULL);
		arm_rel->subroot = arm->subroot;
		arm_rel->tuples = arm_rel->rows = aligned_total->rows;
		arm_rel->consider_parallel = consider_parallel;
		arm_rel->reltarget =
			create_subquery_pathtarget(root, arm_rti,
									   aligned_total->pathtarget);

		sq_total = (Path *) create_subqueryscan_path(root, arm_rel,
													 aligned_total,
													 true, NIL, NULL);
		add_path(arm_rel, sq_total);

		/* Parallel-safe and partial paths if parallel is enabled */
		if (consider_parallel)
		{
			if (arm->final_rel->partial_pathlist != NIL)
			{
				Path	   *raw_partial =
					(Path *) linitial(arm->final_rel->partial_pathlist);
				Path	   *aligned_partial;

				aligned_partial = or_expansion_align_path(arm->subroot,
														  arm->final_rel,
														  raw_partial,
														  joinrel->reltarget);
				if (aligned_partial != NULL)
				{
					Path	   *sq_partial =
						(Path *) create_subqueryscan_path(root, arm_rel,
														  aligned_partial,
														  true, NIL, NULL);

					add_partial_path(arm_rel, sq_partial);
				}
			}

			if (!aligned_total->parallel_safe)
			{
				Path	   *raw_ps =
					get_cheapest_parallel_safe_total_inner(arm->final_rel->pathlist);

				if (raw_ps != NULL)
				{
					Path	   *aligned_ps;

					aligned_ps = or_expansion_align_path(arm->subroot,
														 arm->final_rel,
														 raw_ps,
														 joinrel->reltarget);
					if (aligned_ps != NULL)
					{
						Path	   *sq_ps =
							(Path *) create_subqueryscan_path(root,
															  arm_rel,
															  aligned_ps,
															  true, NIL,
															  NULL);

						add_path(arm_rel, sq_ps);
					}
				}
			}
		}

		set_cheapest(arm_rel);

		live_childrels = lappend(live_childrels, arm_rel);
	}

	/*
	 * Add competing Append and Parallel Append paths via the standard
	 * appendrel path machinery.
	 */
	add_paths_to_append_rel(root, joinrel, live_childrels);
	return true;
}

/*
 * add_or_expansion_paths
 *	  Plan eligible OR-expansion arms from or_state and attach competing
 *	  Append / Parallel Append paths to joinrel.  Called by grouping_planner()
 *	  right after query_planner().
 */
void
add_or_expansion_paths(PlannerInfo *root, RelOptInfo *joinrel,
					   OrExpansionState *or_state)
{
	Query	   *parse = or_state->parse;
	List	   *quals;
	ListCell   *lc;
	int			nattrs;
	bool		consider_parallel;
	bool		added_any = false;
	int			remaining_budget = or_expansion_limit;

	/*
	 * Bail out before planning any arms if join removal / self-join
	 * elimination collapsed the query to a single base relation, or if the
	 * query is provably empty.
	 */
	if (joinrel == NULL || !IS_JOIN_REL(joinrel) ||
		IS_DUMMY_REL(joinrel) || joinrel->reltarget == NULL)
		return;

	Assert(!contain_subplans((Node *) joinrel->reltarget->exprs));

	nattrs = list_length(joinrel->reltarget->exprs);
	consider_parallel = joinrel->consider_parallel &&
		(max_parallel_workers_per_gather > 0);
	quals = (List *) parse->jointree->quals;

	/* Plan and attach each eligible top-level multi-relation OR within budget */
	foreach(lc, quals)
	{
		Node	   *qual = (Node *) lfirst(lc);
		BoolExpr   *or_expr;
		List	   *common_quals = NIL;
		List	   *cand_arms;
		ListCell   *lc2;
		int			num_disjuncts;
		int			num_arms;

		if (remaining_budget < 2)
			break;

		if (!is_orclause(qual))
			continue;

		or_expr = (BoolExpr *) qual;
		num_disjuncts = list_length(or_expr->args);
		if (num_disjuncts < 2)
			continue;

		if (!is_multirel_clause(root, parse, qual))
			continue;

		/*
		 * Cap arms to remaining_budget, fusing trailing disjuncts into the
		 * final residual arm when num_disjuncts > remaining_budget.
		 */
		num_arms = Min(num_disjuncts, remaining_budget);
		remaining_budget -= num_arms;

		foreach(lc2, quals)
		{
			if (lc2 != lc)
				common_quals = lappend(common_quals, lfirst(lc2));
		}

		cand_arms = plan_or_expansion_candidate(root, or_state, common_quals,
												or_expr->args, num_arms);
		if (cand_arms != NIL &&
			attach_or_expansion_candidate(root, joinrel, cand_arms,
										  nattrs, consider_parallel))
			added_any = true;
	}

	/* Refigure which is the cheapest path for the joinrel */
	if (added_any)
		set_cheapest(joinrel);
}
