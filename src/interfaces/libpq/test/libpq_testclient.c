/*
 * libpq_testclient.c
 *		A test program for the libpq public API
 *
 * Copyright (c) 2022-2026, PostgreSQL Global Development Group
 *
 * IDENTIFICATION
 *		src/interfaces/libpq/test/libpq_testclient.c
 */

#include "postgres_fe.h"

#include "libpq-fe.h"

static void
print_ssl_library(void)
{
	const char *lib = PQsslAttribute(NULL, "library");

	if (!lib)
		fprintf(stderr, "SSL is not enabled\n");
	else
		printf("%s\n", lib);
}

static void
check(bool condition, PGconn *conn, const char *description)
{
	if (!condition)
	{
		fprintf(stderr, "%s: %s\n", description, PQerrorMessage(conn));
		exit(EXIT_FAILURE);
	}
}

static PGconn *
connect_with_pinned_snapshots(const char *conninfo, const char *value)
{
	const char *keywords[] = {"dbname", "pinned_snapshots", NULL};
	const char *values[] = {conninfo, value, NULL};
	PGconn	   *conn = PQconnectdbParams(keywords, values, 1);

	check(PQstatus(conn) == CONNECTION_OK, conn, "connection failed");
	return conn;
}

static void
exec_command(PGconn *conn, const char *sql)
{
	PGresult   *res = PQexec(conn, sql);

	check(PQresultStatus(res) == PGRES_COMMAND_OK, conn, sql);
	PQclear(res);
}

static void
check_snapshot_result(PGconn *conn, ExecStatusType status, const char *value,
					  const char *sqlstate, bool release_acked)
{
	PGresult   *res = PQgetResult(conn);

	check(res != NULL && PQresultStatus(res) == status, conn, "unexpected result");
	if (value)
		check(PQntuples(res) == 1 && strcmp(PQgetvalue(res, 0, 0), value) == 0,
			  conn, "unexpected tuple");
	if (sqlstate)
		check(PQresultErrorField(res, PG_DIAG_SQLSTATE) != NULL &&
			  strcmp(PQresultErrorField(res, PG_DIAG_SQLSTATE), sqlstate) == 0,
			  conn, "unexpected SQLSTATE");
	PQclear(res);

	check(PQgetResult(conn) == NULL, conn, "extra result in snapshot exchange");
	check(PQsnapshotReleaseAcknowledged(conn) == release_acked,
		  conn, "wrong release acknowledgment");
}

static void
cancel_pinned_query(PGconn *conn, PGconn *other, uint64_t id)
{
	PGcancelConn *cancel_conn;
	char		sql[128];
	bool		sleeping = false;

	check(PQsendQueryParamsWithSnapshot(conn, "SELECT pg_sleep(30)", 0, NULL,
										NULL, NULL, NULL, 0, PGSNAP_PIN_OR_USE,
										id, 0, NULL),
		  conn, "could not send query to cancel");
	snprintf(sql, sizeof(sql),
			 "SELECT wait_event FROM pg_stat_activity WHERE pid = %d",
			 PQbackendPID(conn));
	for (int i = 0; i < 1000; i++)
	{
		PGresult   *res = PQexec(other, sql);

		check(PQresultStatus(res) == PGRES_TUPLES_OK, other, sql);
		sleeping = PQntuples(res) == 1 && strcmp(PQgetvalue(res, 0, 0), "PgSleep") == 0;
		PQclear(res);
		if (sleeping)
			break;
		pg_usleep(10000L);
	}
	check(sleeping, conn, "query did not reach Execute before cancel");
	cancel_conn = PQcancelCreate(conn);
	check(cancel_conn != NULL, conn, "could not create cancel connection");
	if (PQcancelBlocking(cancel_conn) != 1)
	{
		fprintf(stderr, "cancel failed: %s", PQcancelErrorMessage(cancel_conn));
		exit(EXIT_FAILURE);
	}
	PQcancelFinish(cancel_conn);
	check_snapshot_result(conn, PGRES_FATAL_ERROR, NULL, "57014", false);
}

