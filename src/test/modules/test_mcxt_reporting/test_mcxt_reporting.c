/*--------------------------------------------------------------------------
 *
 * test_mcxt_reporting.c
 *		Code to set up a custom memory contexts to query for as
 *		well as injection point support code.
 *
 * Copyright (c) 2026, PostgreSQL Global Development Group
 *
 * IDENTIFICATION
 *		src/test/modules/test_mcxt_reporting/test_mcxt_reporting.c
 *
 * -------------------------------------------------------------------------
 */

#include "postgres.h"

#include "funcapi.h"
#include "utils/builtins.h"

PG_MODULE_MAGIC;

extern PGDLLEXPORT void crash(const char *name, const void *private_data, void *arg);

void
crash(const char *name, const void *private_data, void *arg)
{
	abort();
}

#define CXT_NAME "test_mcxt_context"
#define LONG_CXT_NAME \
	"ONEAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA" \
	"AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAHUNDRED" \
	"OVERFLOW"


PG_FUNCTION_INFO_V1(create_mcxt);
Datum
create_mcxt(PG_FUNCTION_ARGS)
{
	bool		allocate = PG_GETARG_BOOL(0);
	MemoryContext old_cxt;
	MemoryContext new_cxt;

	new_cxt = AllocSetContextCreate(TopMemoryContext, CXT_NAME,
									ALLOCSET_DEFAULT_SIZES);
	if (allocate)
	{
		old_cxt = MemoryContextSwitchTo(new_cxt);
		(void) pstrdup("foo");
		MemoryContextSwitchTo(old_cxt);
	}

	PG_RETURN_NULL();
}

PG_FUNCTION_INFO_V1(create_longname_mcxt);
Datum
create_longname_mcxt(PG_FUNCTION_ARGS)
{
	bool		allocate = PG_GETARG_BOOL(0);
	MemoryContext old_cxt;
	MemoryContext new_cxt;

	new_cxt = AllocSetContextCreate(TopMemoryContext, LONG_CXT_NAME,
									ALLOCSET_DEFAULT_SIZES);
	if (allocate)
	{
		old_cxt = MemoryContextSwitchTo(new_cxt);
		(void) pstrdup("foo");
		MemoryContextSwitchTo(old_cxt);
	}

	PG_RETURN_NULL();
}
