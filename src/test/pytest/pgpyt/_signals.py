# Copyright (c) 2026, PostgreSQL Global Development Group

"""Stopping the servers when the test run is interrupted.

Meson sends SIGTERM on a timeout, which by default kills Python without any
teardown, and a user sends SIGINT with Ctrl-C. The postmasters get neither,
since pg_ctl puts them in their own session, so they would keep running.
"""

from __future__ import annotations

import signal
import socket
import threading
import warnings

import pytest

from .server import stop_running_servers_immediately


class TerminatedBySignal(KeyboardInterrupt):
    """Raised on SIGTERM. pytest only stops the run, while still tearing down
    fixtures, for a KeyboardInterrupt or pytest.exit(). A SystemExit only
    fails the running test [1][2], and pytest.exit()'s exception is swallowed
    by "except Exception" [3][4].

    [1] https://github.com/pytest-dev/pytest/issues/3702
    [2] https://github.com/pytest-dev/pytest/pull/12191
    [3] https://github.com/pytest-dev/pytest/issues/12235
    [4] https://github.com/pytest-dev/pytest/pull/15442
    """


def _raise_on_sigterm(signum: int, frame: object) -> None:
    raise TerminatedBySignal("terminated by SIGTERM")


def install(config: pytest.Config) -> None:
    """Raise TerminatedBySignal on SIGTERM, and stop all servers on SIGTERM
    and SIGINT. Warns and skips what something else already uses."""
    if not _register_sigterm():
        return

    # Also lets pytest run again in the same process, e.g. through
    # pytest.main().
    config.add_cleanup(_reset_sigterm)
    wakeup = _take_wakeup_fd()
    if wakeup is None:
        return
    reader, writer = wakeup
    config.pluginmanager.register(_SignalWatcher(reader, writer))


def _register_sigterm() -> bool:
    """Make SIGTERM raise TerminatedBySignal, unless something else already
    handles it. Returns whether it did."""
    current = signal.getsignal(signal.SIGTERM)
    if current is not signal.SIG_DFL:
        warnings.warn(
            f"SIGTERM is already handled by {current!r}, so the servers keep "
            "running after a timeout"
        )
        return False
    signal.signal(signal.SIGTERM, _raise_on_sigterm)
    return True


def _reset_sigterm() -> None:
    signal.signal(signal.SIGTERM, signal.SIG_DFL)


def _take_wakeup_fd() -> tuple[socket.socket, socket.socket] | None:
    """Make a socket pair's writing end the wakeup fd and return the pair, or
    None if something else already uses the wakeup fd.

    Python writes the number of each signal it has a handler for to the
    wakeup fd, also while the main thread is blocked in C code. That includes
    SIGINT, whose default handler raises KeyboardInterrupt."""
    reader, writer = socket.socketpair()
    writer.setblocking(False)
    previous = signal.set_wakeup_fd(writer.fileno())
    if previous != -1:
        signal.set_wakeup_fd(previous)
        reader.close()
        writer.close()
        warnings.warn(
            "signal.set_wakeup_fd() is already in use, so the servers keep "
            "running after a timeout or Ctrl-C while a test hangs in libpq"
        )
        return None
    return reader, writer


class _SignalWatcher:
    """Stops all servers right away once SIGTERM or SIGINT arrives. Python
    only raises the matching exception between bytecodes, which doesn't
    happen while a test hangs in a libpq call, the usual reason for a timeout
    or a Ctrl-C. And meson kills the process soon after the SIGTERM anyway.

    Its methods are pytest hooks, through which it follows the run."""

    def __init__(self, reader: socket.socket, writer: socket.socket):
        # Kept, because the socket closes when it's garbage collected.
        self._writer = writer
        self._session: pytest.Session | None = None

        # Once a debugger was entered, Ctrl-C is how the user breaks back
        # into it, so it must not stop the servers.
        self._debugger_used = False
        self._thread = threading.Thread(target=self._run, args=(reader,), daemon=True)
        self._thread.start()

    def pytest_sessionstart(self, session: pytest.Session) -> None:
        self._session = session

    def pytest_enter_pdb(self, config: pytest.Config, pdb: object) -> None:
        self._debugger_used = True

    def pytest_unconfigure(self, config: pytest.Config) -> None:
        signal.set_wakeup_fd(-1)
        # Wakes the thread, which then closes its end and exits.
        self._writer.close()
        self._thread.join()

    def _run(self, wakeup: socket.socket) -> None:
        with wakeup:
            while True:
                signums = wakeup.recv(64)
                if not signums:  # closed by pytest_unconfigure()
                    return
                if signal.SIGTERM in signums:
                    break
                if signal.SIGINT in signums and not self._debugger_used:
                    break

        # Python runs the signal's handler at the first Python code the main
        # thread executes. While it hangs in libpq, that's often our notice
        # callback, for the notice the server sends when it shuts down, and
        # ctypes swallows the handler's exception there. The test then only
        # fails on the closed connection, so make pytest stop after it. Set
        # before stopping the servers, because the test can be done before
        # pg_ctl is.
        if self._session is not None:
            self._session.shouldstop = "interrupted by signal"

        stop_running_servers_immediately()
