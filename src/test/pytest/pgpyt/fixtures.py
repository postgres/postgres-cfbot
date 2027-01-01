# Copyright (c) 2025, PostgreSQL Global Development Group

from __future__ import annotations

import contextlib
import itertools
import os
import pathlib
import shutil
import subprocess
import sys
import tempfile
from collections.abc import Callable, Iterator
from typing import Any

import pytest

from . import _asan, _signals
from ._env import clean_libpq_environment, pg_test_timeout_default, set_test_locale
from .libpq import Libpq, PGconn
from .libpq.errors import (
    PostgresDiagnostics,
    UnconsumedResultError,
    add_notes,
    diagnostic_notes,
)
from .paths import BINDIR, LIBDIR
from .server import PostgresServer
from .util import run

# Stash key for tracking servers for log reporting.
_servers_key = pytest.StashKey[list[PostgresServer]]()

# Set on a test module when stopping or cleaning up one of its servers failed,
# so that _reserve_basedir keeps its data. The session's failure count can't
# tell: pytest only updates it after the whole teardown ran, so after
# _reserve_basedir already removed the data.
_teardown_failed_key = pytest.StashKey[bool]()

_DEFAULT_WARNING_FILTERS = [
    # Server messages below WARNING are too common (e.g. DROP ... IF EXISTS,
    # VACUUM VERBOSE) to fail on.
    "ignore::pgpyt.libpq.PostgresNotice",
    "ignore::pgpyt.libpq.PostgresInfo",
    "ignore::pgpyt.libpq.PostgresLog",
    "ignore::pgpyt.libpq.PostgresDebug",
    # ENFORCE_REGRESSION_TEST_NAME_RESTRICTIONS enforces naming restrictions to
    # protect installcheck runs from pg_regress. These tests create their own
    # servers and data directories, so they don't need these restrictions.
    (
        "ignore:.*created by regression test cases should have names:"
        "pgpyt.libpq.PostgresWarning"
    ),
]

# How much of each server's log a failing test's report includes; see
# pytest_runtest_makereport().
_MAX_REPORTED_LOG_LINES = 30


# tryfirst, so that other plugins' pytest_configure hooks already see the cleaned
# environment.
@pytest.hookimpl(tryfirst=True)
def pytest_configure(config: pytest.Config) -> None:
    # Before any server is started or connection is made.
    clean_libpq_environment()
    set_test_locale()
    _asan.check_preload()
    _signals.install(config)
    config.pluginmanager.register(_CrashCheck(), "pgpyt-crash-check")

    # Here rather than in pyproject.toml, so that they also apply to projects
    # with their own pytest configuration, e.g. extensions. Added after the
    # configured filters, so that they take precedence over a general
    # "error"; filters given with -W still take precedence over these. A
    # configuration that has its own filter for the same messages decides
    # about them itself.
    configured = {_filter_target(f) for f in config.getini("filterwarnings")}
    for line in _DEFAULT_WARNING_FILTERS:
        if _filter_target(line) not in configured:
            config.addinivalue_line("filterwarnings", line)


def _filter_target(line: str) -> tuple[str, str]:
    """The message and category of a warning filter, which together say
    which warnings it applies to.

    A filter has the form "action:message:category:module:lineno", where
    the fields after the action can be left out.
    """
    fields = line.split(":")
    message = fields[1].strip() if len(fields) > 1 else ""
    category = fields[2].strip() if len(fields) > 2 else ""
    return message, category


def _servers_used_by(item: pytest.Item) -> list[PostgresServer]:
    """The servers a test used: its own, and those shared by its file."""
    session_servers = item.session.stash.get(_servers_key, [])
    module_node = item.getparent(pytest.Module)
    module_servers = module_node.stash.get(_servers_key, []) if module_node else []
    return session_servers + module_servers + item.stash.get(_servers_key, [])


