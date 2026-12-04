/*-------------------------------------------------------------------------
 *
 * buffile.c
 *	  Management of large buffered temporary files.
 *
 * Portions Copyright (c) 1996-2026, PostgreSQL Global Development Group
 * Portions Copyright (c) 1994, Regents of the University of California
 *
 * IDENTIFICATION
 *	  src/backend/storage/file/buffile.c
 *
 * NOTES:
 *
 * BufFiles provide a very incomplete emulation of stdio atop virtual Files
 * (as managed by fd.c).  Currently, we only support the buffered-I/O
 * aspect of stdio: a read or write of the low-level File occurs only
 * when a buffer is filled or written out.  This is an even bigger win
 * for virtual Files than for ordinary kernel files, since reducing the
 * frequency with which a virtual File is touched reduces "thrashing"
 * of opening/closing file descriptors.  Whole blocks skip the buffers,
 * though, and go straight between the file and the caller's memory, except
 * that a block in a buffer is read from there.
 *
 * Reads and writes share a pool of buffers, each for one block.  Written
 * data stays in its buffer until the buffer is reused or the file must be
 * complete on disk.  The pool may have one buffer for each held block (see
 * BufFileHoldBlock()), one for the position that moves, and
 * temp_file_extra_buffers more.  Once it is full, the least recently used
 * buffer whose block is not held is reused.  Buffers are not counted
 * against work_mem.
 *
 * A caller that keeps several positions in one file, as tuplestore does,
 * moves one at a time and holds the blocks of those at rest.  The accesses
 * from when a position starts to move until another one does are a walk (see
 * BufFileStartWalk()).
 *
 * A long walk would cycle through all the unheld buffers and push out blocks
 * that are needed again.  After BufFileUseSteppingStones(), a walk uses just
 * two buffers of its own in turn, like stepping stones, and leaves the
 * others alone.  See BufFileTakeBuffer() for the exact order.
 *
 * temp_blks_read counts each block got from the file, by a read or to fill a
 * gap before a write, and temp_blks_written each buffer written out or block
 * written directly.
 *
 * Note that BufFile structs are allocated with palloc(), and therefore
 * will go away automatically at query/transaction end.  Since the underlying
 * virtual Files are made with OpenTemporaryFile, all resources for
 * the file are certain to be cleaned up even if processing is aborted
 * by ereport(ERROR).  The data structures required are made in the
 * palloc context that was current when the BufFile was created, and
 * any external resources such as temp files are owned by the ResourceOwner
 * that was current at that time.
 *
 * BufFile also supports temporary files that exceed the OS file size limit
 * (by opening multiple fd.c temporary files).  This is an essential feature
 * for sorts and hashjoins on large amounts of data.
 *
 * BufFile supports temporary files that can be shared with other backends, as
 * infrastructure for parallel execution.  Such files need to be created as a
 * member of a SharedFileSet that all participants are attached to.
 *
 * BufFile also supports temporary files that can be used by the single backend
 * when the corresponding files need to be survived across the transaction and
 * need to be opened and closed multiple times.  Such files need to be created
 * as a member of a FileSet.
 *-------------------------------------------------------------------------
 */

#include "postgres.h"

#include "commands/tablespace.h"
#include "common/int.h"
#include "executor/instrument.h"
#include "miscadmin.h"
#include "pgstat.h"
#include "port/pg_bitutils.h"
#include "storage/buffile.h"
#include "storage/bufmgr.h"
#include "storage/fd.h"
#include "utils/memutils.h"
#include "utils/resowner.h"
#include "utils/wait_event.h"

/*
 * We break BufFiles into gigabyte-sized segments, regardless of RELSEG_SIZE.
 * The reason is that we'd like large BufFiles to be spread across multiple
 * tablespaces when available.
 */
#define BUFFILE_SEG_SHIFT		30
#define MAX_PHYSICAL_FILESIZE	((pgoff_t) 1 << BUFFILE_SEG_SHIFT)
#define BUFFILE_SEG_SIZE		(MAX_PHYSICAL_FILESIZE / BLCKSZ)

/* A buffer is one block long, so it never crosses a segment */
StaticAssertDecl(MAX_PHYSICAL_FILESIZE % BLCKSZ == 0,
				 "BufFile segment size must be a multiple of BLCKSZ");

/*
 * Positions are kept as byte offsets within the logical file, which runs
 * through the segments one after another.  They are never negative, and
 * neither is a segment number.
 */
#define BufFileLogicalPos(fileno, offset) \
	(((int64) (fileno) << BUFFILE_SEG_SHIFT) + (offset))
#define BufFilePosFile(lpos)	((int) ((lpos) >> BUFFILE_SEG_SHIFT))
#define BufFilePosOffset(lpos)	((pgoff_t) ((lpos) & (MAX_PHYSICAL_FILESIZE - 1)))
#define BufFileBlockStart(blkno)	((int64) (blkno) * BLCKSZ)

/* The farthest position, so that a segment number fits in an int */
#define BUFFILE_MAX_POS		BufFileLogicalPos(INT_MAX, 0)

/* Stones a walk has at most, the block it is in included; see the NOTES */
#define BUFFILE_STONES	2

/* GUC: buffers a BufFile may have beyond its own and those of held blocks */
int			temp_file_extra_buffers = 1;

/*
 * One buffer of the pool.  It has the bytes [validlo, validhi) of block
 * blkno, which never extend past the logical size.  The bytes [dirtylo,
 * dirtyhi), within the valid ones, are newer than the file on disk.  There is
 * just one range of each, so a write away from the valid bytes fills the gap
 * (see BufFileFillGap()).  No two buffers have the same block.
 */
typedef struct BufFileBuffer
{
	int64		blkno;			/* block in the buffer, or -1 for none */
	int			validlo;		/* start of the valid bytes */
	int			validhi;		/* end of them; equal to validlo if none */
	int			dirtylo;		/* start of bytes to write out */
	int			dirtyhi;		/* end of them; equal to dirtylo if clean */
	int			holds;			/* # of holds on the block */
	int			bucketnext;		/* next buffer in its hash chain, or -1 */
	int			lruprev;		/* more recently used neighbor, or -1 */
	int			lrunext;		/* less recently used neighbor, or -1 */
	char	   *data;			/* BLCKSZ bytes */
} BufFileBuffer;

/*
 * This data structure represents a buffered file that consists of one or
 * more physical files (each accessed through a virtual file descriptor
 * managed by fd.c).
 */
struct BufFile
{
	int			numFiles;		/* number of physical files in set */

	/*
	 * All files except the last have length exactly MAX_PHYSICAL_FILESIZE,
	 * counting what is still in buffers, unless BufFileAppend() left a
	 * target's last one short.
	 */
	File	   *files;			/* palloc'd array with numFiles entries */

	bool		isInterXact;	/* keep open over transactions? */
	bool		readOnly;		/* has the file been set to read only? */

	FileSet    *fileset;		/* space for fileset based segment files */
	const char *name;			/* name of fileset based BufFile */

	/*
	 * resowner is the ResourceOwner to use for underlying temp files, and
	 * context is where the buffers are allocated when first needed.
	 */
	ResourceOwner resowner;
	MemoryContext context;

	int64		pos;			/* next read/write position in logical file */

	/*
	 * The logical size, including unwritten buffers.  Bytes below it that the
	 * file on disk lacks are holes, which read as zeros.  A file opened
	 * read-only has -1 until something needs it; its reads stop where the
	 * file on disk does.
	 */
	int64		size;

	/*
	 * The buffer pool.  Buffers are allocated when first needed, while there
	 * are fewer than nheld + maxunheld.
	 */
	BufFileBuffer *bufs;		/* nbufs entries */
	int			nbufs;			/* # of buffers allocated */
	int			nheld;			/* # of buffers whose block is held */
	int			maxunheld;		/* buffers allowed beyond those */
	int			lastbuf;		/* index of buffer last used, or -1; it has
								 * block walkblk */

	/*
	 * The LRU list is the cache: the buffers that are neither held nor a
	 * stone, those with no block last.  If lastbuf is in the list, it is the
	 * first, so another access to it has no order to update.
	 */
	int			lruhead;		/* most recently used, or -1 */
	int			lrutail;		/* least recently used, or -1 */

	int		   *buckets;		/* heads of hash chains, or NULL */
	int64		bucketmask;		/* # of buckets - 1 */

	/*
	 * The walk of accesses through the blocks; see the NOTES above.  Stones
	 * are kept only if use_stones.  Each has a buffer and is not held.
	 */
	bool		use_stones;		/* see BufFileUseSteppingStones() */
	int64		walkblk;		/* block last accessed, or -1 */
	int			nstones;		/* # of stones */
	int64		stones[BUFFILE_STONES]; /* their blocks, oldest first; walkblk
										 * is the last if it is one */
};

