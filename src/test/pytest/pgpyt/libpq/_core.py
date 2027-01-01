# Copyright (c) 2025, PostgreSQL Global Development Group

"""
Friendly connection and result wrappers over libpq.

Libpq is the loaded library, which connects to servers. PGconn and PGresult
wrap the raw libpq handles from the _bindings module and turn them into an
easy to use API. The ctypes bindings live in _bindings,
value conversion in _conversions, and the server-message warning categories
in messages; this module ties them together.
"""

from __future__ import annotations

import contextlib
import ctypes
import os
import platform
import sys
import warnings
from concurrent.futures import Future, ThreadPoolExecutor
from typing import Any, NamedTuple, NoReturn

from ._bindings import (
    _NOTICE_RECEIVER,
    ConnectionStatus,
    DiagField,
    ExecStatus,
    TransactionStatus,
    _declare_prototypes,
    _extract_diag_fields,
    _PGcancel,
    _PGcancelConn,
    _PGconn,
    _PGresult,
)
from ._conversions import _build_params, _convert_pg_value, simplify_query_results
from .errors import (
    LibpqError,
    PostgresDebug,
    PostgresDiagnostics,
    PostgresInfo,
    PostgresLog,
    PostgresMessage,
    PostgresNotice,
    PostgresWarning,
    UnconsumedResultError,
    add_notes,
    diagnostic_notes,
)


# A LISTEN/NOTIFY notification, as returned by PGconn.notifies().
class Notify(NamedTuple):
    channel: str
    pid: int
    payload: str


class PGresult(contextlib.AbstractContextManager):
    """Wraps a raw _PGresult_p with a more friendly interface."""

    def __init__(self, lib: Libpq, res: ctypes._Pointer[_PGresult]):
        self._lib = lib
        # Cleared to None by close() once the result has been freed.
        self._res: ctypes._Pointer[_PGresult] | None = res

    def __exit__(self, *exc: object) -> None:
        self.close()

    def __del__(self) -> None:
        """Free the result, as a fallback: the with blocks that use results
        already free them."""
        self.close()

    def close(self) -> None:
        """Free the result (PQclear). Idempotent."""
        if self._res is not None:
            self._lib.PQclear(self._res)
            self._res = None

    def status(self) -> ExecStatus:
        return ExecStatus(self._lib.PQresultStatus(self._res))

    def error_message(self) -> str:
        """Returns the error message associated with this result."""
        msg = self._lib.PQresultErrorMessage(self._res)
        return msg.decode() if msg else ""

    def raise_error(self) -> NoReturn:
        """
        Raises LibpqError with diagnostic information from the result.
        """
        __tracebackhide__ = True  # Don't show in pytest stack traces
        if not self._res:
            raise LibpqError("query failed: out of memory or connection lost")

        fields = _extract_diag_fields(self._lib, self._res)
        raise LibpqError(fields["primary"] or self.error_message(), **fields)

    def fetch_all(self) -> list[tuple[Any, ...]]:
        """
        Fetch all rows and convert to Python types.
        Returns a list of tuples, with values converted based on their PostgreSQL type.
        """
        nrows = self._lib.PQntuples(self._res)
        ncols = self._lib.PQnfields(self._res)

        # Get type OIDs for each column
        type_oids = [self._lib.PQftype(self._res, col) for col in range(ncols)]

        results = []
        for row in range(nrows):
            row_data = []
            for col in range(ncols):
                if self._lib.PQgetisnull(self._res, row, col):
                    row_data.append(None)
                else:
                    value = self._lib.PQgetvalue(self._res, row, col).decode()
                    row_data.append(_convert_pg_value(value, type_oids[col]))
            results.append(tuple(row_data))

        return results


class PGcancel(contextlib.AbstractContextManager):
    """Sends cancel requests for the query running on a connection, using
    libpq's PGcancel. Usable from another thread while that connection is
    busy, and after it was closed. Create it with PGconn.get_cancel(). It's
    freed when it's garbage collected, or earlier by close().

    PGcancelConn has the same interface. This older API remains for libpq
    before 17, which doesn't have that."""

    def __init__(self, lib: Libpq, conn: ctypes._Pointer[_PGconn]):
        self._lib = lib
        # Cleared to None by close() once it has been freed.
        self._cancel: ctypes._Pointer[_PGcancel] | None = lib.PQgetCancel(conn)

    def __exit__(self, *exc: object) -> None:
        self.close()

    def __del__(self) -> None:
        """Free the cancel object. Safe at any time, since it only holds
        memory."""
        self.close()

    def close(self) -> None:
        """Free the cancel object. Idempotent."""
        if self._cancel is not None:
            self._lib.PQfreeCancel(self._cancel)
            self._cancel = None

    def cancel(self) -> None:
        """Send a cancel request and wait until the server received it. It
        can be called again for a later query. Raises LibpqError if the
        request couldn't be sent."""
        if self._cancel is None:
            raise LibpqError("could not send cancel request: connection is closed")
        errbuf = ctypes.create_string_buffer(256)
        if not self._lib.PQcancel(self._cancel, errbuf, len(errbuf)):
            raise LibpqError(f"could not send cancel request: {errbuf.value.decode()}")