class _CrashCheck:
    """Fails a test during which one of its servers crashed.

    stop() at teardown notices that too, but a failure at the end of the test
    itself is better: the report then includes the server log of the crash,
    and for a server shared by the whole file it's the test during which it
    crashed that fails, not the file's last one.

    This can't be part of the pytest_runtest_call hook wrapper below, even
    with trylast: a wrapper runs around all plain hooks no matter its trylast
    (which only orders it among other wrappers), and an old-style wrapper
    shouldn't raise, since pluggy then warns. It's a class registered as a
    plugin, because a module can only have one pytest_runtest_call function.
    """

    # trylast, so that it runs after the test itself, and only if that passed.
    @pytest.hookimpl(trylast=True)
    def pytest_runtest_call(self, item: pytest.Item) -> None:
        crashed = [s.name for s in _servers_used_by(item) if s.crashed()]
        if crashed:
            pytest.fail(
                f"server {', '.join(crashed)} is no longer running, so it "
                "crashed or was stopped without stop()",
                pytrace=False,
            )


def _cleanup_and_stop(
    servers: list[PostgresServer], request: pytest.FixtureRequest, failed_before: int
) -> None:
    """Runs cleanup() and stop() on every server, even if one of them raises.

    stop() raises if a server crashed. But if a test using these servers
    already failed, that's most likely because of the same crash, and raising
    here too would report it twice.
    """
    already_failed = request.session.testsfailed > failed_before

    def stop(server: PostgresServer) -> None:
        try:
            server.stop()
        except subprocess.CalledProcessError:
            if not already_failed:
                raise

    try:
        with contextlib.ExitStack() as stack:
            # An ExitStack runs its callbacks in reverse, so this cleans up
            # every server before stopping any: one's cleanup may still need
            # another.
            for server in servers:
                stack.callback(stop, server)
            for server in servers:
                stack.callback(server.cleanup)
    except BaseException:
        module = request.node.getparent(pytest.Module)
        if module is not None:
            module.stash[_teardown_failed_key] = True
        raise


def _record_server_for_log_reporting(
    request: pytest.FixtureRequest, server: PostgresServer
) -> None:
    """Record a server for log reporting on test failure."""
    if _servers_key not in request.node.stash:
        request.node.stash[_servers_key] = []
    request.node.stash[_servers_key].append(server)


@pytest.fixture(scope="session")
def loaded_libpq() -> Libpq:
    """
    The libpq of the PostgreSQL install under test, as a pgpyt.libpq.Libpq. Its
    ``version`` lets a test skip when that libpq lacks a feature.

    Session-scoped: the loaded library is immutable, process-global state, so
    there is nothing per-module to isolate.
    """
    with _asan.loading_libpq():
        return Libpq(BINDIR, LIBDIR)


@pytest.fixture
def connect(loaded_libpq: Libpq) -> Iterator[Callable[..., PGconn]]:
    """
    Returns a function to connect to PostgreSQL via libpq.

    The returned function accepts connection options as keyword arguments
    (host, port, dbname, etc.) and returns a PGconn object. Connections
    are automatically cleaned up at the end of the test.

    Example:
        conn = connect(host='localhost', port=5432, dbname='postgres')
        result = conn.sql("SELECT 1")
    """
    with contextlib.ExitStack() as stack:

        def _connect(**opts: object) -> PGconn:
            opts.setdefault("connect_timeout", pg_test_timeout_default())
            return stack.enter_context(loaded_libpq.connect(**opts))

        yield _connect


@pytest.fixture(scope="session")
def tmp_check(tmp_path_factory: pytest.TempPathFactory) -> pathlib.Path:
    """
    Returns the tmp_check directory that should be used for the tests. If
    TESTDATADIR is provided, that will be used; otherwise a new temporary
    directory is created in the pytest temp root.

    Session-scoped: this directory is shared by all test files in a pytest
    invocation (e.g. ``make check`` sets a single TESTDATADIR for the whole
    suite), so everything created in it must have a name that's unique across
    the whole suite. Server basedirs get this via _reserve_basedir below.
    """
    d = os.getenv("TESTDATADIR")
    if d:
        d = pathlib.Path(d)
    else:
        d = tmp_path_factory.mktemp("tmp_check")

    return d