static BufFile *makeBufFileCommon(int nfiles);
static void BufFileAddStone(BufFile *file, int64 blkno);
static void BufFilePassBlocks(BufFile *file, int64 first, int64 last);
static bool BufFileRemoveStone(BufFile *file, int64 blkno);
static void BufFileDropStone(BufFile *file, int64 blkno);
static BufFile *makeBufFile(File firstfile);
static void extendBufFile(BufFile *file);
static void BufFileWriteAt(BufFile *file, int64 start, const void *src,
						   size_t nbytes);
static void BufFileSetBlock(BufFile *file, int i, int64 blkno);
static inline int BufFileFindBuffer(BufFile *file, int64 blkno);
static void BufFileFlushBuffer(BufFile *file, BufFileBuffer *buf);
static void BufFileFlush(BufFile *file);
static File MakeNewFileSetSegment(BufFile *buffile, int segment);
static int64 BufFileDiskSize(BufFile *file);
static void BufFileFillSegments(BufFile *file, int64 end);

/*
 * Create BufFile and perform the common initialization.
 */
static BufFile *
makeBufFileCommon(int nfiles)
{
	BufFile    *file = palloc_object(BufFile);

	file->numFiles = nfiles;
	file->isInterXact = false;
	file->resowner = CurrentResourceOwner;
	file->context = CurrentMemoryContext;
	file->pos = 0;
	file->size = 0;
	file->bufs = NULL;
	file->nbufs = 0;
	file->nheld = 0;
	file->maxunheld = 1 + temp_file_extra_buffers;
	file->lastbuf = -1;
	file->lruhead = -1;
	file->lrutail = -1;
	file->buckets = NULL;
	file->bucketmask = 0;
	file->use_stones = false;
	file->walkblk = -1;
	file->nstones = 0;

	return file;
}

/*
 * Create a BufFile given the first underlying physical file.
 * NOTE: caller must set isInterXact if appropriate.
 */
static BufFile *
makeBufFile(File firstfile)
{
	BufFile    *file = makeBufFileCommon(1);

	file->files = palloc_object(File);
	file->files[0] = firstfile;
	file->readOnly = false;
	file->fileset = NULL;
	file->name = NULL;

	return file;
}

/*
 * Add another component temp file.
 */
static void
extendBufFile(BufFile *file)
{
	File		pfile;
	ResourceOwner oldowner;

	/* Be sure to associate the file with the BufFile's resource owner */
	oldowner = CurrentResourceOwner;
	CurrentResourceOwner = file->resowner;

	if (file->fileset == NULL)
		pfile = OpenTemporaryFile(file->isInterXact);
	else
		pfile = MakeNewFileSetSegment(file, file->numFiles);

	Assert(pfile >= 0);

	CurrentResourceOwner = oldowner;

	file->files = repalloc_array(file->files, File, file->numFiles + 1);
	file->files[file->numFiles] = pfile;
	file->numFiles++;
}

/*
 * Create a BufFile for a new temporary file (which will expand to become
 * multiple temporary files if more than MAX_PHYSICAL_FILESIZE bytes are
 * written to it).
 *
 * If interXact is true, the temp file will not be automatically deleted
 * at end of transaction.
 *
 * Note: if interXact is true, the caller had better be calling us in a
 * memory context, and with a resource owner, that will survive across
 * transaction boundaries.
 */
BufFile *
BufFileCreateTemp(bool interXact)
{
	BufFile    *file;
	File		pfile;

	/*
	 * Ensure that temp tablespaces are set up for OpenTemporaryFile to use.
	 * Possibly the caller will have done this already, but it seems useful to
	 * double-check here.  Failure to do this at all would result in the temp
	 * files always getting placed in the default tablespace, which is a
	 * pretty hard-to-detect bug.  Callers may prefer to do it earlier if they
	 * want to be sure that any required catalog access is done in some other
	 * resource context.
	 */
	PrepareTempTablespaces();

	pfile = OpenTemporaryFile(interXact);
	Assert(pfile >= 0);

	file = makeBufFile(pfile);
	file->isInterXact = interXact;

	return file;
}

/*
 * Build the name for a given segment of a given BufFile.
 */
static void
FileSetSegmentName(char *name, const char *buffile_name, int segment)
{
	snprintf(name, MAXPGPATH, "%s.%d", buffile_name, segment);
}

/*
 * Create a new segment file backing a fileset based BufFile.
 */
static File
MakeNewFileSetSegment(BufFile *buffile, int segment)
{
	char		name[MAXPGPATH];
	File		file;

	/*
	 * It is possible that there are files left over from before a crash
	 * restart with the same name.  In order for BufFileOpenFileSet() not to
	 * get confused about how many segments there are, we'll unlink the next
	 * segment number if it already exists.
	 */
	FileSetSegmentName(name, buffile->name, segment + 1);
	FileSetDelete(buffile->fileset, name, true);

	/* Create the new segment. */
	FileSetSegmentName(name, buffile->name, segment);
	file = FileSetCreate(buffile->fileset, name);

	/* FileSetCreate would've errored out */
	Assert(file > 0);

	return file;
}

/*
 * Create a BufFile that can be discovered and opened read-only by other
 * backends that are attached to the same SharedFileSet using the same name.
 *
 * The naming scheme for fileset based BufFiles is left up to the calling code.
 * The name will appear as part of one or more filenames on disk, and might
 * provide clues to administrators about which subsystem is generating
 * temporary file data.  Since each SharedFileSet object is backed by one or
 * more uniquely named temporary directory, names don't conflict with
 * unrelated SharedFileSet objects.
 */
BufFile *
BufFileCreateFileSet(FileSet *fileset, const char *name)
{
	BufFile    *file;

	file = makeBufFileCommon(1);
	file->fileset = fileset;
	file->name = pstrdup(name);
	file->files = palloc_object(File);
	file->files[0] = MakeNewFileSetSegment(file, 0);
	file->readOnly = false;

	return file;
}

/*
 * Open a file that was previously created in another backend (or this one)
 * with BufFileCreateFileSet in the same FileSet using the same name.
 * The backend that created the file must have called BufFileClose() or
 * BufFileExportFileSet() to make sure that it is ready to be opened by other
 * backends and render it read-only.  If missing_ok is true, which indicates
 * that missing files can be safely ignored, then return NULL if the BufFile
 * with the given name is not found, otherwise, throw an error.
 */
BufFile *
BufFileOpenFileSet(FileSet *fileset, const char *name, int mode,
				   bool missing_ok)
{
	BufFile    *file;
	char		segment_name[MAXPGPATH];
	Size		capacity = 16;
	File	   *files;
	int			nfiles = 0;

	files = palloc_array(File, capacity);

	/*
	 * We don't know how many segments there are, so we'll probe the
	 * filesystem to find out.
	 */
	for (;;)
	{
		/* See if we need to expand our file segment array. */
		if (nfiles + 1 > capacity)
		{
			capacity *= 2;
			files = repalloc_array(files, File, capacity);
		}
		/* Try to load a segment. */
		FileSetSegmentName(segment_name, name, nfiles);
		files[nfiles] = FileSetOpen(fileset, segment_name, mode);
		if (files[nfiles] <= 0)
			break;
		++nfiles;

		CHECK_FOR_INTERRUPTS();
	}

	/*
	 * If we didn't find any files at all, then no BufFile exists with this
	 * name.
	 */
	if (nfiles == 0)
	{
		/* free the memory */
		pfree(files);

		if (missing_ok)
			return NULL;

		ereport(ERROR,
				(errcode_for_file_access(),
				 errmsg("could not open temporary file \"%s\" from BufFile \"%s\": %m",
						segment_name, name)));
	}

	file = makeBufFileCommon(nfiles);
	file->files = files;
	file->readOnly = (mode == O_RDONLY);
	file->fileset = fileset;
	file->name = pstrdup(name);
	file->size = file->readOnly ? -1 : BufFileDiskSize(file);

	return file;
}

/*
 * Delete a BufFile that was created by BufFileCreateFileSet in the given
 * FileSet using the given name.
 *
 * It is not necessary to delete files explicitly with this function.  It is
 * provided only as a way to delete files proactively, rather than waiting for
 * the FileSet to be cleaned up.
 *
 * Only one backend should attempt to delete a given name, and should know
 * that it exists and has been exported or closed otherwise missing_ok should
 * be passed true.
 */