class PGcancelConn(contextlib.AbstractContextManager):
    """Sends cancel requests for the query running on a connection, using
    libpq's PGcancelConn, which is new in libpq 17. Usable from another thread
    while that connection is busy, and after it was closed. Create it with
    PGconn.cancel_conn(). It's freed when it's garbage collected, or earlier
    by close().

    It has the same interface as PGcancel. Unlike that, it can send the
    request encrypted, like the connection itself."""

    def __init__(self, lib: Libpq, conn: ctypes._Pointer[_PGconn]):
        self._lib = lib
        # Cleared to None by close() once it has been freed.
        self._cancel: ctypes._Pointer[_PGcancelConn] | None = lib.PQcancelCreate(conn)

    def __exit__(self, *exc: object) -> None:
        self.close()

    def __del__(self) -> None:
        """Free the cancel object. Safe at any time, since closing a cancel
        connection sends nothing."""
        self.close()

    def close(self) -> None:
        """Free the cancel object. Idempotent."""
        if self._cancel is not None:
            self._lib.PQcancelFinish(self._cancel)
            self._cancel = None

    def cancel(self) -> None:
        """Send a cancel request and wait until the server received it. It
        can be called again for a later query. Raises LibpqError if the
        request couldn't be sent."""
        if self._cancel is None:
            raise LibpqError("could not send cancel request: connection is closed")
        sent = self._lib.PQcancelBlocking(self._cancel)
        msg = self._lib.PQcancelErrorMessage(self._cancel).decode()
        # Otherwise it can't send another request.
        self._lib.PQcancelReset(self._cancel)
        if not sent:
            raise LibpqError(f"could not send cancel request: {msg}")


def _caller_location() -> str:
    """file:line of the code that called into the test framework, i.e. the
    test (or test helper) line that started a background query."""
    frame = sys._getframe(1)
    while frame is not None:
        package = frame.f_globals.get("__name__", "").partition(".")[0]
        if package != "pgpyt":
            return f"{os.path.basename(frame.f_code.co_filename)}:{frame.f_lineno}"
        frame = frame.f_back
    return "an unknown location"


class _MustConsumeFuture(Future):
    """The Future returned by ``PGconn.background_sql()``.

    A plain ``concurrent.futures.Future`` silently drops an exception that
    nobody retrieves, which would let a background query fail unnoticed. This
    subclass records whether ``result()``/``exception()`` was called, so that
    ``PGconn.close()`` can turn a forgotten ``.result()`` into a visible test
    failure instead of a silent pass.

    ``origin`` are exception notes saying what the query is and where the
    test started it, for errors about the future.
    """

    def __init__(self, origin: list[str]) -> None:
        super().__init__()
        self.consumed = False
        self.origin = origin
        # Server messages of a successful query, emitted by result().
        self.messages: list[PostgresMessage] = []

    def outcome(self) -> list[str]:
        """Exception notes saying how the finished query ended, without
        marking the future consumed."""
        exc = Future.exception(self, timeout=0)
        if exc is None:
            return [f"it returned: {Future.result(self, timeout=0)!r}"]
        notes = [f"it failed with: {type(exc).__name__}: {exc}"]
        if isinstance(exc, PostgresDiagnostics):
            notes += diagnostic_notes(exc)
        return notes

    def result(self, timeout: float | None = None) -> Any:
        __tracebackhide__ = True  # Don't show in pytest stack traces
        # Set before waiting: if the wait times out, the TimeoutError already
        # fails the test, so close() shouldn't add a "never consumed" error.
        self.consumed = True
        try:
            value = super().result(timeout)
        except BaseException as e:
            # Its traceback runs through concurrent.futures internals and the
            # worker thread's query code, none of which tells anything about
            # the test, and the stdlib frames can't be hidden like ours. So
            # make it start at the test's .result() call instead.
            raise e.with_traceback(None)

        # Here rather than in the worker thread, so that pytest.warns() and
        # warnings configured as errors work like for sql().
        messages, self.messages = self.messages, []
        for message in messages:
            warnings.warn(message)
        return value

    def exception(self, timeout: float | None = None) -> BaseException | None:
        self.consumed = True
        return super().exception(timeout)


