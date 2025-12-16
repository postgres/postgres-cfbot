# Copyright (c) 2025, PostgreSQL Global Development Group

"""
Low-level ctypes bindings for libpq.

This is the FFI layer: the opaque struct/pointer types, the enums mirroring
libpq's status codes, the function prototype declarations, and the helper that
reads diagnostic fields off a raw result handle. Nothing here knows about the
friendly Libpq/PGconn/PGresult wrappers in ``_core``; it only deals in raw
libpq handles.
"""

from __future__ import annotations

import ctypes
import enum
from typing import Any


# PG_DIAG field identifiers from postgres_ext.h
class DiagField(enum.IntEnum):
    SEVERITY = ord("S")
    SEVERITY_NONLOCALIZED = ord("V")
    SQLSTATE = ord("C")
    MESSAGE_PRIMARY = ord("M")
    MESSAGE_DETAIL = ord("D")
    MESSAGE_HINT = ord("H")
    STATEMENT_POSITION = ord("P")
    INTERNAL_POSITION = ord("p")
    INTERNAL_QUERY = ord("q")
    CONTEXT = ord("W")
    SCHEMA_NAME = ord("s")
    TABLE_NAME = ord("t")
    COLUMN_NAME = ord("c")
    DATATYPE_NAME = ord("d")
    CONSTRAINT_NAME = ord("n")
    SOURCE_FILE = ord("F")
    SOURCE_LINE = ord("L")
    SOURCE_FUNCTION = ord("R")


class ConnectionStatus(enum.IntEnum):
    """PostgreSQL connection status codes from libpq."""

    OK = 0
    BAD = 1


class TransactionStatus(enum.IntEnum):
    """Transaction status codes from PQtransactionStatus."""

    IDLE = 0
    ACTIVE = 1
    INTRANS = 2
    INERROR = 3
    UNKNOWN = 4


class ExecStatus(enum.IntEnum):
    """PostgreSQL result status codes from PQresultStatus."""

    EMPTY_QUERY = 0
    COMMAND_OK = 1
    TUPLES_OK = 2
    COPY_OUT = 3
    COPY_IN = 4
    BAD_RESPONSE = 5
    NONFATAL_ERROR = 6
    FATAL_ERROR = 7
    COPY_BOTH = 8
    SINGLE_TUPLE = 9
    PIPELINE_SYNC = 10
    PIPELINE_ABORTED = 11


class _PGconn(ctypes.Structure):
    pass


class _PGresult(ctypes.Structure):
    pass


class _PGcancelConn(ctypes.Structure):
    pass


class _PGcancel(ctypes.Structure):
    pass


class _PGnotify(ctypes.Structure):
    """Mirror of libpq's PGnotify (postgres_ext.h). Only the public fields are
    used; ``next`` is libpq-internal and kept opaque."""

    _fields_ = [
        ("relname", ctypes.c_char_p),
        ("be_pid", ctypes.c_int),
        ("extra", ctypes.c_char_p),
        ("next", ctypes.c_void_p),
    ]


_PGconn_p = ctypes.POINTER(_PGconn)
_PGresult_p = ctypes.POINTER(_PGresult)
_PGcancelConn_p = ctypes.POINTER(_PGcancelConn)
_PGcancel_p = ctypes.POINTER(_PGcancel)
_PGnotify_p = ctypes.POINTER(_PGnotify)

# Signature of a libpq notice receiver: void (*)(void *arg, const PGresult *res).
_NOTICE_RECEIVER = ctypes.CFUNCTYPE(None, ctypes.c_void_p, _PGresult_p)