void
BufFileDeleteFileSet(FileSet *fileset, const char *name, bool missing_ok)
{
	char		segment_name[MAXPGPATH];
	int			segment = 0;
	bool		found = false;

	/*
	 * We don't know how many segments the file has.  We'll keep deleting
	 * until we run out.  If we don't manage to find even an initial segment,
	 * raise an error.
	 */
	for (;;)
	{
		FileSetSegmentName(segment_name, name, segment);
		if (!FileSetDelete(fileset, segment_name, true))
			break;
		found = true;
		++segment;

		CHECK_FOR_INTERRUPTS();
	}

	if (!found && !missing_ok)
		elog(ERROR, "could not delete unknown BufFile \"%s\"", name);
}

/*
 * BufFileExportFileSet --- flush and make read-only, in preparation for sharing.
 */
void
BufFileExportFileSet(BufFile *file)
{
	/* Must be a file belonging to a FileSet. */
	Assert(file->fileset != NULL);

	/* It's probably a bug if someone calls this twice. */
	Assert(!file->readOnly);

	BufFileFlush(file);
	file->readOnly = true;
}

/*
 * Close a BufFile
 *
 * Like fclose(), this also implicitly FileCloses the underlying File.
 */
void
BufFileClose(BufFile *file)
{
	int			i;

	/*
	 * Flush any unwritten data, but only for a fileset's file.  A temporary
	 * file is deleted below, and a failed write here would leak it.
	 */
	if (file->fileset != NULL)
		BufFileFlush(file);
	/* close and delete the underlying file(s) */
	for (i = 0; i < file->numFiles; i++)
		FileClose(file->files[i]);
	/* release the buffer space */
	for (i = 0; i < file->nbufs; i++)
		pfree(file->bufs[i].data);
	if (file->bufs != NULL)
		pfree(file->bufs);
	if (file->buckets != NULL)
		pfree(file->buckets);
	pfree(file->files);
	pfree(file);
}

/*
 * BufFileRehash
 *
 * Rebuild the hash chains with more buckets than the pool has buffers, a
 * power of two, so that a chain is short.
 */
static void
BufFileRehash(BufFile *file)
{
	int			nbuckets = (int) pg_nextpower2_32((uint32) file->nbufs + 1);
	int		   *buckets;

	buckets = MemoryContextAlloc(file->context, nbuckets * sizeof(int));
	memset(buckets, -1, nbuckets * sizeof(int));
	if (file->buckets != NULL)
		pfree(file->buckets);
	file->buckets = buckets;
	file->bucketmask = nbuckets - 1;
	for (int i = 0; i < file->nbufs; i++)
	{
		BufFileBuffer *buf = &file->bufs[i];

		buf->bucketnext = -1;
		if (buf->blkno >= 0)
		{
			int		   *head = &file->buckets[buf->blkno & file->bucketmask];

			buf->bucketnext = *head;
			*head = i;
		}
	}
}

/*
 * BufFileIsStone
 *
 * Is block 'blkno' a stone of the walk?
 */
static inline bool
BufFileIsStone(BufFile *file, int64 blkno)
{
	for (int k = 0; k < file->nstones; k++)
	{
		if (file->stones[k] == blkno)
			return true;
	}
	return false;
}

/*
 * BufFileLruRemove
 *
 * Take buffer 'i' out of the LRU list.
 */
static inline void
BufFileLruRemove(BufFile *file, int i)
{
	BufFileBuffer *buf = &file->bufs[i];

	if (buf->lruprev >= 0)
		file->bufs[buf->lruprev].lrunext = buf->lrunext;
	else
	{
		Assert(file->lruhead == i);
		file->lruhead = buf->lrunext;
	}
	if (buf->lrunext >= 0)
		file->bufs[buf->lrunext].lruprev = buf->lruprev;
	else
	{
		Assert(file->lrutail == i);
		file->lrutail = buf->lruprev;
	}
	buf->lruprev = buf->lrunext = -1;
}

/*
 * BufFileLruAddHead
 *
 * Put buffer 'i', not in the LRU list, there as the most recently used.
 */
static inline void
BufFileLruAddHead(BufFile *file, int i)
{
	BufFileBuffer *buf = &file->bufs[i];

	buf->lruprev = -1;
	buf->lrunext = file->lruhead;
	if (file->lruhead >= 0)
		file->bufs[file->lruhead].lruprev = i;
	else
		file->lrutail = i;
	file->lruhead = i;
}

/*
 * BufFileLruAddTail
 *
 * Put buffer 'i', not in the LRU list, there as the first to be reused.
 */
static inline void
BufFileLruAddTail(BufFile *file, int i)
{
	BufFileBuffer *buf = &file->bufs[i];

	buf->lruprev = file->lrutail;
	buf->lrunext = -1;
	if (file->lrutail >= 0)
		file->bufs[file->lrutail].lrunext = i;
	else
		file->lruhead = i;
	file->lrutail = i;
}

#ifdef USE_ASSERT_CHECKING
/*
 * BufFileCheckPool
 *
 * Check that every buffer is in exactly one place, held, a stone or in the
 * LRU list, and that the walk agrees with that.
 */
static void
BufFileCheckPool(BufFile *file)
{
	int			nheld = 0;
	int			nlru = 0;
	int			prev = -1;

	for (int i = 0; i < file->nbufs; i++)
	{
		BufFileBuffer *buf = &file->bufs[i];

		Assert(buf->holds >= 0 && (buf->holds == 0 || buf->blkno >= 0));
		if (buf->holds > 0)
			nheld++;
	}
	Assert(nheld == file->nheld);
	Assert(file->lastbuf < 0 ||
		   (file->lastbuf < file->nbufs &&
			file->bufs[file->lastbuf].blkno == file->walkblk));
	Assert(file->nstones >= 0 && file->nstones <= BUFFILE_STONES);
	Assert(file->use_stones || file->nstones == 0);
	for (int k = 0; k < file->nstones; k++)
	{
		int			i = BufFileFindBuffer(file, file->stones[k]);

		Assert(i >= 0 && file->bufs[i].holds == 0);
		Assert(k == 0 || file->stones[k] != file->stones[0]);
		Assert(file->stones[k] != file->walkblk || k == file->nstones - 1);
	}

	/* The LRU list has exactly the other buffers, those with no block last */
	for (int i = file->lruhead; i >= 0; i = file->bufs[i].lrunext)
	{
		BufFileBuffer *buf = &file->bufs[i];

		Assert(buf->lruprev == prev);
		Assert(buf->holds == 0);
		Assert(buf->blkno < 0 || !BufFileIsStone(file, buf->blkno));
		Assert(buf->blkno < 0 || prev < 0 || file->bufs[prev].blkno >= 0);
		Assert(i != file->lastbuf || prev < 0);
		prev = i;
		nlru++;
	}
	Assert(prev == file->lrutail);
	Assert(nlru == file->nbufs - file->nheld - file->nstones);
}

/*
 * BufFileCountHolds
 *
 * The number of holds on block 'blkno', or on all blocks if it is -1, for a
 * caller's own assertions.
 */
int
BufFileCountHolds(BufFile *file, int64 blkno)
{
	int			holds = 0;

	for (int i = 0; i < file->nbufs; i++)
	{
		if (blkno < 0 || file->bufs[i].blkno == blkno)
			holds += file->bufs[i].holds;
	}
	return holds;
}
#else
#define BufFileCheckPool(file)	((void) 0)
#endif

/*
 * BufFileLimitBuffers
 *
 * Lower the number of buffers the file may have beyond those of held blocks
 * to 'nbufs', at least one, for a user that gains nothing from more, such as
 * one that opens a file per batch and passes through each in order.  A value
 * at or above the current limit is ignored.  Buffers past the limit are
 * written out and freed, stopping at one that is held.
 */
void
BufFileLimitBuffers(BufFile *file, int nbufs)
{
	nbufs = Max(nbufs, 1);
	if (nbufs >= file->maxunheld)
		return;

	/* Lower the limit after freeing the buffers, as a flush can fail */
	while (file->nbufs > file->nheld + nbufs)
	{
		int			i = file->nbufs - 1;
		BufFileBuffer *buf = &file->bufs[i];

		if (buf->holds > 0)
			break;
		BufFileFlushBuffer(file, buf);
		BufFileSetBlock(file, i, -1);
		BufFileLruRemove(file, i);
		pfree(buf->data);
		file->nbufs--;
		if (file->lastbuf == i)
			file->lastbuf = -1;
	}
	file->maxunheld = nbufs;
	BufFileCheckPool(file);
}

