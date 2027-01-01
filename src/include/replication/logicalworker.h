/*-------------------------------------------------------------------------
 *
 * logicalworker.h
 *	  Exports for logical replication workers.
 *
 * Portions Copyright (c) 2016-2026, PostgreSQL Global Development Group
 *
 * src/include/replication/logicalworker.h
 *
 *-------------------------------------------------------------------------
 */
#ifndef LOGICALWORKER_H
#define LOGICALWORKER_H

#include <signal.h>

extern PGDLLIMPORT volatile sig_atomic_t ParallelApplyMessagePending;

/*
 * Forward-declared so that this header, which is included by several files
 * unrelated to logical replication, does not have to include logicalproto.h.
 * A handler that dereferences the struct must include that header itself.
 */
struct LogicalRepMessageData;

/*
 * Hook for extensions to handle logical decoding messages (see
 * pg_logical_emit_message()) received from the publisher. Called only when
 * the subscription has the "messages" option enabled; the apply worker
 * refuses to start when the option is enabled but no handler is installed.
 *
 * The handler runs in the apply worker, inside a transaction, with an active
 * snapshot pushed and an empty search_path. A transactional message is
 * handled like any other change of its remote transaction: the handler's
 * work is part of that transaction, and the message is applied when the
 * transaction is, which for a streamed or prepared transaction is before it
 * commits. A non-transactional message belongs to no transaction and is
 * committed as a transaction of its own.
 *
 * A handler whose work is confined to the database sees each message take
 * effect once: that work commits with the transaction that applied the
 * message, or is lost with it when the transaction fails or the subscriber
 * crashes before the commit is durable, in which case the message is
 * delivered again. A handler that acts outside the database must be prepared
 * to run more than once for the same message, and out of commit order.
 *
 * The payload is an arbitrary string of bytes, transmitted without character
 * set conversion. It may contain embedded nulls and bytes that are invalid in
 * the subscriber's encoding; the WAL record doesn't distinguish the text and
 * bytea forms of pg_logical_emit_message(). Its length is msg->message_size.
 * The terminating null is not part of it.
 *
 * The handler runs with the privileges of the subscription owner, on input
 * chosen by whoever called pg_logical_emit_message() on the publisher, which
 * by default any role may do. A handler that needs less privilege can switch
 * to another role with SwitchToUntrustedUser(), taking the role from its own
 * configuration rather than from the payload, and must switch back with
 * RestoreUserContext() before returning. Check the role with
 * member_can_set_role() first, as an error here loops as described below.
 *
 * An ERROR thrown by the handler restarts the apply worker, or disables the
 * subscription if disable_on_error is set, and the message is delivered again
 * after the restart. A handler therefore cannot reject a message by throwing
 * an error; a message it does not want must be ignored.
 */
typedef void (*LogicalRepMessageHandle_hook_type) (const struct LogicalRepMessageData *msg);
extern PGDLLIMPORT LogicalRepMessageHandle_hook_type LogicalRepMessageHandle_hook;

extern void ApplyWorkerMain(Datum main_arg);
extern void ParallelApplyWorkerMain(Datum main_arg);
extern void TableSyncWorkerMain(Datum main_arg);
extern void SequenceSyncWorkerMain(Datum main_arg);

extern bool IsLogicalWorker(void);
extern bool IsLogicalParallelApplyWorker(void);

extern void HandleParallelApplyMessageInterrupt(void);
extern void ProcessParallelApplyMessages(void);

extern void LogicalRepWorkersWakeupAtCommit(Oid subid);

extern void AtEOXact_LogicalRepWorkers(bool isCommit);

#endif							/* LOGICALWORKER_H */