def _extract_diag_fields(
    lib: ctypes.CDLL, res: ctypes._Pointer[_PGresult]
) -> dict[str, Any]:
    """Pull the PostgreSQL diagnostic fields off a raw result handle into the
    keyword arguments shared by LibpqError and PostgresMessage. Takes a bare
    _PGresult_p so the notice receiver callback can use it too."""

    def field(diag: DiagField) -> str | None:
        val = lib.PQresultErrorField(res, int(diag))
        return val.decode() if val else None

    position_str = field(DiagField.STATEMENT_POSITION)
    line_str = field(DiagField.SOURCE_LINE)
    return dict(
        sqlstate=field(DiagField.SQLSTATE),
        severity=field(DiagField.SEVERITY),
        primary=field(DiagField.MESSAGE_PRIMARY),
        detail=field(DiagField.MESSAGE_DETAIL),
        hint=field(DiagField.MESSAGE_HINT),
        schema_name=field(DiagField.SCHEMA_NAME),
        table_name=field(DiagField.TABLE_NAME),
        column_name=field(DiagField.COLUMN_NAME),
        datatype_name=field(DiagField.DATATYPE_NAME),
        constraint_name=field(DiagField.CONSTRAINT_NAME),
        internal_query=field(DiagField.INTERNAL_QUERY),
        context=field(DiagField.CONTEXT),
        source_file=field(DiagField.SOURCE_FILE),
        source_line=int(line_str) if line_str else None,
        source_function=field(DiagField.SOURCE_FUNCTION),
        position=int(position_str) if position_str else None,
    )