static void
test_pinned_snapshots(const char *conninfo)
{
	PGconn	   *conn = connect_with_pinned_snapshots(conninfo, "on");
	PGconn	   *other = connect_with_pinned_snapshots(conninfo, "off");
	uint64_t	id = UINT64CONST(0x100000002);
	PGresult   *res;

	check(PQsupportsPinnedSnapshots(conn), conn, "extension not negotiated");
	check(!PQsupportsPinnedSnapshots(other), other, "unsolicited extension");
	check(!PQsendReleaseSnapshots(other, 1, &id), other, "release without negotiation");

	check(PQenterPipelineMode(conn), conn, "could not enter pipeline mode");
	check(!PQsendReleaseSnapshots(conn, 1, &id), conn, "release in pipeline mode");
	check(!PQsendQueryParamsWithSnapshot(conn, "SELECT 1", 0, NULL, NULL,
										 NULL, NULL, 0, PGSNAP_FRESH, 0, 0, NULL),
		  conn, "snapshot query in pipeline mode");
	check(PQexitPipelineMode(conn), conn, "could not exit pipeline mode");

	exec_command(other, "CREATE TABLE libpq_snapshot_test (id int PRIMARY KEY)");
	exec_command(other, "INSERT INTO libpq_snapshot_test VALUES (1)");
	exec_command(conn, "BEGIN");
	check(PQsendQueryParamsWithSnapshot(conn, "SELECT count(*) FROM libpq_snapshot_test",
										0, NULL, NULL, NULL, NULL, 0,
										PGSNAP_PIN_OR_USE, id, 0, NULL),
		  conn, "could not send initial pin");
	check_snapshot_result(conn, PGRES_TUPLES_OK, "1", NULL, false);

	exec_command(other, "INSERT INTO libpq_snapshot_test VALUES (2)");
	res = PQprepare(conn, "snapshot_test", "SELECT count(*) FROM libpq_snapshot_test", 0, NULL);
	check(PQresultStatus(res) == PGRES_COMMAND_OK, conn, "could not prepare snapshot query");
	PQclear(res);
	check(PQsendQueryPreparedWithSnapshot(conn, "snapshot_test", 0, NULL,
										  NULL, NULL, 0, PGSNAP_USE, id, 0, NULL),
		  conn, "could not send prepared snapshot query");
	check_snapshot_result(conn, PGRES_TUPLES_OK, "1", NULL, false);

	exec_command(conn, "SAVEPOINT before_error");
	check(PQsendQueryParamsWithSnapshot(conn, "SELECT 1 / 0", 0, NULL,
										NULL, NULL, NULL, 0, PGSNAP_FRESH, 0, 1, &id),
		  conn, "could not send failing query with release batch");
	check_snapshot_result(conn, PGRES_FATAL_ERROR, NULL, "22012", true);
	check(PQtransactionStatus(conn) == PQTRANS_INERROR, conn, "aborted transaction expected");

	check(PQsendReleaseSnapshots(conn, 1, &id), conn, "could not send release after Sync");
	check_snapshot_result(conn, PGRES_FATAL_ERROR, NULL, "25P02", false);
	exec_command(conn, "ROLLBACK TO SAVEPOINT before_error");

	check(PQsendQueryPreparedWithSnapshot(conn, "snapshot_test", 0, NULL,
										  NULL, NULL, 0, PGSNAP_USE, id, 0, NULL),
		  conn, "could not send use of released snapshot");
	check_snapshot_result(conn, PGRES_FATAL_ERROR, NULL, "42704", false);
	exec_command(conn, "ROLLBACK TO SAVEPOINT before_error");

	check(PQsendReleaseSnapshots(conn, 1, &id), conn, "could not send idempotent release");
	check_snapshot_result(conn, PGRES_COMMAND_OK, NULL, NULL, true);

	cancel_pinned_query(conn, other, id);
	exec_command(conn, "ROLLBACK TO SAVEPOINT before_error");
	check(PQsendQueryPreparedWithSnapshot(conn, "snapshot_test", 0, NULL,
										  NULL, NULL, 0, PGSNAP_USE, id, 0, NULL),
		  conn, "could not reuse pin after cancel and rollback");
	check_snapshot_result(conn, PGRES_TUPLES_OK, "2", NULL, false);
	exec_command(conn, "ROLLBACK");

	check(PQsendReleaseSnapshots(conn, 1, &id), conn, "could not send release outside transaction");
	check_snapshot_result(conn, PGRES_COMMAND_OK, NULL, NULL, true);

	PQreset(conn);
	check(PQsupportsPinnedSnapshots(conn), conn, "extension not renegotiated after reset");
	check(!PQsnapshotReleaseAcknowledged(conn), conn, "release acknowledgment survived reset");
	exec_command(other, "DROP TABLE libpq_snapshot_test");
	PQfinish(other);
	PQfinish(conn);
}

int
main(int argc, char *argv[])
{
	if ((argc > 1) && !strcmp(argv[1], "--ssl"))
	{
		print_ssl_library();
		return 0;
	}

	if (argc == 3 && strcmp(argv[1], "--pinned-snapshots") == 0)
	{
		test_pinned_snapshots(argv[2]);
		return 0;
	}

	fprintf(stderr, "usage: %s --ssl | --pinned-snapshots CONNINFO\n",
			argv[0]);
	return 1;
}