class PGconn(contextlib.AbstractContextManager):
    """
    Wraps a raw _PGconn_p with a more friendly interface. This is just a
    stub; it's expected to grow.
    """

    def __init__(
        self,
        lib: Libpq,
        handle: ctypes._Pointer[_PGconn],
    ):
        self._lib = lib
        # Cleared to None by close() once the connection has been finished.
        self._handle: ctypes._Pointer[_PGconn] | None = handle

        # background_sql() machinery. A single libpq connection must never be
        # driven by two threads at once, so background queries run on one
        # worker thread (created lazily on first use), one after the other.
        # ``_pending`` are their futures, in the order they were queued.
        self._executor: ThreadPoolExecutor | None = None
        self._pending: list[_MustConsumeFuture] = []

        # Created now, because once there's a query to cancel, the worker
        # thread is using the connection.
        self._canceller: PGcancelConn | PGcancel = (
            self.cancel_conn() if lib.version >= 170000 else self.get_cancel()
        )

        # Sequence for prepare()'s generated __p{n} statement names.
        self._prepared_seq = 0

        # Surface NOTICE/WARNING messages as Python warnings so tests can
        # assert on them with pytest.warns(...). The callback object must stay
        # alive as long as the connection, or ctypes frees it and libpq calls
        # into freed memory.
        self._notice_cb = _NOTICE_RECEIVER(self._receive_notice)
        self._lib.PQsetNoticeReceiver(self._handle, self._notice_cb, None)

        # The callback only collects the messages: an exception raised inside
        # a ctypes callback is swallowed, so emitting them there would make
        # warnings that are configured to be errors not fail anything. They're
        # emitted once the query returns, see _emit_messages().
        self._messages: list[PostgresMessage] = []

        # Set while the worker thread runs a background query, whose messages
        # are emitted by its future's result() instead, in the test's thread.
        self._defer_messages = False

    def _emit_messages(self, error: BaseException | None = None) -> None:
        """Emit the messages the server sent during the last query as Python
        warnings. If that query failed with ``error``, a message that would
        itself be raised (an unexpected WARNING) is added to that error as a
        note instead, so it doesn't hide the real failure."""
        __tracebackhide__ = True  # Don't show in pytest stack traces
        if self._defer_messages:
            return
        messages, self._messages = self._messages, []
        for message in messages:
            if error is None:
                warnings.warn(message)
                continue
            try:
                warnings.warn(message)
            except PostgresMessage:
                add_notes(
                    error,
                    [f"server sent before the error: {message.severity}:  {message}"],
                )

    def _receive_notice(
        self, _arg: int | None, res: ctypes._Pointer[_PGresult]
    ) -> None:
        severity = self._lib.PQresultErrorField(
            res, int(DiagField.SEVERITY_NONLOCALIZED)
        )
        message = self._lib.PQresultErrorMessage(res)
        category = {
            b"WARNING": PostgresWarning,
            b"NOTICE": PostgresNotice,
            b"INFO": PostgresInfo,
            b"LOG": PostgresLog,
            b"DEBUG": PostgresDebug,
        }.get(severity, PostgresMessage)
        # Passing a constructed warning instance (rather than string +
        # category) makes warnings.warn use its type as the category, and lets
        # us attach the same diagnostic fields a LibpqError carries.
        fields = _extract_diag_fields(self._lib, res)
        text = fields["primary"] or message.decode().rstrip("\n")
        self._messages.append(category(text, **fields))

    def __exit__(self, *exc: object) -> None:
        # When another exception is already propagating, that is the real
        # failure: abandon any pending background query rather than raising
        # close()'s own "result never consumed" error on top of it.
        if exc[0] is not None:
            self._pending = []
        self.close()

    def __del__(self, _warn: Any = warnings.warn) -> None:
        """Warn about a connection that wasn't closed, like Python does for
        files.

        It isn't closed here: PQfinish() sends a Terminate message, so a
        forked child would end its parent's session, and when the server sees
        the session end shouldn't depend on garbage collection.

        _warn is bound as a default argument, like in the stdlib, because
        module globals may be gone at interpreter shutdown.
        """
        if self._handle is not None:
            _warn(
                "PGconn was garbage collected while still open; close it, "
                "e.g. by using it as a context manager",
                ResourceWarning,
            )

    def close(self) -> None:
        """Close the connection (PQfinish). Idempotent.

        Closing with an unconsumed background_sql() future raises a
        RuntimeError."""

        # No _check_done() here: a consumed future may still be running if its
        # .result() timed out, and that TimeoutError is the real failure. The
        # executor shutdown below waits for the query instead.
        self._check_consumed()

        # A query whose .result() timed out may still be running, e.g.
        # waiting for a lock that's only released later in the teardown, so
        # cancel it instead of waiting for it forever.
        if any(not f.done() for f in self._pending):
            try:
                self.cancel()
            except LibpqError as e:
                # The shutdown below then waits for the query, which might
                # hang, so make it visible why.
                warnings.warn(f"could not cancel background query: {e}")
        self._pending = []

        if self._executor is not None:
            self._executor.shutdown(wait=True)
            self._executor = None
        self._canceller.close()

        self._close_impl()

    def cancel(self) -> None:
        """Cancel the background query running on this connection, e.g. one
        blocked on a lock. Its future then raises the cancellation error.
        Raises LibpqError if the cancel request couldn't be sent."""
        self._canceller.cancel()

    def cancel_conn(self) -> PGcancelConn:
        """Create a PGcancelConn for this connection (PQcancelCreate). Needs
        libpq 17 or later.

        It reads the connection's state, so call it while no other thread
        uses the connection, e.g. before starting the query to cancel.
        """
        if self._handle is None:
            raise LibpqError("connection is closed")
        if self._lib.version < 170000:
            raise LibpqError("PGcancelConn needs libpq 17 or later")
        return PGcancelConn(self._lib, self._handle)

    def get_cancel(self) -> PGcancel:
        """Create a PGcancel for this connection (PQgetCancel).

        It reads the connection's state, so call it while no other thread
        uses the connection, e.g. before starting the query to cancel.
        """
        if self._handle is None:
            raise LibpqError("connection is closed")
        return PGcancel(self._lib, self._handle)

    def _close_impl(self) -> None:
        """Release the libpq handle (PQfinish), without close()'s pending
        guard or executor shutdown. Idempotent; also called directly by the
        background_sql(close_when_done=True) worker, which cannot go through
        close() (see background_sql)."""
        if self._handle is not None:
            self._lib.PQfinish(self._handle)
            self._handle = None

    def transaction_status(self) -> TransactionStatus:
        """The session's transaction status as libpq last saw it
        (PQtransactionStatus), e.g. ``TransactionStatus.INTRANS`` inside a transaction
        block. Costs no round trip to the server."""
        return TransactionStatus(self._lib.PQtransactionStatus(self._handle))

    def is_idle(self) -> bool:
        """Whether a query can run on this connection right now, outside of
        any transaction block: no background query is pending (finished and
        consumed), and the session isn't inside a transaction block."""
        if any(not (f.consumed and f.done()) for f in self._pending):
            return False
        return self.transaction_status() == TransactionStatus.IDLE

    def close_portal(self, name: str) -> None:
        """
        Close a portal, releasing its snapshot. Pass ``""`` for the unnamed
        portal — the one sql()/sql_batch() statements bind.

        Inside an open transaction the unnamed portal survives until the next
        statement, keeping its snapshot registered and the backend's xmin set.
        Call this when a test needs an idle-in-transaction session holding an
        XID but no snapshot — e.g. one that CREATE INDEX CONCURRENTLY's
        WaitForOlderSnapshots must NOT wait for.
        """
        __tracebackhide__ = True  # Don't show in pytest stack traces
        self._check_pending()

        # There's no SQL fallback: CLOSE can't reach the unnamed portal.
        if self._lib.version < 170000:
            raise NotImplementedError("close_portal() requires libpq 17 or later")
        res = self._lib.PQclosePortal(self._handle, name.encode())
        with PGresult(self._lib, res) as result:
            self._result_or_raise(result)

    def sql(self, query: str, *params: Any, simplify_result: bool = True) -> Any:
        """
        Runs ``query`` through the extended query protocol (an unnamed Parse/
        Bind/Execute), the same path real client drivers use, and raises an
        exception if it fails. Any ``params`` are bound to the query's
        ``$1, $2, ...`` placeholders in text format, the libpq equivalent of
        psql's ``<query> \\bind <params> \\g``.

        Returns the query results with automatic type conversion and simplification.
        For commands that don't return data (INSERT, UPDATE, etc.), returns None.

        Examples:
        - SELECT 1 -> 1
        - SELECT 1, 2 -> (1, 2)
        - SELECT * FROM generate_series(1, 3) -> [1, 2, 3]
        - SELECT * FROM (VALUES (1, 'a'), (2, 'b')) t -> [(1, 'a'), (2, 'b')]
        - CREATE TABLE ... -> None
        - INSERT INTO ... -> None

        Pass ``simplify_result=False`` to always get a list of row tuples, with
        no unwrapping and an empty list rather than None. That is what you want
        when the row count is part of what the test is checking, or varies:
        otherwise the caller has to undo the simplification to tell one row from
        one column from no rows at all.

        - SELECT 1 -> [(1,)]
        - SELECT * FROM generate_series(1, 3) -> [(1,), (2,), (3,)]
        - SELECT WHERE false -> []
        - CREATE TABLE ... -> [] (still nothing to return)
        """
        __tracebackhide__ = True  # Don't show in pytest stack traces
        self._check_pending()
        return self._sql_impl(query, *params, simplify_result=simplify_result)

    def _sql_impl(self, query: str, *params: Any, simplify_result: bool = True) -> Any:
        """The actual PQexecParams call behind sql()/background_sql()."""
        __tracebackhide__ = True  # Don't show in pytest stack traces
        self._check_client_encoding()
        nparams, types, values = _build_params(params)
        res = self._lib.PQexecParams(
            self._handle, query.encode(), nparams, types, values, None, None, 0
        )
        with PGresult(self._lib, res) as result:
            return self._result_or_raise(result, simplify_result=simplify_result)

    def _check_pending(self) -> None:
        """Guard run before anything else touches the connection: raises until
        every background_sql() future has finished and been consumed via
        result()/exception()."""
        __tracebackhide__ = True  # Don't show in pytest stack traces
        self._check_consumed()
        self._check_done()
        self._pending = []

    def _check_consumed(self) -> None:
        """Raises if a background_sql() future was never passed to
        result()/exception(). This catches a test that forgot to look at the
        outcome, which would let an error slip by unnoticed."""
        __tracebackhide__ = True  # Don't show in pytest stack traces
        for fut in self._pending:
            if fut.consumed:
                continue
            err = UnconsumedResultError(
                "the result of a background query was never consumed; call "
                ".result() on its future before using the connection again"
            )
            notes = fut.origin
            if fut.done():
                notes = notes + fut.outcome()
            add_notes(err, notes)
            raise err

    def _check_done(self) -> None:
        """Raises while a consumed background_sql() query is still running,
        i.e. its .result(timeout=...) gave up waiting. The connection is still
        busy then: a second libpq call would race the worker thread."""
        __tracebackhide__ = True  # Don't show in pytest stack traces
        for fut in self._pending:
            if fut.done():
                continue
            err = UnconsumedResultError(
                "the connection is still busy with a background query whose "
                ".result() timed out; wait for it to finish before using the "
                "connection again"
            )
            add_notes(err, fut.origin)
            raise err

    def background_sql(
        self,
        query: str,
        *params: Any,
        close_when_done: bool = False,
        simplify_result: bool = True,
    ) -> Future[Any]:
        """Dispatch a query that is expected to *block* (on a lock, an
        injection point, ...) and return an already-running Future. The test
        can carry on (e.g. confirm the wait with
        ``PostgresServer.wait_for_event()``, then release it) and collect the
        outcome with ``.result()``, which re-raises any LibpqError.

        The query runs on a worker thread over this same connection rather
        than in a separate process, so the session state it builds up
        (transactions, locks, session-local settings) is visible to later
        calls on this connection. Calling it again before the earlier future
        is done queues the new query behind it, like the statements of a psql
        script. If a query fails, the ones queued after it are skipped (like
        psql's ON_ERROR_STOP) and their futures raise an error saying so. All
        futures must be consumed before the connection is used for anything
        else, or _check_pending() raises.

        With ``close_when_done=True`` the worker thread finishes the
        connection (PQfinish) as soon as the query completes, for callers that
        dispatch on a throwaway connection (see
        ``PostgresServer.background_sql_oneshot``). The worker cannot go
        through close() for this — close() rejects an unconsumed future and
        would join the worker's own thread — so it releases the handle
        directly; the must-consume guard still fires at teardown.

        ``simplify_result`` works as it does for ``sql()``: pass False when the
        future's result is a row set whose length matters, so it arrives as a
        list of tuples rather than being unwrapped."""
        return self._dispatch_background(
            lambda: self._sql_impl(query, *params, simplify_result=simplify_result),
            f"query: {query.strip()}",
            close_when_done=close_when_done,
        )

    def _dispatch_background(
        self, work: Any, description: str, *, close_when_done: bool = False
    ) -> Future[Any]:
        """Queue ``work`` (a no-argument callable issuing exactly one query on
        this connection) on the worker thread, with the pending-query
        bookkeeping shared by background_sql() and
        PreparedStatement.background_exec()."""
        __tracebackhide__ = True  # Don't show in pytest stack traces
        # Forget earlier queries that are fully dealt with, so this one is
        # only queued behind ones that still need attention.
        self._pending = [f for f in self._pending if not (f.consumed and f.done())]
        if self._executor is None:
            self._executor = ThreadPoolExecutor(max_workers=1)
        fut = _MustConsumeFuture([description, f"started at: {_caller_location()}"])
        previous = self._pending[-1] if self._pending else None

        def run():
            if not fut.set_running_or_notify_cancel():
                return
            # The single worker thread runs these in order, so previous has
            # finished by now. A cancelled one never ran, so it didn't fail.
            if (
                previous is not None
                and not previous.cancelled()
                and Future.exception(previous, timeout=0)
            ):
                err = RuntimeError(
                    "not run, because a background query queued before it on "
                    "the same connection failed"
                )
            elif self._handle is None:
                err = RuntimeError(
                    "not run, because a background query queued before it "
                    "closed the connection (close_when_done=True)"
                )
            else:
                err = None
            if err is not None:
                # Nothing new to report about the earlier query, so don't make
                # the test consume this future too.
                fut.consumed = True
                if previous is not None:
                    add_notes(err, previous.origin)
                fut.set_exception(err)
                if close_when_done:
                    self._close_impl()
                return
            self._defer_messages = True
            try:
                value = work()
            except BaseException as e:
                self._defer_messages = False
                self._emit_messages(e)
                fut.set_exception(e)
            else:
                fut.messages, self._messages = self._messages, []
                self._defer_messages = False
                fut.set_result(value)
            finally:
                if close_when_done:
                    self._close_impl()

        self._executor.submit(run)
        self._pending.append(fut)
        return fut

    def sql_batch(self, *queries: str) -> list[Any]:
        """
        Runs each of ``queries`` through the extended query protocol, exactly
        like consecutive sql() calls, and returns a list with every statement's
        simplified result.

        Raises on the first failing statement; earlier statements stay
        executed (and committed).
        """
        __tracebackhide__ = True  # Don't show in pytest stack traces
        self._check_pending()
        return [self._sql_impl(query) for query in queries]

    def notifies(self) -> list[Notify]:
        """
        Return and consume all pending LISTEN/NOTIFY notifications, each a
        ``Notify(channel, pid, payload)``.

        Input is consumed first (``PQconsumeInput``) so notifications already
        waiting on the socket are picked up. A LISTENing session only receives
        notifications once its transaction ends, so call this after the
        relevant command — and poll, since they may arrive slightly after the
        command's own result.
        """
        self._check_pending()
        self._lib.PQconsumeInput(self._handle)
        out = []
        while True:
            n = self._lib.PQnotifies(self._handle)
            if not n:
                break
            c = n.contents
            out.append(Notify(c.relname.decode(), c.be_pid, c.extra.decode()))
            self._lib.PQfreemem(n)
        self._emit_messages()
        return out

    def _finish_copy(self) -> None:
        """After a COPY's final result, read the NULL from PQgetResult() that
        signals ReadyForQuery. PQexecParams() does this itself for other
        commands, but returns as soon as a COPY starts, leaving the transfer
        and its final result to us, see
        https://www.postgresql.org/docs/devel/libpq-copy.html

        The next query would read that NULL too, but until then
        PQtransactionStatus() keeps reporting PQTRANS_ACTIVE, so is_idle()
        would be false."""
        extra = self._lib.PQgetResult(self._handle)
        with PGresult(self._lib, extra):
            if extra:
                # NOTE: This assumes that queries are only sent using the
                # extended protocol, which only allows one statement per
                # query. When we add support for the simple protocol, we
                # should rethink this. So for now we raise instead of silently
                # dropping the results of the statements after it.
                raise LibpqError("unexpected extra result after COPY")

    def _check_client_encoding(self) -> None:
        """All text is encoded and decoded as UTF-8, so any other
        client_encoding would make the server misread what's sent, and give
        wrong text or a UnicodeDecodeError for what it sends back."""
        encoding_id = self._lib.PQclientEncoding(self._handle)
        # A broken connection has none, and its actual error comes from libpq.
        if encoding_id == -1:
            return
        encoding = self._lib.pg_encoding_to_char(encoding_id).decode()
        if encoding != "UTF8":
            raise NotImplementedError(
                f"client_encoding {encoding} is not supported, only UTF8"
            )

    def _result_or_raise(self, res: PGresult, *, simplify_result: bool = True) -> Any:
        """Turn a PGresult into a Python value, raising LibpqError on any error
        status. Shared by sql() and the extended-protocol helpers. With
        ``simplify_result=False`` the rows are returned as-is, so callers that
        care about the row count don't have to guess whether a bare value means
        one row, one column, or none."""
        __tracebackhide__ = True  # Don't show in pytest stack traces
        # Before decoding anything, also for the result of a query that
        # changed client_encoding.
        self._check_client_encoding()
        try:
            value = self._result_value(res, simplify_result=simplify_result)
        except LibpqError as e:
            self._emit_messages(e)
            raise
        self._emit_messages()
        return value

    def _result_value(self, res: PGresult, *, simplify_result: bool) -> Any:
        """The part of _result_or_raise() that turns the result into a value
        or raises its error."""
        __tracebackhide__ = True  # Don't show in pytest stack traces
        if not res._res:
            # No result at all, e.g. on a lost connection. The reason is only
            # in the connection's error message.
            msg = self._lib.PQerrorMessage(self._handle).decode()
            raise LibpqError(msg or "query failed without an error message")
        status = res.status()
        # Like psql, take an empty query (e.g. only a comment) as a command
        # without a result.
        if status in (ExecStatus.COMMAND_OK, ExecStatus.EMPTY_QUERY):
            return None if simplify_result else []
        if status == ExecStatus.TUPLES_OK:
            rows = res.fetch_all()
            return simplify_query_results(rows) if simplify_result else rows
        if status == ExecStatus.COPY_OUT:
            # Drain the COPY OUT stream. An error raised mid-copy surfaces as
            # PQgetCopyData returning -2 with the real result coming from
            # PQgetResult, so resolve that result (raising on error) before
            # handing back the copied bytes — undecoded, since COPY can stream
            # binary data.
            chunks = []
            buf = ctypes.c_char_p()
            while True:
                # Read exactly the returned length; COPY data is not
                # guaranteed to be NUL-terminated.
                n = self._lib.PQgetCopyData(self._handle, ctypes.byref(buf), 0)
                if n <= 0:
                    break
                chunks.append(ctypes.string_at(buf, n))
                self._lib.PQfreemem(buf)
                buf = ctypes.c_char_p()
            with PGresult(self._lib, self._lib.PQgetResult(self._handle)) as result:
                # Finish the COPY before raising its error, so that the
                # connection is idle again either way.
                self._finish_copy()
                self._result_or_raise(result)
            return b"".join(chunks)
        if status == ExecStatus.COPY_IN:
            # End the COPY, so that the connection stays usable. Its result
            # is the error that we just asked for, so it's not worth showing.
            self._lib.PQputCopyEnd(self._handle, b"COPY FROM STDIN is not supported")
            self._lib.PQclear(self._lib.PQgetResult(self._handle))
            self._finish_copy()
            raise NotImplementedError("COPY FROM STDIN is not supported by sql()")
        if status == ExecStatus.COPY_BOTH:
            raise NotImplementedError(
                "COPY BOTH (replication) is not supported by sql()"
            )
        res.raise_error()

    def escape_identifier(self, s: str) -> str:
        """Quote ``s`` for use as an identifier in a query
        (PQescapeIdentifier), e.g. ``f"DROP ROLE {conn.escape_identifier(r)}"``.
        """
        return self._escape(self._lib.PQescapeIdentifier, s)

    def escape_literal(self, s: str) -> str:
        """Quote ``s`` for use as a string literal in a query
        (PQescapeLiteral). Only needed where a parameter can't be used, e.g. in
        utility statements like ``ALTER SYSTEM`` or ``CREATE ROLE ... PASSWORD``.
        """
        return self._escape(self._lib.PQescapeLiteral, s)

    def _escape(self, func: Any, s: str) -> str:
        __tracebackhide__ = True  # Don't show in pytest stack traces
        self._check_pending()
        self._check_client_encoding()
        raw = s.encode()
        ptr = func(self._handle, raw, len(raw))
        if not ptr:
            raise LibpqError(self._lib.PQerrorMessage(self._handle).decode())
        try:
            return ctypes.string_at(ptr).decode()
        finally:
            self._lib.PQfreemem(ptr)

    def prepare(self, query: str, *, name: str | None = None) -> PreparedStatement:
        """
        Parse ``query`` into a named prepared statement and return a
        ``PreparedStatement`` to run it with. This is the libpq equivalent of
        psql's ``<query> \\parse <name>``.

        Pass ``name=`` only when the test cares about the statement's name
        (e.g. it appears in a log line or pg_prepared_statements); otherwise a
        connection-unique ``__p{n}`` name is generated.
        """
        __tracebackhide__ = True  # Don't show in pytest stack traces
        self._check_pending()
        if name is None:
            self._prepared_seq += 1
            name = f"__p{self._prepared_seq}"
        self._check_client_encoding()
        res = self._lib.PQprepare(self._handle, name.encode(), query.encode(), 0, None)
        with PGresult(self._lib, res) as result:
            self._result_or_raise(result)
        return PreparedStatement(self, name)

    def _exec_prepared_impl(self, name: str, *params: Any) -> Any:
        """The PQexecPrepared call behind PreparedStatement.exec()/
        background_exec(); like _sql_impl it runs without the pending guard so
        the worker thread can use it."""
        __tracebackhide__ = True  # Don't show in pytest stack traces
        self._check_client_encoding()

        # PQexecPrepared takes no paramTypes: the types were fixed at Parse.
        nparams, _types, values = _build_params(params)
        res = self._lib.PQexecPrepared(
            self._handle, name.encode(), nparams, values, None, None, 0
        )
        with PGresult(self._lib, res) as result:
            return self._result_or_raise(result)