/*
 * BufFileUseSteppingStones
 *
 * Make walks over adjacent blocks stay on two buffers, so that the other
 * unheld buffers keep the blocks of scattered accesses; see the NOTES above.
 * It suits a caller that comes back to blocks it jumped to, but not one that
 * comes back to the blocks it has just walked over.
 */
void
BufFileUseSteppingStones(BufFile *file)
{
	file->use_stones = true;
}

/*
 * BufFileStartWalk
 *
 * End the walk and start one for another position, which the file was just
 * sought to; otherwise its first access would look like a jump from the old
 * one.  'blkno' is the block that position held until now, given up with
 * BufFileUnholdBlock(), or -1 if it held none.  A block given up is the new
 * walk's own, unless another position still holds it.  No data is read or
 * written.
 */
void
BufFileStartWalk(BufFile *file, int64 blkno)
{
	bool		own = blkno >= 0;

	/* The old walk's stones stay in the cache, the newest used last */
	while (file->nstones > 0)
		BufFileDropStone(file, file->stones[0]);

	file->walkblk = own ? blkno : file->pos / BLCKSZ;
	file->lastbuf = own ? BufFileFindBuffer(file, blkno) : -1;
	if (file->lastbuf >= 0 && file->bufs[file->lastbuf].holds == 0)
	{
		if (file->use_stones)
			BufFileAddStone(file, blkno);
		else if (file->lruhead != file->lastbuf)
			file->lastbuf = -1; /* the next access moves it to the head */
	}
	BufFileCheckPool(file);
}

/*
 * BufFileRestBlock
 *
 * The block to hold for a position that rests here: the block of the current
 * position.  But if the walk has just reached the end of a block and no buffer
 * has the next one yet, only the block it was in can be held.
 */
int64
BufFileRestBlock(BufFile *file)
{
	int64		blkno = file->pos / BLCKSZ;

	if (file->walkblk == blkno - 1 && BufFileFindBuffer(file, blkno) < 0 &&
		BufFileFindBuffer(file, file->walkblk) >= 0)
		return file->walkblk;
	return blkno;
}

/*
 * BufFileAddStone
 *
 * Make block 'blkno', which is a stone already or in the cache, the newest
 * stone.  There is room unless it is one already: a walk starts with at most
 * one, and a miss with two reuses one.
 */
static void
BufFileAddStone(BufFile *file, int64 blkno)
{
	if (!BufFileRemoveStone(file, blkno))
		BufFileLruRemove(file, BufFileFindBuffer(file, blkno));
	Assert(file->nstones < BUFFILE_STONES);
	file->stones[file->nstones++] = blkno;
}

/*
 * BufFilePassBlocks
 *
 * Move the walk over blocks 'first' to 'last', in the order of the walk, that
 * a read or write passed without a buffer; otherwise the next access would
 * look like a jump.  None of them becomes a stone, but a write may end on one.
 */
static void
BufFilePassBlocks(BufFile *file, int64 first, int64 last)
{
	if (first < file->walkblk - 1 || first > file->walkblk + 1)
		BufFileDropStone(file, file->walkblk);
	file->walkblk = last;
	file->lastbuf = -1;
	if (BufFileIsStone(file, last))
		BufFileAddStone(file, last);
}

/*
 * BufFileRemoveStone
 *
 * Take block 'blkno' out of the stones and return true, if it is one.  The
 * caller has another place for its buffer.
 */
static bool
BufFileRemoveStone(BufFile *file, int64 blkno)
{
	for (int k = 0; k < file->nstones; k++)
	{
		if (file->stones[k] == blkno)
		{
			memmove(&file->stones[k], &file->stones[k + 1],
					(file->nstones - k - 1) * sizeof(int64));
			file->nstones--;
			return true;
		}
	}
	return false;
}

/*
 * BufFileDropStone
 *
 * Leave block 'blkno' in the cache, if it is a stone.  A position may come
 * back to it, so it is the most recently used there.
 */
static void
BufFileDropStone(BufFile *file, int64 blkno)
{
	if (BufFileRemoveStone(file, blkno))
		BufFileLruAddHead(file, BufFileFindBuffer(file, blkno));
}

/*
 * BufFileTellBlock
 *
 * The block of the current position.
 */
int64
BufFileTellBlock(BufFile *file)
{
	return BufFilePosBlock(file->pos);
}

/*
 * BufFileHoldBlock
 *
 * Keep the buffer of block 'blkno' from being reused until
 * BufFileUnholdBlock(); the pool may grow by a buffer for each block held.
 * Returns false, holding nothing, if no buffer has the block: a hold never
 * reads.  Holds are counted by block, and only a truncation that drops the
 * block drops them.
 */
bool
BufFileHoldBlock(BufFile *file, int64 blkno)
{
	int			i = BufFileFindBuffer(file, blkno);

	if (i < 0)
		return false;
	if (file->bufs[i].holds++ == 0)
	{
		file->nheld++;

		/* Neither a stone nor in the cache, so no other block gets the buffer */
		if (!BufFileRemoveStone(file, blkno))
			BufFileLruRemove(file, i);
	}
	BufFileCheckPool(file);
	return true;
}

/*
 * BufFileUnholdBlock
 *
 * Give up a hold that BufFileHoldBlock() took on block 'blkno'.  With its
 * last hold gone the block stays in its buffer, as the most recently used.
 */
void
BufFileUnholdBlock(BufFile *file, int64 blkno)
{
	int			i = BufFileFindBuffer(file, blkno);

	Assert(i >= 0 && file->bufs[i].holds > 0);
	if (i >= 0 && file->bufs[i].holds > 0 && --file->bufs[i].holds == 0)
	{
		file->nheld--;
		BufFileLruAddHead(file, i);

		/*
		 * The walk's buffer is no longer the first in the list, so have the
		 * next access update the order rather than take a fast path.
		 */
		if (file->lastbuf != i)
			file->lastbuf = -1;
	}
	BufFileCheckPool(file);
}

/*
 * BufFileReadAt
 *
 * Read up to 'size' bytes into 'dest' from 'offset' of component file
 * 'fileno', stopping at its end.  Returns the number of bytes read, which is
 * zero for a component file that does not exist yet.  The BufFile's position
 * and buffers are not touched.
 */
static size_t
BufFileReadAt(BufFile *file, int fileno, pgoff_t offset, void *dest,
			  size_t size)
{
	File		thisfile;
	size_t		done = 0;

	if (fileno >= file->numFiles)
		return 0;
	thisfile = file->files[fileno];

	/*
	 * The caller may take what is missing for a hole, so a short read is not
	 * the end of the file until one returns nothing.
	 */
	while (done < size)
	{
		instr_time	io_start;
		instr_time	io_time;
		ssize_t		rc;

		if (track_io_timing)
			INSTR_TIME_SET_CURRENT(io_start);
		else
			INSTR_TIME_SET_ZERO(io_start);

		rc = FileRead(thisfile,
					  (char *) dest + done,
					  size - done,
					  offset + done,
					  WAIT_EVENT_BUFFILE_READ);
		if (rc < 0)
			ereport(ERROR,
					(errcode_for_file_access(),
					 errmsg("could not read file \"%s\": %m",
							FilePathName(thisfile))));

		if (track_io_timing)
		{
			INSTR_TIME_SET_CURRENT(io_time);
			INSTR_TIME_ACCUM_DIFF(pgBufferUsage.temp_blk_read_time, io_time, io_start);
		}

		if (rc == 0)
			break;
		done += rc;
	}

	return done;
}

/*
 * BufFileReadLimit
 *
 * Where reads stop: the logical size, not the end of the file on disk, as data
 * may still be only in buffers.  While the size is not known there is no limit
 * here, and a read stops where the file on disk does.
 */
static inline int64
BufFileReadLimit(BufFile *file)
{
	return file->size >= 0 ? file->size : PG_INT64_MAX;
}

/*
 * BufFileAddRange
 *
 * Widen the range [*lo, *hi) to cover [off, end).  An empty range may sit at
 * any offset, so it is replaced rather than widened.
 */
static inline void
BufFileAddRange(int *lo, int *hi, int off, int end)
{
	if (*lo == *hi)
	{
		*lo = off;
		*hi = end;
	}
	else
	{
		*lo = Min(*lo, off);
		*hi = Max(*hi, end);
	}
}

/*
 * BufFileCopyToBuffer
 *
 * Copy 'n' bytes into a buffer at 'off', which must touch or overlap its valid
 * bytes unless it has none, and add them to its dirty bytes.
 */