@pytest.fixture(scope="module")
def _reserve_basedir(
    request: pytest.FixtureRequest, tmp_check: pathlib.Path
) -> Iterator[Callable[[str], pathlib.Path]]:
    """
    Returns a function that reserves a basedir for a named server, under which
    the server keeps everything it owns (see Server.__init__). The test file
    name is included in the directory name, so that test files reusing a
    server name never collide inside the suite-wide shared tmp_check directory.

    On teardown the handed-out basedirs are removed again if every test in
    this file passed -- a full run otherwise leaves many gigabytes of cluster
    data behind, slowing down CI. On any failure, or when PG_TEST_NOCLEAN is
    set, the data is kept for debugging. Only this file's
    directories are removed -- not all of tmp_check -- so data kept for an
    earlier failed file survives later passing ones. This runs after the
    dependent server fixtures' teardown has stopped their nodes.
    """
    basedirs: list[pathlib.Path] = []

    def _reserve(name: str) -> pathlib.Path:
        d = tmp_check / f"{request.path.stem}_{name}"
        # The directory is only removed once the whole file is done, so a
        # second server with the same name would find the first one's data.
        if d in basedirs:
            raise ValueError(
                f"a server named {name!r} was already created in "
                f"{request.path.name}; server names must be unique within a "
                "test file"
            )
        basedirs.append(d)
        return d

    # Only the Session tracks failures, so detect failures in *this module*
    # as the change in its counter over the fixture's lifetime.
    failed_before = request.session.testsfailed
    yield _reserve

    if (
        request.session.testsfailed == failed_before
        and not request.node.stash.get(_teardown_failed_key, False)
        and "PG_TEST_NOCLEAN" not in os.environ
    ):
        for d in basedirs:
            shutil.rmtree(d, ignore_errors=True)


@pytest.fixture(scope="module")
def _next_default_server_name() -> Callable[[], str]:
    """
    Default server names for create_pg and create_pg_module. Numbered per
    file, not per test, because basedirs are named per file.
    """
    counter = itertools.count(1)
    return lambda: f"pg{next(counter)}"


@pytest.fixture(scope="module")
def basedir(_reserve_basedir: Callable[[str], pathlib.Path]) -> pathlib.Path:
    """
    Returns the basedir to use for the pg fixture's server.
    """

    return _reserve_basedir("default")


@pytest.fixture(scope="module")
def sockdir() -> Iterator[pathlib.Path]:
    """
    Returns the directory name to use as the server's unix_socket_directories
    setting. Local client connections use this as the PGHOST.

    Uses tempfile.TemporaryDirectory directly instead of pytest's
    tmp_path_factory, because macOS limits Unix socket paths to 104 bytes
    and pytest's nested temp directories can exceed that. On Linux the limit is
    108 bytes, but the pytest temp root is usually /tmp while on macOS the root
    is much longer.
    """
    with tempfile.TemporaryDirectory(prefix="pytest_postgres_sock") as d:
        if sys.platform == "win32":
            # mkdtemp() only grants the directory's owner access, which for an
            # administrator is the Administrators group. pg_ctl runs the
            # postmaster with that group disabled, so grant the user itself
            # access too.
            user = f"{os.environ['USERDOMAIN']}\\{os.environ['USERNAME']}"
            run("icacls", d, "/grant", f"{user}:(OI)(CI)F", "/q", silent=True)
        yield pathlib.Path(d)


