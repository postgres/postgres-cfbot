# Copyright (c) 2026, PostgreSQL Global Development Group

"""Support for running against a PostgreSQL build that uses AddressSanitizer.

See "Running with AddressSanitizer" in src/test/pytest/README.
"""

from __future__ import annotations

import contextlib
import ctypes
import os
import sys
from collections.abc import Generator

import pytest

# ASAN kills the process right after writing its messages, so they'd be lost
# in pytest's capture. Keep a copy of fd 2, which C code writes to directly,
# from before pytest starts capturing it.
_STDERR_FD = 2
_real_stderr = os.dup(_STDERR_FD)


def _send_asan_reports_to_real_stderr() -> bool:
    """Returns whether this process has an ASAN runtime."""
    try:
        set_report_fd = ctypes.CDLL(None).__sanitizer_set_report_fd
    except (AttributeError, OSError, TypeError):
        return False  # No ASAN runtime, or no way to look it up (Windows)
    set_report_fd.argtypes = [ctypes.c_void_p]
    set_report_fd(_real_stderr)
    return True


_has_asan_runtime = _send_asan_reports_to_real_stderr()


def _unpreload_for_children() -> None:
    """Keep the programs the tests start from inheriting the runtime that
    preload-asan preloaded. Only Python needs it. The PostgreSQL programs have
    their own, which with clang is by default a static copy that conflicts
    with a preloaded one, and other programs (cp, perl) don't need it.

    This has to run before pgpyt starts any program, e.g. pg_config in
    pgpyt.paths, which is why pgpyt imports this module first."""
    preloaded = os.environ.get("PG_PRELOADED_ASAN")
    var = "DYLD_INSERT_LIBRARIES" if sys.platform == "darwin" else "LD_PRELOAD"
    value = os.environ.get(var)
    if not preloaded or value is None:
        return

    # preload-asan put it in front.
    if value == preloaded:
        del os.environ[var]
    else:
        os.environ[var] = value.removeprefix(preloaded + ":")


_unpreload_for_children()


def check_preload() -> None:
    """Fail clearly when the runtime that preload-asan preloaded got lost,
    as it does with macOS framework builds of Python."""
    preloaded = os.environ.get("PG_PRELOADED_ASAN")
    if preloaded and not _has_asan_runtime:
        raise pytest.UsageError(
            f"ASAN runtime {preloaded} was preloaded but isn't loaded, "
            "probably because this is a macOS framework build of Python. "
            "See src/test/pytest/README."
        )


@contextlib.contextmanager
def loading_libpq() -> Generator[None, None, None]:
    """Show ASAN's messages while loading libpq, which it aborts on when the
    runtime isn't preloaded, and explain a libpq without a runtime."""
    captured_stderr = os.dup(_STDERR_FD)
    os.dup2(_real_stderr, _STDERR_FD)
    try:
        yield
    except OSError as e:
        # clang by default links the ASAN runtime only into executables.
        if "undefined symbol: __asan_" in str(e):
            raise RuntimeError(
                f"{e}. libpq needs the ASAN runtime preloaded, so run pytest "
                "through src/test/pytest/preload-asan. See "
                "src/test/pytest/README."
            ) from e
        raise
    finally:
        os.dup2(captured_stderr, _STDERR_FD)
        os.close(captured_stderr)