static inline void
BufFileCopyToBuffer(BufFileBuffer *buf, int off, const void *src, int n)
{
	Assert(off + n <= BLCKSZ);
	Assert(buf->validlo == buf->validhi ||
		   (off <= buf->validhi && off + n >= buf->validlo));

	memcpy(buf->data + off, src, n);
	BufFileAddRange(&buf->validlo, &buf->validhi, off, off + n);
	BufFileAddRange(&buf->dirtylo, &buf->dirtyhi, off, off + n);
}

/*
 * BufFileFindBuffer
 *
 * Return the index of the buffer that has block 'blkno', or -1.
 */
static inline int
BufFileFindBuffer(BufFile *file, int64 blkno)
{
	if (file->lastbuf >= 0 && file->bufs[file->lastbuf].blkno == blkno)
		return file->lastbuf;
	if (file->buckets == NULL)
		return -1;				/* no buffer yet */
	for (int i = file->buckets[blkno & file->bucketmask]; i >= 0;
		 i = file->bufs[i].bucketnext)
	{
		if (file->bufs[i].blkno == blkno)
			return i;
	}
	return -1;
}

/*
 * BufFileSetBlock
 *
 * Give buffer 'i' block 'blkno', or no block if it is -1, keeping its hash
 * chain current.  Holds on the block it had are dropped, which only a
 * truncation does to a held block, and so is a stone on it.  The buffer is
 * then the most recently used, or the first to be reused if it has no block.
 */
static void
BufFileSetBlock(BufFile *file, int i, int64 blkno)
{
	BufFileBuffer *buf = &file->bufs[i];

	if (buf->blkno >= 0)
	{
		int		   *link = &file->buckets[buf->blkno & file->bucketmask];

		while (*link != i)
			link = &file->bufs[*link].bucketnext;
		*link = buf->bucketnext;
	}
	if (buf->holds > 0)
		file->nheld--;
	else if (buf->blkno < 0 || !BufFileRemoveStone(file, buf->blkno))
		BufFileLruRemove(file, i);
	buf->blkno = blkno;
	buf->holds = 0;
	buf->bucketnext = -1;
	if (blkno < 0)
		BufFileLruAddTail(file, i);
	else
	{
		int		   *head = &file->buckets[blkno & file->bucketmask];

		buf->bucketnext = *head;
		*head = i;
		BufFileLruAddHead(file, i);
	}
}

/*
 * BufFileLoad
 *
 * Read the bytes [lo, hi) of block 'blkno' into the same place in a buffer,
 * and return how many from 'lo' are valid.  While the logical size is known
 * that is all of them, with holes and bytes past the size read as zeros;
 * otherwise it is as many as the file on disk has.  Sets *didread if
 * anything was read from the file, so that the caller counts the block once.
 */
static int
BufFileLoad(BufFile *file, BufFileBuffer *buf, int64 blkno, int lo, int hi,
			bool *didread)
{
	int64		start = BufFileBlockStart(blkno);
	int			ondisk = (int) Max(lo, Min(hi, BufFileReadLimit(file) - start));
	size_t		nread = 0;

	if (ondisk > lo)
	{
		nread = BufFileReadAt(file, BufFilePosFile(start),
							  BufFilePosOffset(start) + lo, buf->data + lo,
							  ondisk - lo);
		if (nread > 0)
			*didread = true;
	}
	if (file->size < 0)
		return (int) nread;
	memset(buf->data + lo + nread, 0, hi - lo - nread);
	return hi - lo;
}

/*
 * BufFileLoadForRead
 *
 * Fill in what a buffer lacks at either end of its block, up to the logical
 * size (or, while that is not known, as far as the file on disk goes), for a
 * read.  The bytes already valid may be newer than the file, so they are not
 * read again.
 */
static void
BufFileLoadForRead(BufFile *file, BufFileBuffer *buf)
{
	int64		start = BufFileBlockStart(buf->blkno);
	int			want = (int) Min(BLCKSZ, BufFileReadLimit(file) - start);
	bool		didread = false;

	if (buf->validlo == buf->validhi)
		buf->validlo = buf->validhi = 0;
	if (buf->validlo > 0)
	{
		/* Only a write leaves the start of a block out, and it knows the size */
		Assert(file->size >= 0);
		(void) BufFileLoad(file, buf, buf->blkno, 0, buf->validlo, &didread);
		buf->validlo = 0;
	}
	if (buf->validhi < want)
		buf->validhi += BufFileLoad(file, buf, buf->blkno, buf->validhi, want,
									&didread);
	if (didread)
		pgBufferUsage.temp_blks_read++;
}

/*
 * BufFileAddBuffer
 *
 * Add a buffer with no block to the pool, and return its index.
 */
static int
BufFileAddBuffer(BufFile *file)
{
	BufFileBuffer *buf;
	char	   *data;
	int			i;

	/*
	 * Grow the arrays first and allocate the data last, so that a failure
	 * leaves the pool usable and nothing unreferenced.  Temporary files do
	 * not use direct I/O, so the data needs no alignment padding.
	 */
	if (file->buckets == NULL || file->nbufs > file->bucketmask)
		BufFileRehash(file);
	if (file->bufs == NULL)
		file->bufs = MemoryContextAlloc(file->context, sizeof(BufFileBuffer));
	else
		file->bufs = repalloc_array(file->bufs, BufFileBuffer,
									file->nbufs + 1);
	data = MemoryContextAlloc(file->context, BLCKSZ);
	i = file->nbufs++;
	buf = &file->bufs[i];
	buf->blkno = -1;
	buf->validlo = buf->validhi = 0;
	buf->dirtylo = buf->dirtyhi = 0;
	buf->holds = 0;
	buf->bucketnext = -1;
	buf->data = data;
	BufFileLruAddTail(file, i);
	return i;
}

/*
 * BufFileTakeBuffer
 *
 * Choose a buffer for a block that none has, the one least worth keeping
 * first: the oldest stone other than the block the walk is on; a buffer with no
 * block; a new one, if the pool may grow; the least recently used buffer of
 * the cache.  If there is none of these, as with a limit of one unheld buffer,
 * it is the stone the walk is on.
 */
static int
BufFileTakeBuffer(BufFile *file)
{
	int			tail = file->lrutail;

	for (int k = 0; k < file->nstones; k++)
	{
		if (file->stones[k] != file->walkblk)
		{
			int			i = BufFileFindBuffer(file, file->stones[k]);

			Assert(i >= 0 && file->bufs[i].holds == 0);
			return i;
		}
	}

	/* Add one if the pool may grow and no empty one is last in the list */
	if (file->nbufs < file->nheld + file->maxunheld &&
		(tail < 0 || file->bufs[tail].blkno >= 0))
		return BufFileAddBuffer(file);
	if (tail >= 0)
		return tail;
	Assert(BufFileIsStone(file, file->walkblk));
	return BufFileFindBuffer(file, file->walkblk);
}

/*
 * BufFileGetBuffer
 *
 * Return the buffer that has block 'blkno', taking one for it if none has,
 * and move the walk there.  For a read it has the bytes [off, end) on
 * return, as far as the file has them; for a write the caller fills it.  A
 * buffer taken from another block is written out first if dirty.
 */
static BufFileBuffer *
BufFileGetBuffer(BufFile *file, int64 blkno, int off, int end, bool write)
{
	int			i = BufFileFindBuffer(file, blkno);
	int64		from = file->walkblk;
	BufFileBuffer *buf;

	/* The walk may come back after a jump, so leave its block in the cache */
	if (blkno < from - 1 || blkno > from + 1)
		BufFileDropStone(file, from);

	if (i < 0)
	{
		i = BufFileTakeBuffer(file);
		buf = &file->bufs[i];
		BufFileFlushBuffer(file, buf);

		/* If the load below fails, the old contents must not look valid */
		BufFileSetBlock(file, i, blkno);
		buf->validlo = buf->validhi = 0;

		/* A block the walk took a buffer for is its own */
		if (file->use_stones)
			BufFileAddStone(file, blkno);
	}
	else if (BufFileIsStone(file, blkno))
	{
		/* Stepping back onto a stone makes it the newest */
		if (blkno != from)
			BufFileAddStone(file, blkno);
	}
	else if (file->bufs[i].holds == 0 && file->lruhead != i)
	{
		BufFileLruRemove(file, i);
		BufFileLruAddHead(file, i);
	}

	file->walkblk = blkno;
	file->lastbuf = i;
	buf = &file->bufs[i];
	BufFileCheckPool(file);

	/* A write is about to replace the bytes, so it loads nothing */
	if (!write && (off < buf->validlo || end > buf->validhi))
		BufFileLoadForRead(file, buf);
	return buf;
}