@pytest.fixture(scope="module")
def pg_server_module(
    request: pytest.FixtureRequest,
    basedir: pathlib.Path,
    sockdir: pathlib.Path,
    loaded_libpq: Libpq,
) -> Iterator[PostgresServer]:
    """
    Starts a running Postgres server for the test module, which only accepts
    connections from the current OS user.

    Module-scoped rather than session-scoped on purpose: meson runs every test
    file in its own process, so a session never spans more than one module —
    but a local ``pytest pyt/`` run does, and would behave differently if this
    were session-scoped.

    Per-test isolation is a separate concern, handled by the ``pg`` fixture,
    which opens a per-test cleanup subcontext via ``start_new_test()``.

    Returns a PostgresServer instance with methods for server management,
    configuration, and creating test databases/users.
    """
    failed_before = request.session.testsfailed
    server = PostgresServer("default", basedir, sockdir, loaded_libpq)
    try:
        server.start()
    except Exception:
        # If startup fails the tests never run, so they never get the chance to
        # register the server for log reporting; do it here so the startup logs
        # still make it into the failure report.
        _record_server_for_log_reporting(request, server)

        # A failed start can still leave a postmaster running, which nothing
        # else would stop. The startup error is the one to report.
        with contextlib.suppress(Exception):
            _cleanup_and_stop([server], request, failed_before)
        raise

    yield server

    _cleanup_and_stop([server], request, failed_before)


@pytest.fixture
def pg(
    request: pytest.FixtureRequest, pg_server_module: PostgresServer
) -> Iterator[PostgresServer]:
    """
    Per-test server context. Its connections and config changes are undone
    after the test, but anything it created with SQL stays.

    Also captures the PostgreSQL log position at test start so that any new
    log entries can be included in the test report on failure.
    """
    with pg_server_module.start_new_test() as s:
        _record_server_for_log_reporting(request, s)
        yield s


@pytest.fixture
def create_pg(
    request: pytest.FixtureRequest,
    sockdir: pathlib.Path,
    loaded_libpq: Libpq,
    _reserve_basedir: Callable[[str], pathlib.Path],
    _next_default_server_name: Callable[[], str],
) -> Iterator[Callable[..., PostgresServer]]:
    """
    Factory fixture to create additional PostgreSQL servers (per-test scope).

    Returns a function that creates new PostgreSQL server instances.
    Servers are automatically cleaned up at the end of the test.

    Example:
        def test_multiple_servers(create_pg):
            node1 = create_pg()
            node2 = create_pg()
            node3 = create_pg()
    """
    failed_before = request.session.testsfailed
    servers: list[PostgresServer] = []

    def _create(
        name: str | None = None, start: bool = True, **kwargs: Any
    ) -> PostgresServer:
        if name is None:
            name = _next_default_server_name()

        basedir = _reserve_basedir(name)
        server = PostgresServer(name, basedir, sockdir, loaded_libpq, **kwargs)
        servers.append(server)
        _record_server_for_log_reporting(request, server)

        # Pass start=False when the test must touch the data directory before
        # startup (e.g. drop an extra signal file) or expects startup to fail;
        # call server.start() yourself afterwards.
        if start:
            server.start()
        return server

    yield _create

    _cleanup_and_stop(servers, request, failed_before)


@pytest.fixture(scope="module")
def _module_scoped_servers() -> list[PostgresServer]:
    """Module-scoped list to track servers created by create_pg_module."""
    return []


@pytest.fixture(scope="module")
def create_pg_module(
    request: pytest.FixtureRequest,
    sockdir: pathlib.Path,
    loaded_libpq: Libpq,
    _reserve_basedir: Callable[[str], pathlib.Path],
    _module_scoped_servers: list[PostgresServer],
    _next_default_server_name: Callable[[], str],
) -> Iterator[Callable[..., PostgresServer]]:
    """
    Factory fixture to create additional PostgreSQL servers (module scope).

    Like create_pg, but servers persist for the entire test module.
    Use this when multiple tests in a module can share the same servers.

    A new per-test subcontext is opened on all servers at the start of each
    test via the _start_module_server_tests autouse fixture.

    Example:
        @pytest.fixture(scope="module")
        def shared_nodes(create_pg_module):
            return [create_pg_module() for _ in range(3)]
    """
    failed_before = request.session.testsfailed

    def _create(
        name: str | None = None, start: bool = True, **kwargs: Any
    ) -> PostgresServer:
        if name is None:
            name = _next_default_server_name()
        basedir = _reserve_basedir(name)
        server = PostgresServer(name, basedir, sockdir, loaded_libpq, **kwargs)
        _module_scoped_servers.append(server)
        _record_server_for_log_reporting(request, server)
        if start:
            server.start()
        return server

    yield _create

    _cleanup_and_stop(_module_scoped_servers, request, failed_before)


