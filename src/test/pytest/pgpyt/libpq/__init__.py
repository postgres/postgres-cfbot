# Copyright (c) 2025, PostgreSQL Global Development Group

"""
libpq testing utilities - ctypes bindings and helpers for PostgreSQL's libpq library.

This module provides Python wrappers around libpq for use in pytest tests.
"""

from __future__ import annotations

from . import errors
from ._bindings import (
    ConnectionStatus,
    DiagField,
    ExecStatus,
    TransactionStatus,
)
from ._conversions import register_type_info
from ._core import (
    Libpq,
    Notify,
    PGcancel,
    PGcancelConn,
    PGconn,
    PGresult,
    PreparedStatement,
    connstr,
)
from .errors import (
    LibpqError,
    PostgresDebug,
    PostgresInfo,
    PostgresLog,
    PostgresMessage,
    PostgresNotice,
    PostgresWarning,
    UnconsumedResultError,
)

__all__ = [
    "ConnectionStatus",
    "DiagField",
    "ExecStatus",
    "Libpq",
    "LibpqError",
    "Notify",
    "PGcancel",
    "PGcancelConn",
    "PGconn",
    "PGresult",
    "PostgresDebug",
    "PostgresInfo",
    "PostgresLog",
    "PostgresMessage",
    "PostgresNotice",
    "PostgresWarning",
    "PreparedStatement",
    "TransactionStatus",
    "UnconsumedResultError",
    "connstr",
    "errors",
    "register_type_info",
]