/*
 * BufFileFillGap
 *
 * Fill the space between a buffer's valid bytes and [off, end) before a write
 * there that does not touch them.  A buffer has just one range of each kind, so
 * garbage left in between would be read, or written to the file.
 */
static void
BufFileFillGap(BufFile *file, BufFileBuffer *buf, int off, int end)
{
	bool		didread = false;

	if (buf->validlo == buf->validhi)
		return;
	if (off > buf->validhi)
	{
		(void) BufFileLoad(file, buf, buf->blkno, buf->validhi, off, &didread);
		buf->validhi = off;
	}
	else if (end < buf->validlo)
	{
		(void) BufFileLoad(file, buf, buf->blkno, end, buf->validlo, &didread);
		buf->validlo = end;
	}
	if (didread)
		pgBufferUsage.temp_blks_read++;
}

/*
 * BufFileDirectRunEnd
 *
 * The end of the whole blocks from 'start', a block boundary, up to 'end' that
 * one read can take straight from the file.  It stops before a block that is in
 * a buffer, which may be newer than the file, and at the end of the component
 * file.  The caller has checked the block at 'start'.
 */
static int64
BufFileDirectRunEnd(BufFile *file, int64 start, int64 end)
{
	int64		segend = BufFileLogicalPos((int64) BufFilePosFile(start) + 1, 0);
	int64		stop = start + BLCKSZ;

	while (stop + BLCKSZ <= end && stop < segend &&
		   BufFileFindBuffer(file, stop / BLCKSZ) < 0)
		stop += BLCKSZ;
	return stop;
}

/*
 * BufFileReadBlocks
 *
 * Read the whole blocks [start, stop), which no buffer has and which lie in
 * one component file, straight into 'dest', stopping at the logical end of
 * the file, and return the number of bytes read, at least one if the size is
 * known.  Holes read as zeros; while the size is not known, the read stops
 * where the file on disk ends.
 */
static size_t
BufFileReadBlocks(BufFile *file, int64 start, int64 stop, void *dest)
{
	size_t		want;
	size_t		nread;

	Assert(start % BLCKSZ == 0 && start < BufFileReadLimit(file));

	want = Min(stop, BufFileReadLimit(file)) - start;
	nread = BufFileReadAt(file, BufFilePosFile(start), BufFilePosOffset(start),
						  dest, want);
	pgBufferUsage.temp_blks_read += (nread + BLCKSZ - 1) / BLCKSZ;
	if (file->size < 0)
		return nread;
	if (nread < want)
		memset((char *) dest + nread, 0, want - nread);
	return want;
}

/*
 * BufFileKnownSize
 *
 * The logical size.  Reading through a file opened read-only does not need it,
 * so for such a file it is taken from disk the first time it is asked for.
 */
static int64
BufFileKnownSize(BufFile *file)
{
	if (file->size < 0)
		file->size = BufFileDiskSize(file);
	return file->size;
}

/*
 * Write 'nbytes' at logical offset 'start', which lie within one component
 * file.  That file is added here if this is its first data.
 */
static void
BufFileWriteAt(BufFile *file, int64 start, const void *src, size_t nbytes)
{
	int			fileno = BufFilePosFile(start);
	pgoff_t		offset = BufFilePosOffset(start);
	size_t		done = 0;
	File		thisfile;

	Assert(BufFilePosFile(start + nbytes - 1) == fileno);

	while (fileno >= file->numFiles)
		extendBufFile(file);
	thisfile = file->files[fileno];

	while (done < nbytes)
	{
		instr_time	io_start;
		instr_time	io_time;
		ssize_t		rc;

		if (track_io_timing)
			INSTR_TIME_SET_CURRENT(io_start);
		else
			INSTR_TIME_SET_ZERO(io_start);

		rc = FileWrite(thisfile,
					   (const char *) src + done,
					   nbytes - done,
					   offset + done,
					   WAIT_EVENT_BUFFILE_WRITE);
		if (rc <= 0)
			ereport(ERROR,
					(errcode_for_file_access(),
					 errmsg("could not write to file \"%s\": %m",
							FilePathName(thisfile))));

		if (track_io_timing)
		{
			INSTR_TIME_SET_CURRENT(io_time);
			INSTR_TIME_ACCUM_DIFF(pgBufferUsage.temp_blk_write_time, io_time, io_start);
		}

		done += rc;
	}
}

/*
 * BufFileFlushBuffer
 *
 * Write out a buffer's dirty bytes, and only those: the others may never have
 * been read from the file.
 */
static void
BufFileFlushBuffer(BufFile *file, BufFileBuffer *buf)
{
	if (buf->dirtylo == buf->dirtyhi)
		return;

	BufFileWriteAt(file, BufFileBlockStart(buf->blkno) + buf->dirtylo,
				   buf->data + buf->dirtylo, buf->dirtyhi - buf->dirtylo);
	pgBufferUsage.temp_blks_written++;
	buf->dirtylo = buf->dirtyhi = 0;
}

/*
 * BufFileRead variants
 *
 * Like fread() except we assume 1-byte element size and report I/O errors via
 * ereport().
 *
 * If 'exact' is true, then an error is also raised if the number of bytes
 * read is not exactly 'size' (no short reads).  If 'exact' and 'eofOK' are
 * true, then reading zero bytes is ok.
 */
static size_t
BufFileReadCommon(BufFile *file, void *ptr, size_t size, bool exact, bool eofOK)
{
	size_t		start_size = size;
	size_t		nread = 0;
	size_t		nthistime;

	/* The buffer last used often has the whole request */
	if (file->lastbuf >= 0)
	{
		BufFileBuffer *buf = &file->bufs[file->lastbuf];
		int64		off = file->pos - BufFileBlockStart(buf->blkno);

		Assert(file->size < 0 || buf->validlo == buf->validhi ||
			   BufFileBlockStart(buf->blkno) + buf->validhi <= file->size);
		if (off >= buf->validlo && off + (int64) size <= buf->validhi)
		{
			memcpy(ptr, buf->data + off, size);
			file->pos += size;
			return size;
		}
	}

	while (size > 0 && file->pos < BufFileReadLimit(file))
	{
		int64		blkno = file->pos / BLCKSZ;
		int			off = (int) (file->pos - BufFileBlockStart(blkno));

		/*
		 * A block the request covers only in part is shared with what
		 * precedes or follows, which is likely read next, so it goes through
		 * a buffer.
		 */
		if (off == 0 && size >= BLCKSZ &&
			BufFileFindBuffer(file, blkno) < 0)
		{
			nthistime = BufFileReadBlocks(file, file->pos,
										  BufFileDirectRunEnd(file, file->pos,
															  file->pos + (int64) size),
										  ptr);
			if (nthistime == 0)
				break;			/* the end of a file of unknown size */
			BufFilePassBlocks(file, blkno,
							  (file->pos + (int64) nthistime - 1) / BLCKSZ);
		}
		else
		{
			BufFileBuffer *buf;
			int			end = off + (int) Min(size, (size_t) (BLCKSZ - off));

			end = (int) Min(end, BufFileReadLimit(file) - BufFileBlockStart(blkno));
			buf = BufFileGetBuffer(file, blkno, off, end, false);
			end = Min(end, buf->validhi);
			if (end <= off)
				break;			/* the end of a file of unknown size */
			nthistime = end - off;
			memcpy(ptr, buf->data + off, nthistime);
		}

		file->pos += nthistime;
		ptr = (char *) ptr + nthistime;
		size -= nthistime;
		nread += nthistime;
	}

	if (exact &&
		(nread != start_size && !(nread == 0 && eofOK)))
		ereport(ERROR,
				errcode_for_file_access(),
				file->name ?
				errmsg("could not read from file set \"%s\": read only %zu of %zu bytes",
					   file->name, nread, start_size) :
				errmsg("could not read from temporary file: read only %zu of %zu bytes",
					   nread, start_size));

	return nread;
}

/*
 * Legacy interface where the caller needs to check for end of file or short
 * reads.
 */
size_t
BufFileRead(BufFile *file, void *ptr, size_t size)
{
	return BufFileReadCommon(file, ptr, size, false, false);
}

/*
 * Require read of exactly the specified size.
 */
void
BufFileReadExact(BufFile *file, void *ptr, size_t size)
{
	BufFileReadCommon(file, ptr, size, true, false);
}

/*
 * Require read of exactly the specified size, but optionally allow end of
 * file (in which case 0 is returned).
 */
size_t
BufFileReadMaybeEOF(BufFile *file, void *ptr, size_t size, bool eofOK)
{
	return BufFileReadCommon(file, ptr, size, true, eofOK);
}