class PreparedStatement(contextlib.AbstractContextManager):
    """A named server-side prepared statement, created by ``PGconn.prepare()``.

    Execute it with ``exec(*params)`` (or ``background_exec(*params)`` when
    the execution is expected to block), and release it with ``close()`` — or
    use it as a context manager to do that automatically. The statement lives
    on the connection that prepared it, so all methods are subject to that
    connection's single-pending-query rule.
    """

    def __init__(self, conn: PGconn, name: str):
        self._conn = conn
        self.name = name
        self._closed = False

    def exec(self, *params: Any) -> Any:
        """Bind ``params`` to the statement and execute it, returning
        simplified results like ``PGconn.sql()``. This is the libpq equivalent
        of psql's ``\\bind_named <name> <params> \\g``."""
        __tracebackhide__ = True  # Don't show in pytest stack traces
        self._conn._check_pending()
        return self._conn._exec_prepared_impl(self.name, *params)

    def background_exec(self, *params: Any) -> Future[Any]:
        """Execute the statement on the connection's worker thread and return
        a Future, with the same semantics and must-consume rule as
        ``PGconn.background_sql()``."""
        return self._conn._dispatch_background(
            lambda: self._conn._exec_prepared_impl(self.name, *params),
            f"prepared statement: {self.name}",
        )

    def close(self) -> None:
        """Release the prepared statement (the protocol-level Close message,
        like DEALLOCATE). Idempotent, and a no-op if the connection itself is
        already gone — the statement died with its session."""
        __tracebackhide__ = True  # Don't show in pytest stack traces
        if self._closed:
            return
        self._closed = True
        if self._conn._handle is None:
            return
        self._conn._check_pending()
        if self._conn._lib.version < 170000:
            # Protocol-level and SQL prepared statements share one namespace,
            # so DEALLOCATE releases this one just the same.
            self._conn.sql(f"DEALLOCATE {self._conn.escape_identifier(self.name)}")
            return
        res = self._conn._lib.PQclosePrepared(self._conn._handle, self.name.encode())
        with PGresult(self._conn._lib, res) as result:
            self._conn._result_or_raise(result)

    def __exit__(self, *exc: object) -> None:
        # Mirror PGconn.__exit__: when an exception is already propagating,
        # don't let close()'s own errors (e.g. an unconsumed background future
        # on the connection) mask it.
        if exc[0] is not None:
            self._closed = True
            return
        self.close()


