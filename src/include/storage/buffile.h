/*-------------------------------------------------------------------------
 *
 * buffile.h
 *	  Management of large buffered temporary files.
 *
 * The BufFile routines provide a partial replacement for stdio atop
 * virtual file descriptors managed by fd.c.  Currently they only support
 * buffered access to a virtual file, without any of stdio's formatting
 * features.  That's enough for immediate needs, but the set of facilities
 * could be expanded if necessary.
 *
 * BufFile also supports working with temporary files that exceed the OS
 * file size limit and/or the largest offset representable in an int.
 * It might be better to split that out as a separately accessible module,
 * but currently we have no need for oversize temp files without buffered
 * access.
 *
 * Portions Copyright (c) 1996-2026, PostgreSQL Global Development Group
 * Portions Copyright (c) 1994, Regents of the University of California
 *
 * src/include/storage/buffile.h
 *
 *-------------------------------------------------------------------------
 */

#ifndef BUFFILE_H
#define BUFFILE_H

#include "storage/fileset.h"

/* BufFile is an opaque type whose details are not known outside buffile.c. */

typedef struct BufFile BufFile;

/* The block that a position, as BufFileTellPos() returns it, is in */
#define BufFilePosBlock(pos)	((int64) (pos) / BLCKSZ)

/* GUC */
extern PGDLLIMPORT int temp_file_extra_buffers;

/*
 * prototypes for functions in buffile.c
 */

extern BufFile *BufFileCreateTemp(bool interXact);
extern void BufFileClose(BufFile *file);
extern void BufFileLimitBuffers(BufFile *file, int nbufs);
extern void BufFileUseSteppingStones(BufFile *file);
extern void BufFileStartWalk(BufFile *file, int64 blkno);
extern int64 BufFileRestBlock(BufFile *file);
extern int64 BufFileTellBlock(BufFile *file);
extern bool BufFileHoldBlock(BufFile *file, int64 blkno);
extern void BufFileUnholdBlock(BufFile *file, int64 blkno);
#ifdef USE_ASSERT_CHECKING
extern int	BufFileCountHolds(BufFile *file, int64 blkno);
#endif
pg_nodiscard extern size_t BufFileRead(BufFile *file, void *ptr, size_t size);
extern void BufFileReadExact(BufFile *file, void *ptr, size_t size);
extern size_t BufFileReadMaybeEOF(BufFile *file, void *ptr, size_t size, bool eofOK);
extern size_t BufFilePeekBackward(BufFile *file, void *ptr, size_t size,
								  size_t skip);
extern void BufFileWrite(BufFile *file, const void *ptr, size_t size);
extern int	BufFileSeekPos(BufFile *file, int64 offset, int whence);
extern int64 BufFileTellPos(BufFile *file);
extern int	BufFileSeekBlock(BufFile *file, int64 blknum);
extern int64 BufFileSize(BufFile *file);
extern int64 BufFileAppend(BufFile *target, BufFile *source);

extern BufFile *BufFileCreateFileSet(FileSet *fileset, const char *name);
extern void BufFileExportFileSet(BufFile *file);
extern BufFile *BufFileOpenFileSet(FileSet *fileset, const char *name,
								   int mode, bool missing_ok);
extern void BufFileDeleteFileSet(FileSet *fileset, const char *name,
								 bool missing_ok);
extern void BufFileTruncatePos(BufFile *file, int64 size);

/* Forms taking a segment number and an offset, kept for callers outside core */
extern int	BufFileSeek(BufFile *file, int fileno, pgoff_t offset, int whence);
extern void BufFileTell(BufFile *file, int *fileno, pgoff_t *offset);
extern void BufFileTruncateFileSet(BufFile *file, int fileno, pgoff_t offset);

#endif							/* BUFFILE_H */