/*
 * BufFilePeekBackward
 *
 * Read exactly 'size' bytes that end 'skip' bytes before the current
 * position, without moving the position.  Returns 'size', or 0 if the
 * position is the start of the file.  It is an error for any of the request
 * to lie outside the file.
 *
 * 'skip' covers trailing bytes that a caller walking backward through records
 * need not read, such as tuplestore's length word after each tuple.  The
 * request is read from its end back, so the buffer last used is the one the
 * next backward read reaches first.
 */
size_t
BufFilePeekBackward(BufFile *file, void *ptr, size_t size, size_t skip)
{
	int64		reqend = file->pos - (int64) skip;
	int64		reqstart = reqend - (int64) size;
	int64		end = reqend;

	if (file->pos == 0)
		return 0;

	/* Nothing of the request can be read if it is not all in the file */
	if (reqstart < 0 || reqend > BufFileKnownSize(file))
		ereport(ERROR,
				errcode_for_file_access(),
				file->name ?
				errmsg("could not read from file set \"%s\": read only %zu of %zu bytes",
					   file->name, (size_t) 0, size) :
				errmsg("could not read from temporary file: read only %zu of %zu bytes",
					   (size_t) 0, size));

	/* The buffer last used often has the whole request */
	if (file->lastbuf >= 0)
	{
		BufFileBuffer *buf = &file->bufs[file->lastbuf];
		int64		start = BufFileBlockStart(buf->blkno);

		if (reqstart >= start + buf->validlo && reqend <= start + buf->validhi)
		{
			memcpy(ptr, buf->data + (reqstart - start), size);
			return size;
		}
	}

	while (end > reqstart)
	{
		int64		blkno = (end - 1) / BLCKSZ;
		int64		start = BufFileBlockStart(blkno);
		int64		lo = Max(reqstart, start);

		if (lo == start && end == start + BLCKSZ &&
			BufFileFindBuffer(file, blkno) < 0)
		{
			/* Extend the run of whole blocks back within the component file */
			int64		segstart = BufFileLogicalPos(BufFilePosFile(start), 0);

			size_t		nread PG_USED_FOR_ASSERTS_ONLY;

			while (lo - BLCKSZ >= reqstart && lo > segstart &&
				   BufFileFindBuffer(file, lo / BLCKSZ - 1) < 0)
				lo -= BLCKSZ;
			nread = BufFileReadBlocks(file, lo, end,
									  (char *) ptr + (lo - reqstart));
			Assert(nread == (size_t) (end - lo));
			BufFilePassBlocks(file, blkno, lo / BLCKSZ);
		}
		else
		{
			BufFileBuffer *buf = BufFileGetBuffer(file, blkno,
												  (int) (lo - start),
												  (int) (end - start),
												  false);

			Assert(start + buf->validlo <= lo && end <= start + buf->validhi);
			memcpy((char *) ptr + (lo - reqstart), buf->data + (lo - start),
				   end - lo);
		}
		end = lo;
	}

	return size;
}

/*
 * Give every segment from the one the file ends in up to 'end', which starts a
 * segment, its full length: once the file is opened read-only, a read stops at
 * a short one.  Only the last byte is written, so the rest reads as zeros and
 * may be sparse, but fd.c charges the full length against temp_file_limit.
 */
static void
BufFileFillSegments(BufFile *file, int64 end)
{
	char		zero = 0;

	Assert(BufFilePosOffset(end) == 0);

	for (int fileno = BufFilePosFile(file->size);
		 fileno < BufFilePosFile(end); fileno++)
	{
		/* Nothing has been written there, the buffers included */
		Assert(BufFileLogicalPos(fileno + 1, 0) - 1 >= file->size);
		CHECK_FOR_INTERRUPTS();

		while (fileno >= file->numFiles)
			extendBufFile(file);
		if (FileWrite(file->files[fileno], &zero, 1,
					  MAX_PHYSICAL_FILESIZE - 1,
					  WAIT_EVENT_BUFFILE_WRITE) != 1)
			ereport(ERROR,
					(errcode_for_file_access(),
					 errmsg("could not write to file \"%s\": %m",
							FilePathName(file->files[fileno]))));
	}
}

/*
 * BufFileCopyToBuffers
 *
 * After whole blocks [start, start + n) were written from 'src' straight to the
 * file, make the buffers that have any of them match.  Old contents left there
 * would be read later, or written over the new.
 */
static void
BufFileCopyToBuffers(BufFile *file, int64 start, const char *src, int64 n)
{
	for (int64 blkno = start / BLCKSZ; blkno < (start + n) / BLCKSZ; blkno++)
	{
		int			i = BufFileFindBuffer(file, blkno);

		if (i >= 0)
		{
			BufFileBuffer *buf = &file->bufs[i];

			memcpy(buf->data, src + (blkno * BLCKSZ - start), BLCKSZ);
			buf->validlo = 0;
			buf->validhi = BLCKSZ;
			buf->dirtylo = buf->dirtyhi = 0;
		}
	}
}

/*
 * BufFileWrite
 *
 * Like fwrite() except we assume 1-byte element size and report errors via
 * ereport().
 */
void
BufFileWrite(BufFile *file, const void *ptr, size_t size)
{
	size_t		nthistime;
	int64		segstart;

	if (file->readOnly)
		elog(ERROR, "cannot write to read-only BufFile");
	Assert(file->size >= 0);

	/*
	 * Fast path: the write fits in the block of the buffer last used and
	 * starts right after its valid bytes, so it only moves their end.
	 */
	if (file->lastbuf >= 0 && size > 0)
	{
		BufFileBuffer *buf = &file->bufs[file->lastbuf];
		int64		off = file->pos - BufFileBlockStart(buf->blkno);

		if (off == buf->validhi && size <= (size_t) (BLCKSZ - off))
		{
			memcpy(buf->data + off, ptr, size);
			if (buf->dirtylo == buf->dirtyhi)
				buf->dirtylo = (int) off;
			buf->validhi = buf->dirtyhi = (int) (off + size);
			file->pos += size;
			file->size = Max(file->size, file->pos);
			return;
		}
	}

	/*
	 * Every segment before the one written must have its full length (see
	 * BufFileFillSegments).
	 */
	segstart = BufFileLogicalPos(BufFilePosFile(file->pos), 0);
	if (size > 0 && file->size < segstart)
		BufFileFillSegments(file, segstart);

	while (size > 0)
	{
		int64		blkno = file->pos / BLCKSZ;
		int			off = (int) (file->pos - BufFileBlockStart(blkno));

		if (off == 0 && size >= BLCKSZ)
		{
			int64		segend = BufFileLogicalPos((int64) BufFilePosFile(file->pos) + 1,
												   0);
			int64		stop = file->pos + (int64) (size - size % BLCKSZ);

			/*
			 * Write whole blocks straight to the file, up to the segment end.
			 * Buffers that have any of them must then match the file.
			 */
			stop = Min(stop, segend);
			nthistime = stop - file->pos;
			BufFileWriteAt(file, file->pos, ptr, nthistime);
			pgBufferUsage.temp_blks_written += nthistime / BLCKSZ;
			BufFileCopyToBuffers(file, file->pos, ptr, nthistime);
			BufFilePassBlocks(file, blkno,
							  (file->pos + (int64) nthistime) / BLCKSZ - 1);
		}
		else
		{
			BufFileBuffer *buf;

			nthistime = Min(size, BLCKSZ - off);
			buf = BufFileGetBuffer(file, blkno, off, off + (int) nthistime,
								   true);
			BufFileFillGap(file, buf, off, off + (int) nthistime);
			BufFileCopyToBuffer(buf, off, ptr, (int) nthistime);
		}

		file->pos += nthistime;
		file->size = Max(file->size, file->pos);
		ptr = (const char *) ptr + nthistime;
		size -= nthistime;
	}
}

/*
 * BufFileFlush
 *
 * Like fflush(), except that I/O errors are reported with ereport().
 */
static void
BufFileFlush(BufFile *file)
{
	for (int i = 0; i < file->nbufs; i++)
		BufFileFlushBuffer(file, &file->bufs[i]);
}

/*
 * BufFileSeekPos
 *
 * Like fseek(), with a byte offset into the logical file.  No data is read
 * or written.  Positions past the end are allowed up to BUFFILE_MAX_POS; a
 * read there gets nothing and a write leaves a hole.
 *
 * Result is 0 if OK, EOF if the position would be negative or past that
 * limit, in which case the logical position is not moved.
 */