@pytest.fixture(autouse=True)
def _start_module_server_tests(
    _module_scoped_servers: list[PostgresServer],
) -> Iterator[None]:
    """Opens a per-test subcontext on all module-scoped servers for this test.

    It's hard to reliably detect whether a test uses a module-scoped server or
    not. So this simply assumes all tests in the module use the module-scoped
    servers. There's little harm in registering servers for tests that don't
    use them.
    """
    with contextlib.ExitStack() as stack:
        for server in _module_scoped_servers:
            stack.enter_context(server.start_new_test())
        yield


# Old-style hook wrappers, for the same reason as in pgtap.py.


@pytest.hookimpl(hookwrapper=True, trylast=True)
def pytest_runtest_makereport(item: pytest.Item, call: pytest.CallInfo[None]):
    """
    Adds PostgreSQL server logs to the test report sections.
    """
    outcome = yield
    if outcome.excinfo is not None:
        return
    report = outcome.get_result()

    # The traceback of an UnconsumedResultError at teardown is just fixture and
    # stdlib internals; its message says where the query came from. Keep only
    # the (hidden) frame that raised, since pytest < 7.3 crashes on an empty
    # traceback.
    if (
        report.when == "teardown"
        and call.excinfo is not None
        and isinstance(call.excinfo.value, UnconsumedResultError)
    ):
        call.excinfo.traceback = call.excinfo.traceback[-1:]
        report.longrepr = item.repr_failure(call.excinfo)

    servers = _servers_used_by(item)

    include_name = len(servers) > 1

    for server in servers:
        content = server.log_content()
        lines = content.splitlines()
        # A test's log easily runs to hundreds of lines per server, mostly
        # routine connection and replication messages. The end is where the
        # failure shows up, and the full log stays on disk (and in the CI
        # artifacts), so only show that.
        if len(lines) > _MAX_REPORTED_LOG_LINES:
            omitted = len(lines) - _MAX_REPORTED_LOG_LINES
            content = (
                f"[{omitted} earlier lines omitted, full log: {server.log}]\n"
                + "\n".join(lines[-_MAX_REPORTED_LOG_LINES:])
                + "\n"
            )
        if content.strip():
            section_title = f"Postgres log {report.when}"
            if include_name:
                section_title += f" ({server.name})"
            report.sections.append((section_title, content))
        server.reset_log_position()


def _add_diagnostic_notes(outcome: Any) -> BaseException | None:
    """Adds DETAIL, HINT, QUERY, CONTEXT and LOCATION notes to a server error
    escaping a test phase, and returns the escaping exception, if any.

    They're often the most useful part of a server error (e.g. "HINT:
    Perhaps you meant to reference the column ...", or where in a function
    it happened), but they aren't part of the message. The notes are only
    added here, once the error has escaped the test, rather than whenever an
    error is raised, because pytest.raises(match=...) also searches notes; an
    error the test catches is thus still matched against just its message.
    """
    if outcome.excinfo is None:
        return None
    exc = outcome.excinfo[1]
    if isinstance(exc, PostgresDiagnostics):
        add_notes(exc, diagnostic_notes(exc))
    return exc


@pytest.hookimpl(hookwrapper=True)
def pytest_runtest_setup(item: pytest.Item):
    _add_diagnostic_notes((yield))


@pytest.hookimpl(hookwrapper=True)
def pytest_runtest_call(item: pytest.Item):
    _add_diagnostic_notes((yield))


@pytest.hookimpl(hookwrapper=True)
def pytest_runtest_teardown(item: pytest.Item, nextitem: pytest.Item | None):
    _add_diagnostic_notes((yield))