def _declare_prototypes(lib: ctypes.CDLL) -> None:
    """Declare the prototypes of the libpq functions this package calls on a
    freshly loaded libpq."""
    lib.PQconnectdb.restype = _PGconn_p
    lib.PQconnectdb.argtypes = [ctypes.c_char_p]

    lib.PQstatus.restype = ctypes.c_int
    lib.PQstatus.argtypes = [_PGconn_p]

    lib.PQtransactionStatus.restype = ctypes.c_int
    lib.PQtransactionStatus.argtypes = [_PGconn_p]

    lib.PQclientEncoding.restype = ctypes.c_int
    lib.PQclientEncoding.argtypes = [_PGconn_p]

    lib.pg_encoding_to_char.restype = ctypes.c_char_p
    lib.pg_encoding_to_char.argtypes = [ctypes.c_int]

    lib.PQlibVersion.restype = ctypes.c_int
    lib.PQlibVersion.argtypes = []

    # These are new in libpq 17. Loading an older libpq must still work, e.g.
    # to test an extension against an older PostgreSQL, so their callers check
    # the version too.
    if lib.PQlibVersion() >= 170000:
        lib.PQclosePortal.restype = _PGresult_p
        lib.PQclosePortal.argtypes = [_PGconn_p, ctypes.c_char_p]

        lib.PQclosePrepared.restype = _PGresult_p
        lib.PQclosePrepared.argtypes = [_PGconn_p, ctypes.c_char_p]

        lib.PQcancelCreate.restype = _PGcancelConn_p
        lib.PQcancelCreate.argtypes = [_PGconn_p]

        lib.PQcancelBlocking.restype = ctypes.c_int
        lib.PQcancelBlocking.argtypes = [_PGcancelConn_p]

        lib.PQcancelErrorMessage.restype = ctypes.c_char_p
        lib.PQcancelErrorMessage.argtypes = [_PGcancelConn_p]

        lib.PQcancelReset.restype = None
        lib.PQcancelReset.argtypes = [_PGcancelConn_p]

        lib.PQcancelFinish.restype = None
        lib.PQcancelFinish.argtypes = [_PGcancelConn_p]

    # Deprecated, only used with libpq before 17.
    lib.PQgetCancel.restype = _PGcancel_p
    lib.PQgetCancel.argtypes = [_PGconn_p]

    lib.PQcancel.restype = ctypes.c_int
    lib.PQcancel.argtypes = [_PGcancel_p, ctypes.c_char_p, ctypes.c_int]

    lib.PQfreeCancel.restype = None
    lib.PQfreeCancel.argtypes = [_PGcancel_p]

    lib.PQresultStatus.restype = ctypes.c_int
    lib.PQresultStatus.argtypes = [_PGresult_p]

    lib.PQclear.restype = None
    lib.PQclear.argtypes = [_PGresult_p]

    lib.PQerrorMessage.restype = ctypes.c_char_p
    lib.PQerrorMessage.argtypes = [_PGconn_p]

    lib.PQfinish.restype = None
    lib.PQfinish.argtypes = [_PGconn_p]

    lib.PQputCopyEnd.restype = ctypes.c_int
    lib.PQputCopyEnd.argtypes = [_PGconn_p, ctypes.c_char_p]

    lib.PQresultErrorMessage.restype = ctypes.c_char_p
    lib.PQresultErrorMessage.argtypes = [_PGresult_p]

    lib.PQntuples.restype = ctypes.c_int
    lib.PQntuples.argtypes = [_PGresult_p]

    lib.PQnfields.restype = ctypes.c_int
    lib.PQnfields.argtypes = [_PGresult_p]

    lib.PQgetvalue.restype = ctypes.c_char_p
    lib.PQgetvalue.argtypes = [_PGresult_p, ctypes.c_int, ctypes.c_int]

    lib.PQgetisnull.restype = ctypes.c_int
    lib.PQgetisnull.argtypes = [_PGresult_p, ctypes.c_int, ctypes.c_int]

    lib.PQftype.restype = ctypes.c_uint
    lib.PQftype.argtypes = [_PGresult_p, ctypes.c_int]

    lib.PQresultErrorField.restype = ctypes.c_char_p
    lib.PQresultErrorField.argtypes = [_PGresult_p, ctypes.c_int]

    _char_pp = ctypes.POINTER(ctypes.c_char_p)

    lib.PQexecParams.restype = _PGresult_p
    lib.PQexecParams.argtypes = [
        _PGconn_p,
        ctypes.c_char_p,  # command
        ctypes.c_int,  # nParams
        ctypes.POINTER(ctypes.c_uint),  # paramTypes (Oid *)
        _char_pp,  # paramValues
        ctypes.c_void_p,  # paramLengths
        ctypes.c_void_p,  # paramFormats
        ctypes.c_int,  # resultFormat
    ]

    lib.PQprepare.restype = _PGresult_p
    lib.PQprepare.argtypes = [
        _PGconn_p,
        ctypes.c_char_p,  # stmtName
        ctypes.c_char_p,  # query
        ctypes.c_int,  # nParams
        ctypes.c_void_p,  # paramTypes
    ]

    lib.PQexecPrepared.restype = _PGresult_p
    lib.PQexecPrepared.argtypes = [
        _PGconn_p,
        ctypes.c_char_p,  # stmtName
        ctypes.c_int,  # nParams
        _char_pp,  # paramValues
        ctypes.c_void_p,  # paramLengths
        ctypes.c_void_p,  # paramFormats
        ctypes.c_int,  # resultFormat
    ]

    lib.PQgetResult.restype = _PGresult_p
    lib.PQgetResult.argtypes = [_PGconn_p]

    lib.PQgetCopyData.restype = ctypes.c_int
    lib.PQgetCopyData.argtypes = [
        _PGconn_p,
        ctypes.POINTER(ctypes.c_char_p),
        ctypes.c_int,
    ]

    lib.PQfreemem.restype = None
    lib.PQfreemem.argtypes = [ctypes.c_void_p]

    # c_void_p rather than c_char_p, which would convert the result to bytes
    # and lose the pointer that PQfreemem needs.
    lib.PQescapeIdentifier.restype = ctypes.c_void_p
    lib.PQescapeIdentifier.argtypes = [_PGconn_p, ctypes.c_char_p, ctypes.c_size_t]

    lib.PQescapeLiteral.restype = ctypes.c_void_p
    lib.PQescapeLiteral.argtypes = [_PGconn_p, ctypes.c_char_p, ctypes.c_size_t]

    lib.PQconsumeInput.restype = ctypes.c_int
    lib.PQconsumeInput.argtypes = [_PGconn_p]

    lib.PQnotifies.restype = _PGnotify_p
    lib.PQnotifies.argtypes = [_PGconn_p]

    lib.PQsetNoticeReceiver.restype = ctypes.c_void_p
    lib.PQsetNoticeReceiver.argtypes = [_PGconn_p, _NOTICE_RECEIVER, ctypes.c_void_p]