int
BufFileSeekPos(BufFile *file, int64 offset, int whence)
{
	int64		newPos;

	switch (whence)
	{
		case SEEK_SET:
			newPos = offset;
			break;
		case SEEK_CUR:
			if (pg_add_s64_overflow(file->pos, offset, &newPos))
				return EOF;
			break;
		case SEEK_END:
			if (pg_add_s64_overflow(BufFileKnownSize(file), offset, &newPos))
				return EOF;
			break;
		default:
			elog(ERROR, "invalid whence: %d", whence);
			return EOF;
	}
	if (newPos < 0 || newPos > BUFFILE_MAX_POS)
		return EOF;

	/* Seek is OK! */
	file->pos = newPos;
	return 0;
}

/*
 * BufFileSeek
 *
 * Like BufFileSeekPos(), with an absolute position given as a segment number
 * and an offset in it.  A relative seek uses only the offset, and a seek to
 * the end ignores both.
 */
int
BufFileSeek(BufFile *file, int fileno, pgoff_t offset, int whence)
{
	switch (whence)
	{
		case SEEK_SET:
			{
				int64		pos;

				if (fileno < 0 ||
					pg_add_s64_overflow(BufFileLogicalPos(fileno, 0), offset,
										&pos))
					return EOF;
				return BufFileSeekPos(file, pos, SEEK_SET);
			}
		case SEEK_END:
			return BufFileSeekPos(file, 0, SEEK_END);
		default:
			return BufFileSeekPos(file, offset, whence);
	}
}

/*
 * BufFileTellPos
 *
 * Like ftell(): the position in bytes from the start of the logical file.
 */
int64
BufFileTellPos(BufFile *file)
{
	return file->pos;
}

/*
 * BufFileTell
 *
 * Like BufFileTellPos(), as a segment number and an offset in it.  The offset
 * is always less than MAX_PHYSICAL_FILESIZE: the end of a full segment is
 * reported as the start of the next one, which may not exist yet.
 */
void
BufFileTell(BufFile *file, int *fileno, pgoff_t *offset)
{
	*fileno = BufFilePosFile(file->pos);
	*offset = BufFilePosOffset(file->pos);
}

/*
 * BufFileSeekBlock --- block-oriented seek
 *
 * Performs absolute seek to the start of the n'th BLCKSZ-sized block of
 * the file.
 *
 * Result is 0 if OK, EOF if not.  Logical position is not moved if an
 * impossible seek is attempted.
 */
int
BufFileSeekBlock(BufFile *file, int64 blknum)
{
	int64		pos;

	if (pg_mul_s64_overflow(blknum, BLCKSZ, &pos))
		return EOF;
	return BufFileSeekPos(file, pos, SEEK_SET);
}

/*
 * Returns the logical size of the given BufFile, in bytes, including data
 * still in buffers and any holes.  ereport()s on failure.
 */
int64
BufFileSize(BufFile *file)
{
	return BufFileKnownSize(file);
}

/*
 * Size of the file on disk, from the size of its last physical file.
 * ereport()s on failure.  Caller must have no dirty buffers; an appended
 * target has its size set by BufFileAppend().
 */
static int64
BufFileDiskSize(BufFile *file)
{
	int64		lastFileSize;

	lastFileSize = FileSize(file->files[file->numFiles - 1]);
	if (lastFileSize < 0)
		ereport(ERROR,
				(errcode_for_file_access(),
				 errmsg("could not determine size of temporary file \"%s\" from BufFile \"%s\": %m",
						FilePathName(file->files[file->numFiles - 1]),
						file->name)));

	return BufFileLogicalPos(file->numFiles - 1, lastFileSize);
}

/*
 * Append the contents of the source file to the end of the target file.
 *
 * Note that operation subsumes ownership of underlying resources from
 * "source".  Caller should never call BufFileClose against source having
 * called here first.  Resource owners for source and target must match,
 * too.
 *
 * This operation works by manipulating lists of segment files, so the
 * file content is always appended at a MAX_PHYSICAL_FILESIZE-aligned
 * boundary, typically creating empty holes before the boundary.  These
 * areas do not contain any interesting data, and read as zeros.  The target
 * becomes read-only.
 *
 * Returns the block number within target where the contents of source
 * begins.  Caller should apply this as an offset when working off block
 * positions that are in terms of the original BufFile space.
 */
int64
BufFileAppend(BufFile *target, BufFile *source)
{
	int64		startBlock;
	int			newNumFiles;
	int			i;

	Assert(source->readOnly);

	if (target->resowner != source->resowner)
		elog(ERROR, "could not append BufFile with non-matching resource owner");

	/* Buffered data's segment must exist before others follow it */
	BufFileFlush(target);
	(void) BufFileKnownSize(target);

	/* The segments that follow are the source's, which is read-only */
	target->readOnly = true;

	startBlock = (int64) target->numFiles * BUFFILE_SEG_SIZE;
	newNumFiles = target->numFiles + source->numFiles;

	target->files = repalloc_array(target->files, File, newNumFiles);
	for (i = target->numFiles; i < newNumFiles; i++)
		target->files[i] = source->files[i - target->numFiles];
	target->size = BufFileLogicalPos(target->numFiles, 0) +
		BufFileKnownSize(source);
	target->numFiles = newNumFiles;

	return startBlock;
}

/*
 * BufFileTruncatePos
 *
 * Truncate a BufFile to the given size.
 */
void
BufFileTruncatePos(BufFile *file, int64 size)
{
	/* The last component file that stays, and where it ends */
	int			fileno = size > 0 ? BufFilePosFile(size - 1) : 0;
	pgoff_t		offset = (pgoff_t) (size - BufFileLogicalPos(fileno, 0));

	Assert(!file->readOnly);
	Assert(size >= 0 && (file->fileset != NULL || size <= file->size));

	/*
	 * Flush any unwritten data, but only for a fileset's file, which others
	 * may open later.  A temporary file may be cut to undo a write that
	 * failed, and a write here could fail the same way.
	 */
	if (file->fileset != NULL)
		BufFileFlush(file);

	/* Drop what the buffers have past size */
	for (int i = 0; i < file->nbufs; i++)
	{
		BufFileBuffer *buf = &file->bufs[i];
		int64		keep;

		if (buf->blkno < 0)
			continue;
		keep = size - BufFileBlockStart(buf->blkno);
		if (keep <= 0)
		{
			BufFileSetBlock(file, i, -1);
			buf->validlo = buf->validhi = 0;
			buf->dirtylo = buf->dirtyhi = 0;
			if (file->lastbuf == i)
				file->lastbuf = -1;
			continue;
		}
		buf->validhi = Min(buf->validhi, keep);
		buf->validlo = Min(buf->validlo, buf->validhi);
		buf->dirtyhi = Min(buf->dirtyhi, keep);
		if (buf->dirtylo >= buf->dirtyhi)
			buf->dirtylo = buf->dirtyhi = 0;
	}

	/* Delete the component files past size */
	while (file->numFiles - 1 > fileno)
	{
		FileClose(file->files[--file->numFiles]);
		if (file->fileset != NULL)
		{
			char		segment_name[MAXPGPATH];

			FileSetSegmentName(segment_name, file->name, file->numFiles);
			if (!FileSetDelete(file->fileset, segment_name, true))
				ereport(ERROR,
						(errcode_for_file_access(),
						 errmsg("could not delete fileset \"%s\": %m",
								segment_name)));
		}
	}

	/* Cut the last one, unless data still only in buffers leaves it shorter */
	if (fileno < file->numFiles)
	{
		pgoff_t		ondisk = FileSize(file->files[fileno]);

		if ((file->fileset != NULL || ondisk < 0 || ondisk > offset) &&
			FileTruncate(file->files[fileno], offset,
						 WAIT_EVENT_BUFFILE_TRUNCATE) < 0)
			ereport(ERROR,
					(errcode_for_file_access(),
					 errmsg("could not truncate file \"%s\": %m",
							FilePathName(file->files[fileno]))));
	}

	file->size = size;
	file->pos = Min(file->pos, size);
	BufFileCheckPool(file);
}

/*
 * Like BufFileTruncatePos(), with the size given as a segment number and an
 * offset in it.
 */
void
BufFileTruncate(BufFile *file, int fileno, pgoff_t offset)
{
	Assert(fileno >= 0);
	BufFileTruncatePos(file, BufFileLogicalPos(fileno, offset));
}

/*
 * Like BufFileTruncate(), for a BufFile created by BufFileCreateFileSet.
 */
void
BufFileTruncateFileSet(BufFile *file, int fileno, pgoff_t offset)
{
	Assert(file->fileset != NULL && fileno >= 0);
	BufFileTruncatePos(file, BufFileLogicalPos(fileno, offset));
}
