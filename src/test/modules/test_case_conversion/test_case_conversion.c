/*-------------------------------------------------------------------------
 *
 * test_case_conversion.c
 *		Test the caller-buffer case-conversion interfaces.
 *
 * Copyright (c) 2026, PostgreSQL Global Development Group
 *
 * IDENTIFICATION
 *		src/test/modules/test_case_conversion/test_case_conversion.c
 *
 *-------------------------------------------------------------------------
 */

#include "postgres.h"

#include "fmgr.h"
#include "varatt.h"
#include "utils/formatting.h"

PG_MODULE_MAGIC;

typedef size_t (*case_conversion_func) (char *dst, size_t dstsize,
											const char *src, size_t srclen,
											Oid collid);

static void
check_case_conversion(case_conversion_func convert, Oid collid,
					  const char *src, size_t srclen,
					  const char *expected, size_t result_len,
					  const char *name)
{
	char	   *dst = palloc(result_len + 1);
	size_t		len;

	/* An undersized destination must report the required length. */
	len = convert(dst, result_len - 1, src, srclen, collid);
	if (len != result_len)
		ereport(ERROR,
				(errmsg("%s returned wrong length for undersized destination", name)));

	/* An exactly-sized destination contains result bytes but no NUL. */
	dst[result_len] = '!';
	len = convert(dst, result_len, src, srclen, collid);
	if (len != result_len || memcmp(dst, expected, result_len) != 0 ||
		dst[result_len] != '!')
		ereport(ERROR,
				(errmsg("%s wrote incorrect exact-size output", name)));

	/* Spare capacity permits a trailing NUL. */
	len = convert(dst, result_len + 1, src, srclen, collid);
	if (len != result_len || memcmp(dst, expected, result_len) != 0 ||
		dst[result_len] != '\0')
		ereport(ERROR,
				(errmsg("%s wrote incorrect spare-capacity output", name)));

	pfree(dst);
}

PG_FUNCTION_INFO_V1(test_case_conversion_buffers);

Datum
test_case_conversion_buffers(PG_FUNCTION_ARGS)
{
	text	   *input = PG_GETARG_TEXT_PP(0);
	text	   *lower_expected = PG_GETARG_TEXT_PP(1);
	text	   *upper_expected = PG_GETARG_TEXT_PP(2);
	const char *src = VARDATA_ANY(input);
	size_t		srclen = VARSIZE_ANY_EXHDR(input);
	const char *lower = VARDATA_ANY(lower_expected);
	size_t		lower_len = VARSIZE_ANY_EXHDR(lower_expected);
	const char *upper = VARDATA_ANY(upper_expected);
	size_t		upper_len = VARSIZE_ANY_EXHDR(upper_expected);
	Oid			collid = PG_GET_COLLATION();

	if (!OidIsValid(collid))
		ereport(ERROR,
				(errmsg("test_case_conversion_buffers requires a collation")));

	check_case_conversion(str_tolower_buf, collid, src, srclen, lower, lower_len,
					  "str_tolower_buf");
	check_case_conversion(str_toupper_buf, collid, src, srclen, upper, upper_len,
					  "str_toupper_buf");

	PG_RETURN_VOID();
}
