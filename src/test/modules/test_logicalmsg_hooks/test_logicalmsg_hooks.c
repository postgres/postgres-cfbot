/*--------------------------------------------------------------------------
 *
 * test_logicalmsg_hooks.c
 *		Code for testing LogicalRepMessageHandle_hook
 *
 * The handler logs each message and records it in the table
 * public.test_logicalmsg_log, which it creates on the first message. The log
 * line shows that the handler ran even when its work was rolled back with the
 * remote transaction. Two prefixes change the behavior: "error" makes the
 * handler throw an error after logging, and "ignore" makes it return without
 * writing anything.
 *
 * Portions Copyright (c) 1996-2026, PostgreSQL Global Development Group
 * Portions Copyright (c) 1994, Regents of the University of California
 *
 * IDENTIFICATION
 *		src/test/modules/test_logicalmsg_hooks/test_logicalmsg_hooks.c
 *
 * -------------------------------------------------------------------------
 */

#include "postgres.h"

#include "catalog/namespace.h"
#include "catalog/pg_type.h"
#include "executor/spi.h"
#include "replication/logicalproto.h"
#include "replication/logicalworker.h"
#include "utils/builtins.h"
#include "utils/lsyscache.h"
#include "utils/pg_lsn.h"

PG_MODULE_MAGIC;

#define LOG_SCHEMA	"public"
#define LOG_TABLE	"test_logicalmsg_log"
#define ERROR_PREFIX	"error"
#define IGNORE_PREFIX	"ignore"

static LogicalRepMessageHandle_hook_type prev_logical_message_handler = NULL;
static void test_logical_message_handler(const LogicalRepMessageData *msg);

/*
 * Module load callback
 */
void
_PG_init(void)
{
	prev_logical_message_handler = LogicalRepMessageHandle_hook;
	LogicalRepMessageHandle_hook = &test_logical_message_handler;
}

/*
 * Create the log table if not exists.
 */
static void
ensure_log_table_exists(void)
{
	Oid			relid;
	int			ret;

	relid = get_relname_relid(LOG_TABLE, get_namespace_oid(LOG_SCHEMA, true));
	if (OidIsValid(relid))
		return;

	SPI_connect();

	ret = SPI_execute("CREATE TABLE " LOG_SCHEMA "." LOG_TABLE
					  "(lsn pg_lsn, transactional boolean, prefix text, message_size int, message text)",
					  false, 0);
	if (ret != SPI_OK_UTILITY)
		elog(ERROR, "could not create " LOG_SCHEMA "." LOG_TABLE);

	SPI_finish();
}

static void
test_logical_message_handler(const LogicalRepMessageData *msg)
{
	Oid			argtypes[5] = {LSNOID, BOOLOID, TEXTOID, INT4OID, TEXTOID};
	Datum		values[5];
	int			ret;

	/*
	 * Give a handler installed before ours its turn, so that several
	 * extensions can act on the same message.
	 */
	if (prev_logical_message_handler)
		(*prev_logical_message_handler) (msg);

	ereport(LOG,
			(errmsg("received message: LSN %X/%08X, prefix: %s, size: %zu, transactional: %d",
					LSN_FORMAT_ARGS(msg->lsn), msg->prefix,
					msg->message_size, msg->transactional)));

	if (strcmp(msg->prefix, ERROR_PREFIX) == 0)
		elog(ERROR, "rejecting message with prefix \"%s\" as requested",
			 msg->prefix);

	if (strcmp(msg->prefix, IGNORE_PREFIX) == 0)
		return;

	ensure_log_table_exists();

	/*
	 * Pass the message as query parameters, as its contents come from the
	 * publisher. The payload is stored as text only because the test emits
	 * text messages; in general it is an arbitrary string of bytes.
	 */
	values[0] = LSNGetDatum(msg->lsn);
	values[1] = BoolGetDatum(msg->transactional);
	values[2] = CStringGetTextDatum(msg->prefix);
	values[3] = Int32GetDatum((int32) msg->message_size);
	values[4] = PointerGetDatum(cstring_to_text_with_len(msg->message,
														 msg->message_size));

	SPI_connect();

	/*
	 * The apply worker runs with an empty search_path, so the table name must
	 * be schema-qualified.
	 */
	ret = SPI_execute_with_args("INSERT INTO " LOG_SCHEMA "." LOG_TABLE
								" (lsn, transactional, prefix, message_size, message)"
								" VALUES ($1, $2, $3, $4, $5)",
								5, argtypes, values, NULL, false, 0);
	if (ret != SPI_OK_INSERT)
		elog(ERROR, "could not record logical message: SPI returned %d", ret);

	SPI_finish();
}