def connstr(opts: dict[str, Any]) -> str:
    """
    Flattens the provided options into a libpq connection string. Values
    are converted to str and quoted/escaped as necessary.
    """
    settings: list[str] = []

    for k, v in opts.items():
        v = str(v)
        if not v:
            v = "''"
        else:
            v = v.replace("\\", "\\\\")
            v = v.replace("'", "\\'")

            # libpq ends an unquoted value at the first whitespace of any kind
            # (not just a space), so wrap in single quotes whenever the value
            # contains any whitespace.
            if any(c.isspace() for c in v):
                v = f"'{v}'"

        settings.append(f"{k}={v}")

    return " ".join(settings)


class Libpq(ctypes.CDLL):
    """The libpq of a PostgreSQL install. Its libpq functions can be called
    directly as attributes, e.g. ``lib.PQlibVersion()``."""

    def __init__(
        self, bindir: str | os.PathLike[str], libdir: str | os.PathLike[str]
    ) -> None:
        """
        Loads libpq and declares the prototypes of the functions this package
        calls.

        ``bindir`` and ``libdir`` are pg_config's values, passed in by the
        caller so this module needs no install-discovery dependency of its own.
        """
        system = platform.system()

        if system in ("Linux", "FreeBSD", "NetBSD", "OpenBSD"):
            name = "libpq.so.5"
        elif system == "Darwin":
            name = "libpq.5.dylib"
        elif system == "Windows":
            name = "libpq.dll"
        else:
            assert False, f"the libpq fixture must be updated for {system}"

        if system == "Windows":
            # On Windows, libpq.dll is confusingly in bindir, not libdir. Its
            # dependent DLLs (OpenSSL, libintl, ...) are either next to it, as
            # installers put them, or found through PATH, as in our own
            # builds. ctypes' default only searches the former and winmode=0
            # only the latter, but LOAD_WITH_ALTERED_SEARCH_PATH searches
            # both: the directory of the DLL being loaded first, and PATH
            # after the system directories.
            load_with_altered_search_path = 0x00000008
            super().__init__(
                os.path.join(bindir, name), winmode=load_with_altered_search_path
            )
        else:
            super().__init__(os.path.join(libdir, name))

        _declare_prototypes(self)

    @property
    def version(self) -> int:
        """libpq's version as an integer, e.g. 170002 (PQlibVersion)."""
        return self.PQlibVersion()

    def connect(self, **opts: Any) -> PGconn:
        """
        Connects to a server using the given libpq connection options (host,
        port, dbname, connect_timeout, ...) and returns a PGconn, which the
        caller closes, e.g. by using it as a context manager. Raises
        LibpqError if the connection fails.
        """
        # NOTE: We only support UTF8 as client_encoding for now, so all text is
        # encoded and decoded as UTF-8. The server converts from and to the
        # database's encoding.
        opts.setdefault("client_encoding", "UTF8")
        conn_p = self.PQconnectdb(connstr(opts).encode())

        if self.PQstatus(conn_p) != ConnectionStatus.OK:
            error_msg = self.PQerrorMessage(conn_p).decode()
            self.PQfinish(conn_p)
            raise LibpqError(error_msg)

        return PGconn(self, conn_p)
