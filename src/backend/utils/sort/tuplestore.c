/*-------------------------------------------------------------------------
 *
 * tuplestore.c
 *	  Generalized routines for temporary tuple storage.
 *
 * This module handles temporary storage of tuples for purposes such
 * as Materialize nodes, CTE scans, etc.  It is essentially
 * a dumbed-down version of tuplesort.c; it does no sorting of tuples
 * but can only store and regurgitate a sequence of tuples.  However,
 * because no sort is required, it is allowed to start reading the sequence
 * before it has all been written.  This is particularly useful for cursors,
 * because it allows random access within the already-scanned portion of
 * a query without having to process the underlying scan to completion.
 * Also, it is possible to support multiple independent read pointers.
 *
 * A temporary file is used to handle the data if it exceeds the
 * space limit specified by the caller.
 *
 * The (approximate) amount of memory allowed to the tuplestore is specified
 * in kilobytes by the caller.  We absorb tuples and simply store them in an
 * in-memory array as long as we haven't exceeded maxKBytes.  If we do exceed
 * maxKBytes, we dump all the tuples into a temp file and then read from that
 * when needed.  After tuplestore_use_position_index(), the space the dump
 * frees keeps the file position of every Nth row, so that seeking can start
 * from the nearest known position instead of walking the file from the read
 * pointer.
 *
 * Upon creation, a tuplestore supports a single read pointer, numbered 0.
 * Additional read pointers can be created using tuplestore_alloc_read_pointer.
 * Mark/restore behavior is supported by copying read pointers.
 *
 * When the caller requests backward-scan capability, we write the temp file
 * in a format that allows either forward or backward scan.  Otherwise, only
 * forward scan is allowed.  A request for backward scan must be made before
 * putting any tuples into the tuplestore.  Rewind is normally allowed but
 * can be turned off via tuplestore_set_eflags; turning off rewind for all
 * read pointers enables truncation of the tuplestore at the oldest read point
 * for minimal memory usage.  (The caller must explicitly call tuplestore_trim
 * at appropriate times for truncation to actually happen.)
 *
 * Note: in TSS_WRITEFILE state, the temp file's seek position is the
 * current write position, or within a tuple whose put failed (see
 * putstart_file), and the write-position variables in the tuplestore
 * aren't kept up to date.  Similarly, in TSS_READFILE state the temp file's
 * seek position is the active read pointer's position, and that read pointer
 * isn't kept up to date.  We update the appropriate variables using
 * BufFileTell() before switching to the other state or activating a different
 * read pointer.
 *
 *
 * Portions Copyright (c) 1996-2026, PostgreSQL Global Development Group
 * Portions Copyright (c) 1994, Regents of the University of California
 *
 * IDENTIFICATION
 *	  src/backend/utils/sort/tuplestore.c
 *
 *-------------------------------------------------------------------------
 */

#include "postgres.h"

#include <limits.h>

#include "access/htup_details.h"
#include "commands/tablespace.h"
#include "executor/executor.h"
#include "miscadmin.h"
#include "storage/buffile.h"
#include "storage/fd.h"
#include "utils/guc.h"
#include "utils/memutils.h"
#include "utils/resowner.h"
#include "utils/tuplestore.h"


/*
 * Possible states of a Tuplestore object.  These denote the states that
 * persist between calls of Tuplestore routines.
 */
typedef enum
{
	TSS_INMEM,					/* Tuples still fit in memory */
	TSS_WRITEFILE,				/* Writing to temp file */
	TSS_READFILE,				/* Reading from temp file */
} TupStoreStatus;

/*
 * A position BufFileTell reports is less than 1GB into its segment, so 32
 * bits hold its offset in a posindex entry or backlenpos; tell_tuple_pos
 * checks it anyway.
 */
typedef struct
{
	int32		file;			/* temp file# */
	uint32		offset;			/* byte offset in file */
} TSFilePos;

/*
 * State for a single read pointer.
 *
 * eflags shows the capability flags required for this pointer (which can
 * be different from one pointer to another).
 *
 * eof_reached is set true when the pointer is moved to EOF, as by a forward
 * read that fails to fetch another tuple.  While it is true, the pointer's
 * read position is implicitly equal to the write position, and we do not
 * maintain row/current/file/offset.  This rule saves us from having to
 * update such read pointers each time we write.
 *
 * row is the absolute row number of the next record to be read by this
 * pointer, counting from 0 as the first record inserted after tuplestore
 * creation or tuplestore_clear().  (Note that tuplestore_trim() does not
 * renumber rows, though it does make earlier rows inaccessible.)
 *
 * current is valid only in state INMEM: it is the pointer's current read
 * position as an index into the in-memory array.
 *
 * file/offset are valid in the non-INMEM states: they denote the pointer's
 * current read position in the underlying BufFile.  In state WRITEFILE,
 * all pointers' file/offset fields are valid.  In state READFILE, inactive
 * read pointers have valid file/offset, but the active read pointer
 * implicitly has position equal to the temp file's seek position, and we
 * do not update its file/offset fields.  Until undo_failed_put() finishes a
 * dump that failed part way, pointers at rows still in memory keep using
 * current.
 */
typedef struct
{
	int			eflags;			/* capability flags */
	bool		eof_reached;	/* read has reached EOF */
	int64		heldblk;		/* file block it holds in BufFile, -1 if none */

	/*
	 * The length word just before file position backlenpos; -1 if none.
	 * Reading backward leaves the position at the end of a tuple, where the
	 * next step back reads this word again, so cache it to avoid that I/O.
	 */
	TSFilePos	backlenpos;
	unsigned int backlen;
	/* remaining fields are only valid when !eof_reached */
	int64		row;			/* next absolute row number to read */
	/* fields only valid in INMEM state: */
	int			current;		/* next array index to read */
	/* fields only valid in WRITEFILE/READFILE state: */
	int			file;			/* temp file# */
	pgoff_t		offset;			/* byte offset in file */
} TSReadPointer;

/*
 * Private state of a Tuplestore operation.
 */
struct Tuplestorestate
{
	TupStoreStatus status;		/* enumerated value as shown above */
	int			eflags;			/* capability flags (OR of pointers' flags) */
	bool		backward;		/* store extra length words in file? */
	bool		interXact;		/* keep open through transactions? */
	bool		indexed;		/* see tuplestore_use_position_index() */
	bool		use_stones;		/* see tuplestore_use_stepping_stones() */
	bool		usedDisk;		/* used by tuplestore_get_stats() */
	int64		maxSpace;		/* used by tuplestore_get_stats() */
	int64		availMem;		/* remaining memory available, in bytes */
	int64		allowedMem;		/* total memory allowed, in bytes */
	int64		tuples;			/* number of tuples added */
	BufFile    *myfile;			/* underlying file, or NULL if none */
	MemoryContext context;		/* memory context for holding tuples */
	ResourceOwner resowner;		/* resowner for holding temp files */

	/*
	 * These function pointers decouple the routines that must know what kind
	 * of tuple we are handling from the routines that don't need to know it.
	 * They are set up by the tuplestore_begin_xxx routines.
	 *
	 * (Although tuplestore.c currently only supports heap tuples, I've copied
	 * this part of tuplesort.c so that extension to other kinds of objects
	 * will be easy if it's ever needed.)
	 *
	 * Function to copy a supplied input tuple into palloc'd space. (NB: we
	 * assume that a single pfree() is enough to release the tuple later, so
	 * the representation must be "flat" in one palloc chunk.) state->availMem
	 * must be decreased by the amount of space used.
	 */
	void	   *(*copytup) (Tuplestorestate *state, void *tup);

	/*
	 * Function to write a stored tuple onto tape.  The representation of the
	 * tuple on tape need not be the same as it is in memory; requirements on
	 * the tape representation are given below.  After writing the tuple,
	 * pfree() it, and increase state->availMem by the amount of memory space
	 * thereby released.
	 */
	void		(*writetup) (Tuplestorestate *state, void *tup);

	/*
	 * Function to read a stored tuple from tape back into memory. 'len' is
	 * the already-read length of the stored tuple.  Create and return a
	 * palloc'd copy, and decrease state->availMem by the amount of memory
	 * space consumed.  'forward' is the direction the read position moves in,
	 * false when reading backward; see below.
	 */
	void	   *(*readtup) (Tuplestorestate *state, unsigned int len,
							bool forward);

	/*
	 * This array holds pointers to tuples in memory if we are in state INMEM.
	 * Once a dump to the file has succeeded it is NULL, given up to posindex
	 * or freed.
	 *
	 * When memtupdeleted > 0, the first memtupdeleted pointers are already
	 * released due to a tuplestore_trim() operation, but we haven't expended
	 * the effort to slide the remaining pointers down.  These unused pointers
	 * are set to NULL to catch any invalid accesses.  Note that memtupcount
	 * includes these deleted pointers.
	 */
	void	  **memtuples;		/* array of pointers to palloc'd tuples */
	int			memtupdeleted;	/* the first N slots are currently unused */
	int			memtupcount;	/* number of tuples currently present */
	int			memtupsize;		/* allocated length of memtuples array */
	bool		growmemtuples;	/* memtuples' growth still underway? */

	/*
	 * heldtuple is the last tuple released by tuplestore_trim(), if any.  It
	 * is no longer in the store, but a caller may still have it in a slot, so
	 * we free it only at the next trim that releases more tuples, or when the
	 * tuples are dumped to a file or the store is cleared or ended.
	 */
	void	   *heldtuple;

	/*
	 * rowstrimmed is the total number of rows removed by tuplestore_trim(),
	 * which is also the absolute row number of the oldest row still stored.
	 * In INMEM state it includes rows whose memtuples[] slots are counted in
	 * memtupdeleted but not yet slid out, so memtuples[0] has absolute row
	 * number rowstrimmed - memtupdeleted.  In file states it is the absolute
	 * row number of the first row in the file.
	 */
	int64		rowstrimmed;	/* number of rows trimmed so far */

	/*
	 * These variables are used to keep track of the current read and write
	 * positions; the read positions are in the read pointers.
	 *
	 * In state WRITEFILE, the current file seek position is the write point;
	 * in state READFILE, the write position is remembered in writepos_xxx.
	 * (The write position is the same as EOF, but since BufFileSeek doesn't
	 * currently implement SEEK_END, we have to remember it explicitly.)
	 */
	TSReadPointer *readptrs;	/* array of read pointers */
	int			activeptr;		/* index of the active read pointer */
	int			readptrcount;	/* number of pointers currently valid */
	int			readptrsize;	/* allocated length of readptrs array */

	int			writepos_file;	/* file# (valid if READFILE state) */
	pgoff_t		writepos_offset;	/* offset (valid if READFILE state) */

	/*
	 * In file states of an indexed store, posindex[idx] is the file position
	 * of absolute row rowstrimmed + (idx << posshift).  Only entries for rows
	 * below tuples are valid.  It is charged to availMem.  On 64-bit builds
	 * it starts by taking over the memtuples array.  It is NULL in a store
	 * that is not indexed.
	 */
	TSFilePos  *posindex;		/* position of every (1 << posshift)'th row */
	int			posindexsize;	/* allocated length of posindex array */
	int			posshift;		/* log2 of rows between posindex entries */

	/* The block the write end holds in BufFile, or -1; see hold_block() */
	int64		writeblk;

	/*
	 * putstart is where the row being written to the file started, for a put
	 * or a dump.  puttuple is the tuple of the put under way.  A failed put
	 * can leave either one set, for undo_failed_put().  They are -1 and NULL
	 * when no put is under way.
	 */
	int			putstart_file;
	pgoff_t		putstart_offset;
	void	   *puttuple;
};

/*
 * Initial size of the memtuples array; must be more than
 * ALLOCSET_SEPARATE_THRESHOLD, see comments in grow_memtuples().
 */
#define TUPLESTORE_INITIAL_MEMTUPSIZE \
	Max(16384 / sizeof(void *), ALLOCSET_SEPARATE_THRESHOLD / sizeof(void *) + 1)

/* Does posindex keep the file position of this row? */
#define TUPPOS_WANTED(state,row) \
	((state)->indexed && \
	 (((row) - (state)->rowstrimmed) & \
	  (((int64) 1 << (state)->posshift) - 1)) == 0)

#define COPYTUP(state,tup)	((*(state)->copytup) (state, tup))
#define WRITETUP(state,tup) ((*(state)->writetup) (state, tup))
#define READTUP(state,len,forward)	((*(state)->readtup) (state, len, forward))
#define LACKMEM(state)		((state)->availMem < 0)
#define USEMEM(state,amt)	((state)->availMem -= (amt))
#define FREEMEM(state,amt)	((state)->availMem += (amt))

/*
 * A put that failed part way, leaving work for undo_failed_put(): its tuple
 * to free, a write to cut back to putstart_file, or rows in memory that a
 * dump did not finish writing to the file (a dump that completes leaves
 * memtuples NULL).
 */
#define PUT_FAILED(state) \
	((state)->puttuple != NULL || (state)->putstart_file >= 0 || \
	 ((state)->status != TSS_INMEM && (state)->memtuples != NULL))

/*--------------------
 *
 * NOTES about on-tape representation of tuples:
 *
 * We require the first "unsigned int" of a stored tuple to be the total size
 * on-tape of the tuple, including itself (so it is never zero).
 * The remainder of the stored tuple
 * may or may not match the in-memory representation of the tuple ---
 * any conversion needed is the job of the writetup and readtup routines.
 *
 * If state->backward is true, then the stored representation of
 * the tuple must be followed by another "unsigned int" that is a copy of the
 * length --- so the total tape space used is actually sizeof(unsigned int)
 * more than the stored length value.  This allows read-backwards.  When
 * state->backward is not set, the write/read routines may omit the extra
 * length word.
 *
 * writetup is expected to write both length words as well as the tuple
 * data.  When readtup is called, the tape is positioned just after the
 * front length word; readtup must read the tuple data and advance past
 * the back length word (if present).  When reading backward, the tape is
 * positioned just after the back length word of the tuple to read, and
 * readtup must read that tuple's data without moving the position.
 *
 * The write/read routines can make use of the tuple description data
 * stored in the Tuplestorestate record, if needed. They are also expected
 * to adjust state->availMem by the amount of memory space (not tape space!)
 * released or consumed.  There is no error return from either writetup
 * or readtup; they should ereport() on failure.
 *
 *
 * NOTES about memory consumption calculations:
 *
 * We count space allocated for tuples against the maxKBytes limit,
 * plus the space used by the variable-size arrays memtuples and posindex.
 * The BufFile's buffers are not counted.  The write end and the read
 * pointers hold at most one block each, and the one of them that is moving
 * holds none (see hold_block()).  BufFile allocates a new buffer only while
 * the pool has fewer than one per held block, one for the position that is
 * moving, and temp_file_extra_buffers.
 * We don't worry about the size of the read pointer array, either.
 *
 * Note that we count actual space used (as shown by GetMemoryChunkSpace)
 * rather than the originally-requested size.  This is important since
 * palloc can add substantial overhead.  It's not a complete answer since
 * we won't count any wasted space in palloc allocation blocks, but it's
 * a lot better than what we were doing before 7.3.
 *
 *--------------------
 */


static Tuplestorestate *tuplestore_begin_common(int eflags,
												bool interXact,
												int maxKBytes);
static void tuplestore_puttuple_common(Tuplestorestate *state, void *tuple);
static void dumptuples(Tuplestorestate *state);
static void begin_posindex(Tuplestorestate *state);
static void end_posindex(Tuplestorestate *state);
static void grow_posindex(Tuplestorestate *state);
static TSFilePos tell_tuple_pos(Tuplestorestate *state);
static void note_tuple_pos(Tuplestorestate *state, int64 row, TSFilePos pos);
static void seek_nearest_known(Tuplestorestate *state, int64 row);
static void release_heldtuple(Tuplestorestate *state);
static void switch_to_readfile(Tuplestorestate *state);
static void undo_failed_put(Tuplestorestate *state);
static bool step_record_forward(Tuplestorestate *state);
static void forget_held_blocks(Tuplestorestate *state);
static void hold_block(Tuplestorestate *state, int ptr, int64 blk);
static void rest_position(Tuplestorestate *state, int ptr);
static void start_moving(Tuplestorestate *state, int ptr);
static void hold_pointers_at(Tuplestorestate *state, int current, int64 blk);
static bool step_record_backward(Tuplestorestate *state);
#ifdef USE_ASSERT_CHECKING
static void check_read_pointer_rows(Tuplestorestate *state);
#else
#define check_read_pointer_rows(state)	((void) 0)
#endif
static void create_tempfile(Tuplestorestate *state);
static void tuplestore_updatemax(Tuplestorestate *state);
static unsigned int getlen(Tuplestorestate *state, bool forward);
static void *copytup_heap(Tuplestorestate *state, void *tup);
static void writetup_heap(Tuplestorestate *state, void *tup);
static int64 tuple_file_size(void *tup, int trailer);
static int64 dump_file_size(Tuplestorestate *state, void *tuple);
static void *readtup_heap(Tuplestorestate *state, unsigned int len,
						  bool forward);


/*
 *		tuplestore_begin_xxx
 *
 * Initialize for a tuple store operation.
 */
static Tuplestorestate *
tuplestore_begin_common(int eflags, bool interXact, int maxKBytes)
{
	Tuplestorestate *state;

	state = palloc0_object(Tuplestorestate);

	state->status = TSS_INMEM;
	state->eflags = eflags;
	state->interXact = interXact;
	state->putstart_file = -1;
	state->usedDisk = false;
	state->maxSpace = 0;
	state->allowedMem = maxKBytes * (int64) 1024;
	state->availMem = state->allowedMem;
	state->myfile = NULL;

	/*
	 * The palloc/pfree pattern for tuple memory is in a FIFO pattern.  A
	 * generation context is perfectly suited for this.
	 */
	state->context = GenerationContextCreate(CurrentMemoryContext,
											 "tuplestore tuples",
											 ALLOCSET_DEFAULT_SIZES);
	state->resowner = CurrentResourceOwner;

	state->memtupdeleted = 0;
	state->memtupcount = 0;
	state->rowstrimmed = 0;
	state->tuples = 0;

	state->memtupsize = TUPLESTORE_INITIAL_MEMTUPSIZE;

	state->growmemtuples = true;
	state->memtuples = palloc_array(void *, state->memtupsize);

	USEMEM(state, GetMemoryChunkSpace(state->memtuples));

	state->heldtuple = NULL;

	state->activeptr = 0;
	state->readptrcount = 1;
	state->readptrsize = 8;		/* arbitrary */
	state->readptrs = palloc_array(TSReadPointer, state->readptrsize);

	state->readptrs[0].eflags = eflags;
	state->readptrs[0].eof_reached = false;
	state->readptrs[0].row = 0;
	state->readptrs[0].current = 0;
	state->readptrs[0].heldblk = -1;
	state->readptrs[0].backlenpos.file = -1;
	state->writeblk = -1;

	return state;
}

/*
 * tuplestore_begin_heap
 *
 * Create a new tuplestore; other types of tuple stores (other than
 * "heap" tuple stores, for heap tuples) are possible, but not presently
 * implemented.
 *
 * randomAccess: if true, both forward and backward accesses to the
 * tuple store are allowed.
 *
 * interXact: if true, the files used for on-disk storage persist beyond the
 * end of the current transaction.  NOTE: It's the caller's responsibility to
 * create such a tuplestore in a memory context and resource owner that will
 * also survive transaction boundaries, and to ensure the tuplestore is closed
 * when it's no longer wanted.
 *
 * maxKBytes: how much data to store in memory (any data beyond this
 * amount is paged to disk).  When in doubt, use work_mem.
 */
Tuplestorestate *
tuplestore_begin_heap(bool randomAccess, bool interXact, int maxKBytes)
{
	Tuplestorestate *state;
	int			eflags;

	/*
	 * This interpretation of the meaning of randomAccess is compatible with
	 * the pre-8.3 behavior of tuplestores.
	 */
	eflags = randomAccess ?
		(EXEC_FLAG_BACKWARD | EXEC_FLAG_REWIND) :
		(EXEC_FLAG_REWIND);

	state = tuplestore_begin_common(eflags, interXact, maxKBytes);

	state->copytup = copytup_heap;
	state->writetup = writetup_heap;
	state->readtup = readtup_heap;

	return state;
}

/*
 * tuplestore_set_eflags
 *
 * Set the capability flags for read pointer 0 at a finer grain than is
 * allowed by tuplestore_begin_xxx.  This must be called before inserting
 * any data into the tuplestore.
 *
 * eflags is a bitmask following the meanings used for executor node
 * startup flags (see executor.h).  tuplestore pays attention to these bits:
 *		EXEC_FLAG_REWIND		need rewind to start
 *		EXEC_FLAG_BACKWARD		need backward fetch
 * If tuplestore_set_eflags is not called, REWIND is allowed, and BACKWARD
 * is set per "randomAccess" in the tuplestore_begin_xxx call.
 *
 * NOTE: setting BACKWARD without REWIND means the pointer can read backwards,
 * but not further than the truncation point (the furthest-back read pointer
 * position at the time of the last tuplestore_trim call).
 */
void
tuplestore_set_eflags(Tuplestorestate *state, int eflags)
{
	int			i;

	if (state->status != TSS_INMEM || state->tuples != 0)
		elog(ERROR, "too late to call tuplestore_set_eflags");

	state->readptrs[0].eflags = eflags;
	for (i = 1; i < state->readptrcount; i++)
		eflags |= state->readptrs[i].eflags;
	state->eflags = eflags;
}

/*
 * tuplestore_use_stepping_stones
 *
 * Keep the temp file's spare buffers for the blocks that reads jump to, by
 * letting a pass over adjacent blocks stay on two buffers; see
 * BufFileUseSteppingStones().  This is for a caller that fetches rows by
 * position, and not for one that comes back to rows it has just read
 * through, as with a mark.
 */
void
tuplestore_use_stepping_stones(Tuplestorestate *state)
{
	state->use_stones = true;
	if (state->myfile)
		BufFileUseSteppingStones(state->myfile);
}

/*
 * tuplestore_use_position_index
 *
 * Once the store spills, keep file positions of its rows in what is left of
 * work_mem, so that a move over many rows is a jump and a short walk.  This
 * is for a caller that makes such moves; without it they give the same
 * result, but may step over every row in between.
 *
 * This must be called before the store spills.
 */
void
tuplestore_use_position_index(Tuplestorestate *state)
{
	if (state->status != TSS_INMEM)
		elog(ERROR, "too late to call tuplestore_use_position_index");

	state->indexed = true;
}

/*
 * tuplestore_alloc_read_pointer - allocate another read pointer.
 *
 * Returns the pointer's index.
 *
 * The new pointer initially copies the position of read pointer 0.
 * It can have its own eflags, but if any data has been inserted into
 * the tuplestore, these eflags must not represent an increase in
 * requirements.
 */
int
tuplestore_alloc_read_pointer(Tuplestorestate *state, int eflags)
{
	/* Check for possible increase of requirements */
	if (state->status != TSS_INMEM || state->tuples != 0)
	{
		if ((state->eflags | eflags) != state->eflags)
			elog(ERROR, "too late to require new tuplestore eflags");
	}

	/* Make room for another read pointer if needed */
	if (state->readptrcount >= state->readptrsize)
	{
		int			newcnt = state->readptrsize * 2;

		state->readptrs = repalloc_array(state->readptrs, TSReadPointer, newcnt);
		state->readptrsize = newcnt;
	}

	/* And set it up */
	state->readptrs[state->readptrcount] = state->readptrs[0];
	state->readptrs[state->readptrcount].eflags = eflags;

	/*
	 * In READFILE state the active read pointer's position is the temp file's
	 * seek point, not what is in its variables.  So if we copied the active
	 * pointer, we must update the new pointer's position with a tell().
	 */
	if (state->status == TSS_READFILE &&
		state->activeptr == 0 &&
		!state->readptrs[0].eof_reached)
		BufFileTell(state->myfile,
					&state->readptrs[state->readptrcount].file,
					&state->readptrs[state->readptrcount].offset);

	state->eflags |= eflags;

	state->readptrcount++;
	state->readptrs[state->readptrcount - 1].heldblk = -1;
	if (state->status != TSS_INMEM)
		hold_block(state, state->readptrcount - 1,
				   state->status != TSS_READFILE || state->activeptr != 0 ?
				   state->readptrs[0].heldblk :
				   state->readptrs[0].eof_reached ? -1 :
				   BufFileRestBlock(state->myfile));

	return state->readptrcount - 1;
}

/*
 * tuplestore_clear
 *
 *	Delete all the contents of a tuplestore, reset its read pointers
 *	to the start, and reset absolute row numbers to start at zero.
 */
void
tuplestore_clear(Tuplestorestate *state)
{
	int			i;
	TSReadPointer *readptr;
	void	  **newtuples = NULL;

	/* A memtuples array to go back to memory with, made first as it can fail */
	if (state->memtuples == NULL)
		newtuples = MemoryContextAlloc(state->context->parent,
									   TUPLESTORE_INITIAL_MEMTUPSIZE *
									   sizeof(void *));

	/* update the maxSpace before doing any USEMEM/FREEMEM adjustments */
	tuplestore_updatemax(state);

	if (state->myfile)
		BufFileClose(state->myfile);
	state->myfile = NULL;
	end_posindex(state);
	forget_held_blocks(state);
	state->putstart_file = -1;

#ifdef USE_ASSERT_CHECKING
	{
		int64		availMem = state->availMem;

		/*
		 * Below, we reset the memory context for storing tuples.  To save
		 * from having to always call GetMemoryChunkSpace() on all stored
		 * tuples, we adjust the availMem to forget all the tuples and just
		 * recall USEMEM for the space used by the memtuples array.  Here we
		 * just Assert that's correct and the memory tracking hasn't gone
		 * wrong anywhere.
		 */
		for (i = state->memtupdeleted; i < state->memtupcount; i++)
			availMem += GetMemoryChunkSpace(state->memtuples[i]);
		if (state->heldtuple)
			availMem += GetMemoryChunkSpace(state->heldtuple);
		if (state->puttuple)
			availMem += GetMemoryChunkSpace(state->puttuple);

		if (state->memtuples)
			availMem += GetMemoryChunkSpace(state->memtuples);

		Assert(availMem == state->allowedMem);
	}
#endif

	/* clear the memory consumed by the memory tuples */
	MemoryContextReset(state->context);
	state->puttuple = NULL;

	if (newtuples)
	{
		state->memtupsize = TUPLESTORE_INITIAL_MEMTUPSIZE;
		state->growmemtuples = true;
		state->memtuples = newtuples;
	}

	/*
	 * Zero the used memory and re-consume the space for the memtuples array.
	 * This saves having to FREEMEM for each stored tuple.
	 */
	state->availMem = state->allowedMem;
	USEMEM(state, GetMemoryChunkSpace(state->memtuples));

	state->status = TSS_INMEM;
	state->memtupdeleted = 0;
	state->memtupcount = 0;
	state->rowstrimmed = 0;
	state->tuples = 0;
	state->heldtuple = NULL;
	readptr = state->readptrs;
	for (i = 0; i < state->readptrcount; readptr++, i++)
	{
		readptr->eof_reached = false;
		readptr->row = 0;
		readptr->current = 0;
	}
}

/*
 * tuplestore_end
 *
 *	Release resources and clean up.
 */
void
tuplestore_end(Tuplestorestate *state)
{
	if (state->myfile)
		BufFileClose(state->myfile);
	end_posindex(state);

	MemoryContextDelete(state->context);
	if (state->memtuples)
		pfree(state->memtuples);
	pfree(state->readptrs);
	pfree(state);
}

/*
 * tuplestore_select_read_pointer - make the specified read pointer active
 */
void
tuplestore_select_read_pointer(Tuplestorestate *state, int ptr)
{
	TSReadPointer *readptr;
	TSReadPointer *oldptr;

	Assert(ptr >= 0 && ptr < state->readptrcount);

	check_read_pointer_rows(state);

	/* No work if already active */
	if (ptr == state->activeptr)
		return;

	readptr = &state->readptrs[ptr];
	oldptr = &state->readptrs[state->activeptr];

	switch (state->status)
	{
		case TSS_INMEM:
		case TSS_WRITEFILE:
			/* no work */
			break;
		case TSS_READFILE:

			/*
			 * First, save the current read position in the pointer about to
			 * become inactive.
			 */
			if (!oldptr->eof_reached)
				BufFileTell(state->myfile,
							&oldptr->file,
							&oldptr->offset);
			rest_position(state, state->activeptr);

			/*
			 * We have to make the temp file's seek position equal to the
			 * logical position of the new read pointer.  In eof_reached
			 * state, that's the EOF, which we have available from the saved
			 * write position.
			 */
			if (readptr->eof_reached)
			{
				if (BufFileSeek(state->myfile,
								state->writepos_file,
								state->writepos_offset,
								SEEK_SET) != 0)
					ereport(ERROR,
							(errcode_for_file_access(),
							 errmsg("could not seek in tuplestore temporary file")));
			}
			else
			{
				if (BufFileSeek(state->myfile,
								readptr->file,
								readptr->offset,
								SEEK_SET) != 0)
					ereport(ERROR,
							(errcode_for_file_access(),
							 errmsg("could not seek in tuplestore temporary file")));
			}
			start_moving(state, ptr);
			break;
		default:
			elog(ERROR, "invalid tuplestore state");
			break;
	}

	state->activeptr = ptr;
}

/*
 * tuplestore_tuple_count
 *
 * Returns the number of tuples added since creation or the last
 * tuplestore_clear().
 */
int64
tuplestore_tuple_count(Tuplestorestate *state)
{
	return state->tuples;
}

/*
 * tuplestore_ateof
 *
 * Returns the active read pointer's eof_reached state.
 */
bool
tuplestore_ateof(Tuplestorestate *state)
{
	return state->readptrs[state->activeptr].eof_reached;
}

/*
 * Grow the memtuples[] array, if possible within our memory constraint.  We
 * must not exceed INT_MAX tuples in memory or the caller-provided memory
 * limit.  Return true if we were able to enlarge the array, false if not.
 *
 * Normally, at each increment we double the size of the array.  When doing
 * that would exceed a limit, we attempt one last, smaller increase (and then
 * clear the growmemtuples flag so we don't try any more).  That allows us to
 * use memory as fully as permitted; sticking to the pure doubling rule could
 * result in almost half going unused.  Because availMem moves around with
 * tuple addition/removal, we need some rule to prevent making repeated small
 * increases in memtupsize, which would just be useless thrashing.  The
 * growmemtuples flag accomplishes that and also prevents useless
 * recalculations in this function.
 */
static bool
grow_memtuples(Tuplestorestate *state)
{
	int			newmemtupsize;
	int			memtupsize = state->memtupsize;
	int64		memNowUsed = state->allowedMem - state->availMem;
	Size		oldspace;

	/* Forget it if we've already maxed out memtuples, per comment above */
	if (!state->growmemtuples)
		return false;

	/* Select new value of memtupsize */
	if (memNowUsed <= state->availMem)
	{
		/*
		 * We've used no more than half of allowedMem; double our usage,
		 * clamping at INT_MAX tuples.
		 */
		if (memtupsize < INT_MAX / 2)
			newmemtupsize = memtupsize * 2;
		else
		{
			newmemtupsize = INT_MAX;
			state->growmemtuples = false;
		}
	}
	else
	{
		/*
		 * This will be the last increment of memtupsize.  Abandon doubling
		 * strategy and instead increase as much as we safely can.
		 *
		 * To stay within allowedMem, we can't increase memtupsize by more
		 * than availMem / sizeof(void *) elements. In practice, we want to
		 * increase it by considerably less, because we need to leave some
		 * space for the tuples to which the new array slots will refer.  We
		 * assume the new tuples will be about the same size as the tuples
		 * we've already seen, and thus we can extrapolate from the space
		 * consumption so far to estimate an appropriate new size for the
		 * memtuples array.  The optimal value might be higher or lower than
		 * this estimate, but it's hard to know that in advance.  We again
		 * clamp at INT_MAX tuples.
		 *
		 * This calculation is safe against enlarging the array so much that
		 * LACKMEM becomes true, because the memory currently used includes
		 * the present array; thus, there would be enough allowedMem for the
		 * new array elements even if no other memory were currently used.
		 *
		 * We do the arithmetic in float8, because otherwise the product of
		 * memtupsize and allowedMem could overflow.  Any inaccuracy in the
		 * result should be insignificant; but even if we computed a
		 * completely insane result, the checks below will prevent anything
		 * really bad from happening.
		 */
		double		grow_ratio;

		grow_ratio = (double) state->allowedMem / (double) memNowUsed;
		if (memtupsize * grow_ratio < INT_MAX)
			newmemtupsize = (int) (memtupsize * grow_ratio);
		else
			newmemtupsize = INT_MAX;

		/* We won't make any further enlargement attempts */
		state->growmemtuples = false;
	}

	/* Must enlarge array by at least one element, else report failure */
	if (newmemtupsize <= memtupsize)
		goto noalloc;

	/*
	 * On a 32-bit machine, allowedMem could exceed MaxAllocHugeSize.  Clamp
	 * to ensure our request won't be rejected.  Note that we can easily
	 * exhaust address space before facing this outcome.  (This is presently
	 * impossible due to guc.c's MAX_KILOBYTES limitation on work_mem, but
	 * don't rely on that at this distance.)
	 */
	if ((Size) newmemtupsize >= MaxAllocHugeSize / sizeof(void *))
	{
		newmemtupsize = (int) (MaxAllocHugeSize / sizeof(void *));
		state->growmemtuples = false;	/* can't grow any more */
	}

	/*
	 * We need to be sure that we do not cause LACKMEM to become true, else
	 * the space management algorithm will go nuts.  The code above should
	 * never generate a dangerous request, but to be safe, check explicitly
	 * that the array growth fits within availMem.  (We could still cause
	 * LACKMEM if the memory chunk overhead associated with the memtuples
	 * array were to increase.  That shouldn't happen because we chose the
	 * initial array size large enough to ensure that palloc will be treating
	 * both old and new arrays as separate chunks.  But we'll check LACKMEM
	 * explicitly below just in case.)
	 */
	if (state->availMem < (int64) ((newmemtupsize - memtupsize) * sizeof(void *)))
		goto noalloc;

	/* OK, do it; update the accounting only after repalloc succeeds */
	oldspace = GetMemoryChunkSpace(state->memtuples);
	state->memtuples = (void **)
		repalloc_huge(state->memtuples,
					  newmemtupsize * sizeof(void *));
	state->memtupsize = newmemtupsize;
	FREEMEM(state, oldspace);
	USEMEM(state, GetMemoryChunkSpace(state->memtuples));
	if (LACKMEM(state))
		elog(ERROR, "unexpected out-of-memory situation in tuplestore");
	return true;

noalloc:
	/* If for any reason we didn't realloc, shut off future attempts */
	state->growmemtuples = false;
	return false;
}

/*
 * Accept one tuple and append it to the tuplestore.
 *
 * Note that the input tuple is always copied; the caller need not save it.
 *
 * If the active read pointer is currently "at EOF", it remains so (the read
 * pointer implicitly advances along with the write pointer); otherwise the
 * read pointer is unchanged.  Non-active read pointers do not move, which
 * means they are certain to not be "at EOF" immediately after puttuple.
 * This curious-seeming behavior is for the convenience of nodeMaterial.c and
 * nodeCtescan.c, which would otherwise need to do extra pointer repositioning
 * steps.
 *
 * tuplestore_puttupleslot() is a convenience routine to collect data from
 * a TupleTableSlot without an extra copy operation.
 */
void
tuplestore_puttupleslot(Tuplestorestate *state,
						TupleTableSlot *slot)
{
	MinimalTuple tuple;
	MemoryContext oldcxt;

	/* Undo a failed put first, so that an error there leaks no new tuple */
	if (unlikely(PUT_FAILED(state)))
		undo_failed_put(state);

	oldcxt = MemoryContextSwitchTo(state->context);

	/*
	 * Form a MinimalTuple in working memory
	 */
	tuple = ExecCopySlotMinimalTuple(slot);
	USEMEM(state, GetMemoryChunkSpace(tuple));

	tuplestore_puttuple_common(state, tuple);

	MemoryContextSwitchTo(oldcxt);
}

/*
 * "Standard" case to copy from a HeapTuple.  This is actually now somewhat
 * deprecated, but not worth getting rid of in view of the number of callers.
 */
void
tuplestore_puttuple(Tuplestorestate *state, HeapTuple tuple)
{
	MemoryContext oldcxt;

	if (unlikely(PUT_FAILED(state)))
		undo_failed_put(state);

	oldcxt = MemoryContextSwitchTo(state->context);

	/*
	 * Copy the tuple.  (Must do this even in WRITEFILE case.  Note that
	 * COPYTUP includes USEMEM, so we needn't do that here.)
	 */
	tuple = COPYTUP(state, tuple);

	tuplestore_puttuple_common(state, tuple);

	MemoryContextSwitchTo(oldcxt);
}

/*
 * Similar to tuplestore_puttuple(), but work from values + nulls arrays.
 * This avoids an extra tuple-construction operation.
 */
void
tuplestore_putvalues(Tuplestorestate *state, TupleDesc tdesc,
					 const Datum *values, const bool *isnull)
{
	MinimalTuple tuple;
	MemoryContext oldcxt;

	if (unlikely(PUT_FAILED(state)))
		undo_failed_put(state);

	oldcxt = MemoryContextSwitchTo(state->context);

	tuple = heap_form_minimal_tuple(tdesc, values, isnull, 0);
	USEMEM(state, GetMemoryChunkSpace(tuple));

	tuplestore_puttuple_common(state, tuple);

	MemoryContextSwitchTo(oldcxt);
}

static void
tuplestore_puttuple_common(Tuplestorestate *state, void *tuple)
{
	TSReadPointer *readptr;
	int			i;
	TSFilePos	start;
	int64		startblk;

	check_read_pointer_rows(state);

	switch (state->status)
	{
		case TSS_INMEM:

			/*
			 * Grow the array as needed.  We try while one free slot remains;
			 * if that fails, the tuple is not stashed and we switch to
			 * tape-based operation.
			 */
			if (state->memtupcount >= state->memtupsize - 1)
			{
				state->puttuple = tuple;
				(void) grow_memtuples(state);
				state->puttuple = NULL;
				Assert(state->memtupcount < state->memtupsize);
			}

			/* Stash the tuple if it leaves array slots and memory to spare */
			if (state->memtupcount + 1 < state->memtupsize && !LACKMEM(state))
			{
				state->memtuples[state->memtupcount++] = tuple;
				state->tuples++;

				/* Update read pointers as needed; see API spec above */
				readptr = state->readptrs;
				for (i = 0; i < state->readptrcount; readptr++, i++)
				{
					if (readptr->eof_reached && i != state->activeptr)
					{
						readptr->eof_reached = false;
						readptr->row = state->tuples - 1;
						readptr->current = state->memtupcount - 1;
					}
				}
				return;
			}

			/*
			 * Nope; time to switch to tape-based operation.  Create the file
			 * first, so that a failure there leaves the store as it was.
			 */
			if (state->myfile == NULL)
			{
				state->puttuple = tuple;
				create_tempfile(state);
				state->puttuple = NULL;
			}

			/*
			 * Check temp_file_limit for the whole dump and the tuple before
			 * dumping, so that exceeding it refuses only the tuple and leaves
			 * the store in memory.  The count includes bytes that would stay
			 * in buffers.
			 */
			if (temp_file_limit >= 0 &&
				TempFileLimitExceeded(dump_file_size(state, tuple)))
			{
				FREEMEM(state, GetMemoryChunkSpace(tuple));
				heap_free_minimal_tuple(tuple);
				ereport(ERROR,
						(errcode(ERRCODE_CONFIGURATION_LIMIT_EXCEEDED),
						 errmsg("temporary file size exceeds \"temp_file_limit\" (%dkB)",
								temp_file_limit)));
			}

			/*
			 * Freeze the decision about whether trailing length words will be
			 * used.  We can't change this choice once data is on tape, even
			 * though callers might drop the requirement.
			 */
			state->backward = (state->eflags & EXEC_FLAG_BACKWARD) != 0;
			forget_held_blocks(state);

			/*
			 * Update the maximum space used before dumping the tuples.  It's
			 * possible that more space will be used by the tuples in memory
			 * than the space that will be used on disk.
			 */
			tuplestore_updatemax(state);

			/*
			 * The tuple is written only after the dump, so that
			 * undo_failed_put() can finish a failed dump without it.
			 */
			state->puttuple = tuple;
			if (state->indexed)
				begin_posindex(state);
			state->status = TSS_WRITEFILE;
			dumptuples(state);
			state->puttuple = NULL;

			/* Now write the tuple as in the file state */
			tuplestore_puttuple_common(state, tuple);
			return;

		case TSS_READFILE:

			/*
			 * Switch from reading to writing.
			 */
			if (!state->readptrs[state->activeptr].eof_reached)
				BufFileTell(state->myfile,
							&state->readptrs[state->activeptr].file,
							&state->readptrs[state->activeptr].offset);
			rest_position(state, state->activeptr);
			if (BufFileSeek(state->myfile,
							state->writepos_file, state->writepos_offset,
							SEEK_SET) != 0)
				ereport(ERROR,
						(errcode_for_file_access(),
						 errmsg("could not seek in tuplestore temporary file")));
			start_moving(state, -1);
			state->status = TSS_WRITEFILE;
			pg_fallthrough;

		case TSS_WRITEFILE:

			/* The put functions undid any failed put before this one */
			Assert(!PUT_FAILED(state));

			/*
			 * Write the tuple first, and change nothing else until it is all
			 * written, so that a failed write can be undone by truncating the
			 * file back to where it started.
			 */
			start = tell_tuple_pos(state);
			startblk = BufFileTellBlock(state->myfile);
			state->putstart_file = start.file;
			state->putstart_offset = start.offset;
			state->puttuple = tuple;
			WRITETUP(state, tuple);
			state->puttuple = NULL;

			if (TUPPOS_WANTED(state, state->tuples))
				note_tuple_pos(state, state->tuples, start);

			/* Update read pointers as needed; see API spec above */
			readptr = state->readptrs;
			for (i = 0; i < state->readptrcount; readptr++, i++)
			{
				if (readptr->eof_reached && i != state->activeptr)
				{
					readptr->eof_reached = false;
					readptr->row = state->tuples;
					readptr->file = start.file;
					readptr->offset = start.offset;
					hold_block(state, i, startblk);
				}
			}

			state->tuples++;
			state->putstart_file = -1;
			break;
		default:
			elog(ERROR, "invalid tuplestore state");
			break;
	}
}

/*
 * Fetch the next tuple in either forward or back direction.
 * Returns NULL if no more tuples.  If should_free is set, the
 * caller must pfree the returned tuple when done with it.
 *
 * Backward scan is only allowed if the active read pointer has
 * EXEC_FLAG_BACKWARD, as set via randomAccess, tuplestore_set_eflags()
 * or tuplestore_alloc_read_pointer().
 */
static void *
tuplestore_gettuple(Tuplestorestate *state, bool forward,
					bool *should_free)
{
	TSReadPointer *readptr = &state->readptrs[state->activeptr];
	unsigned int tuplen;
	void	   *tup;

	Assert(forward || (readptr->eflags & EXEC_FLAG_BACKWARD));

	check_read_pointer_rows(state);

	switch (state->status)
	{
		case TSS_INMEM:
			*should_free = false;
			if (forward)
			{
				if (readptr->eof_reached)
					return NULL;
				if (readptr->current < state->memtupcount)
				{
					/* We have another tuple, so return it */
					readptr->row++;
					return state->memtuples[readptr->current++];
				}
				readptr->eof_reached = true;
				return NULL;
			}
			else
			{
				/*
				 * if all tuples are fetched already then we return last
				 * tuple, else tuple before last returned.
				 */
				if (readptr->eof_reached)
				{
					readptr->row = state->tuples;
					readptr->current = state->memtupcount;
					readptr->eof_reached = false;
				}
				else
				{
					if (readptr->current <= state->memtupdeleted)
					{
						Assert(state->rowstrimmed == 0);
						return NULL;
					}
					readptr->row--; /* last returned tuple */
					readptr->current--;
				}
				if (readptr->current <= state->memtupdeleted)
				{
					Assert(state->rowstrimmed == 0);
					return NULL;
				}
				return state->memtuples[readptr->current - 1];
			}
			break;

		case TSS_WRITEFILE:
			/* Skip state change if we'll just return NULL */
			if (readptr->eof_reached && forward)
				return NULL;
			switch_to_readfile(state);
			pg_fallthrough;

		case TSS_READFILE:
			*should_free = true;
			if (forward)
			{
				if ((tuplen = getlen(state, true)) != 0)
				{
					tup = READTUP(state, tuplen, true);

					/*
					 * The position is just after this tuple's trailing length
					 * word, so cache it for the first step back from here,
					 * which would otherwise read it again when it may no
					 * longer be buffered.
					 */
					if (state->backward)
					{
						readptr->backlenpos = tell_tuple_pos(state);
						readptr->backlen = tuplen;
					}
					readptr->row++;
					return tup;
				}
				else
				{
					readptr->eof_reached = true;
					return NULL;
				}
			}

			/*
			 * Backward.
			 *
			 * if all tuples are fetched already then we return last tuple,
			 * else tuple before last returned, stepping back over that one.
			 */
			if (readptr->eof_reached)
			{
				readptr->eof_reached = false;
				readptr->row = state->tuples;
			}
			else if (step_record_backward(state))
				readptr->row--;

			/*
			 * Now just after the tuple to return, if any.  At the start of
			 * the file, the tuple stepped back over stays next to read
			 * forward.
			 */
			if ((tuplen = getlen(state, false)) == 0)
			{
				readptr->row = state->rowstrimmed;
				Assert(state->rowstrimmed == 0);
				return NULL;
			}
			tup = READTUP(state, tuplen, false);
			return tup;

		default:
			elog(ERROR, "invalid tuplestore state");
			return NULL;		/* keep compiler quiet */
	}
}

/*
 * tuplestore_gettupleslot - exported function to fetch a MinimalTuple
 *
 * If successful, put tuple in slot and return true; else, clear the slot
 * and return false.
 *
 * If copy is true, the slot receives a copied tuple (allocated in current
 * memory context) that will stay valid regardless of future manipulations of
 * the tuplestore's state.  If copy is false, the slot may just receive a
 * pointer to a tuple held within the tuplestore.  The latter is more
 * efficient but the slot contents may be corrupted if additional writes to
 * the tuplestore occur.  (If using tuplestore_trim, see comments therein.)
 */
bool
tuplestore_gettupleslot(Tuplestorestate *state, bool forward,
						bool copy, TupleTableSlot *slot)
{
	MinimalTuple tuple;
	bool		should_free;

	tuple = (MinimalTuple) tuplestore_gettuple(state, forward, &should_free);

	if (tuple)
	{
		if (copy && !should_free)
		{
			tuple = heap_copy_minimal_tuple(tuple, 0);
			should_free = true;
		}
		ExecStoreMinimalTuple(tuple, slot, should_free);
		return true;
	}
	else
	{
		ExecClearTuple(slot);
		return false;
	}
}

/*
 * tuplestore_gettupleslot_force - exported function to fetch a tuple
 *
 * This is identical to tuplestore_gettupleslot except the given slot can be
 * any kind of slot; it need not be one that will accept a MinimalTuple.
 */
bool
tuplestore_gettupleslot_force(Tuplestorestate *state, bool forward,
							  bool copy, TupleTableSlot *slot)
{
	MinimalTuple tuple;
	bool		should_free;

	tuple = (MinimalTuple) tuplestore_gettuple(state, forward, &should_free);

	if (tuple)
	{
		if (copy && !should_free)
		{
			tuple = heap_copy_minimal_tuple(tuple, 0);
			should_free = true;
		}
		ExecForceStoreMinimalTuple(tuple, slot, should_free);
		return true;
	}
	else
	{
		ExecClearTuple(slot);
		return false;
	}
}

/*
 * tuplestore_advance - exported function to adjust position without fetching
 *
 * Returns true if able to advance over a tuple, false if not.
 */
bool
tuplestore_advance(Tuplestorestate *state, bool forward)
{
	return tuplestore_skiptuples(state, 1, forward);
}

/*
 * Advance over N tuples in either forward or back direction,
 * without returning any data.  N<=0 is a no-op.
 * Returns true if successful, false if ran out of tuples.
 */
bool
tuplestore_skiptuples(Tuplestorestate *state, int64 ntuples, bool forward)
{
	TSReadPointer *readptr = &state->readptrs[state->activeptr];
	int64		limit;

	Assert(forward || (readptr->eflags & EXEC_FLAG_BACKWARD));

	if (ntuples <= 0)
		return true;

	if (forward)
	{
		if (readptr->eof_reached)
			return false;
		/* limit is the distance to EOF; reaching EOF means running out */
		limit = (state->tuples + 1) - readptr->row;
		if (!tuplestore_seek(state, readptr->row + Min(limit, ntuples)))
			return false;
		return (ntuples < limit);
	}
	else
	{
		if (readptr->eof_reached)
		{
			/* The first step goes from EOF onto the last tuple */
			(void) tuplestore_seek(state, state->tuples);
			ntuples--;
		}
		/* limit is the distance to the start; reaching it means running out */
		limit = readptr->row - state->rowstrimmed;
		if (!tuplestore_seek(state, readptr->row - Min(limit, ntuples)))
			return false;
		return (ntuples < limit);
	}
}

/*
 * tuplestore_tell - return the active read pointer's absolute row number
 *
 * If the read pointer is "at EOF" then the result is state->tuples + 1;
 * otherwise it is in the range 0..state->tuples.
 */
int64
tuplestore_tell(Tuplestorestate *state)
{
	TSReadPointer *readptr = &state->readptrs[state->activeptr];

	return readptr->eof_reached ? (state->tuples + 1) : readptr->row;
}

/*
 * tuplestore_seek - move the active read pointer to an absolute row number
 *
 * The argument is interpreted as per tuplestore_tell(); in particular,
 * row = state->tuples + 1 causes the pointer to be set "at EOF", while
 * row = state->tuples causes the pointer to be set after the last stored
 * row but not "at EOF".
 *
 * Returns true if successful, false if the argument is out of range
 * (including pointing to a trimmed-away tuple); the tuplestore state
 * is unchanged in the latter case.
 *
 * Moving backward requires EXEC_FLAG_BACKWARD.
 */
bool
tuplestore_seek(Tuplestorestate *state, int64 row)
{
	TSReadPointer *readptr = &state->readptrs[state->activeptr];
	int64		cur;

	check_read_pointer_rows(state);

	/* Quick exit if row is obviously bogus */
	if (row < state->rowstrimmed || row > state->tuples + 1)
		return false;
	/* Quick exit for no-op requests */
	cur = tuplestore_tell(state);
	if (row == cur)
		return true;
	Assert(row > cur || (readptr->eflags & EXEC_FLAG_BACKWARD));

	switch (state->status)
	{
		case TSS_INMEM:
			if (row > state->tuples)
				readptr->eof_reached = true;
			else
			{
				/* base is the absolute row number of memtuples[0] */
				int64		base = state->tuples - state->memtupcount;

				readptr->eof_reached = false;
				readptr->row = row;
				readptr->current = (int) (row - base);
			}
			return true;

		case TSS_WRITEFILE:
			switch_to_readfile(state);
			pg_fallthrough;

		case TSS_READFILE:
			/* We must seek the file to the correct tuple */
			if (readptr->eof_reached)
			{
				/* Return to the state of being just past the last tuple */
				readptr->eof_reached = false;
				readptr->row = state->tuples;
			}

			/* Jump to a known position if that saves steps, then walk */
			seek_nearest_known(state, row);

			while (readptr->row < row)
			{
				/* This should fail only when we're advancing to "at EOF" */
				if (!step_record_forward(state))
				{
					Assert(readptr->row == state->tuples);
					readptr->eof_reached = true;
					return true;
				}
				readptr->row++;
				CHECK_FOR_INTERRUPTS();
			}
			while (readptr->row > row)
			{
				/* This should not fail given prior test against rowstrimmed */
				if (!step_record_backward(state))
					ereport(ERROR,
							(errcode_for_file_access(),
							 errmsg("could not seek in tuplestore temporary file")));
				readptr->row--;
				CHECK_FOR_INTERRUPTS();
			}
			return true;

		default:
			elog(ERROR, "invalid tuplestore state");
			return false;		/* keep compiler quiet */
	}
}

/*
 * dumptuples - remove tuples from memory and write to tape
 *
 * As a side effect, we must convert each read pointer's position from
 * "current" to file/offset format.  But eof_reached pointers don't
 * need to change state.  We also note the file positions of the rows
 * posindex keeps.
 */
static void
dumptuples(Tuplestorestate *state)
{
	/* absolute row number of memtuples[0], as in tuplestore_seek */
	int64		base = state->tuples - state->memtupcount;
	int			nextcur;
	int			i;

	/* Writing to the file invalidates slots anyway, so drop any held tuple */
	release_heldtuple(state);

	/*
	 * The next row with a read pointer at it.  Only there are the pointers
	 * scanned, not at every row.  The first row stands in until then.
	 */
	nextcur = state->memtupdeleted;
	for (i = state->memtupdeleted;; i++)
	{
		TSReadPointer *readptr = state->readptrs;
		TSFilePos	pos;
		int64		blk = BufFileTellBlock(state->myfile);
		bool		here = false;

		if (i == nextcur)
		{
			nextcur = PG_INT32_MAX;
			for (int j = 0; j < state->readptrcount; readptr++, j++)
			{
				if (readptr->eof_reached)
					continue;
				if (readptr->current == i)
				{
					BufFileTell(state->myfile,
								&readptr->file, &readptr->offset);
					here = true;
				}
				else if (readptr->current > i)
					nextcur = Min(nextcur, readptr->current);
			}
		}
		if (i >= state->memtupcount)
		{
			if (here)
				hold_pointers_at(state, i, blk);
			break;
		}

#if SIZEOF_VOID_P < 8

		/*
		 * On 32-bit builds the index is an array of its own that grows during
		 * the dump.  Grow it before writing the row, so that a failed
		 * allocation leaves no row written without its entry.
		 */
		if (TUPPOS_WANTED(state, base + i) &&
			((base + i - state->rowstrimmed) >> state->posshift) >=
			state->posindexsize)
			grow_posindex(state);
#endif

		/* Note where the row starts, so that a failed write can be undone */
		pos = tell_tuple_pos(state);
		state->putstart_file = pos.file;
		state->putstart_offset = pos.offset;
		WRITETUP(state, state->memtuples[i]);
		state->putstart_file = -1;

		/* Pointers at this row hold its block, now that it can be buffered */
		if (here)
			hold_pointers_at(state, i, blk);

		/*
		 * Increase memtupdeleted to track the fact that we just deleted that
		 * tuple.  Think not to remove this on the grounds that we'll reset
		 * memtupdeleted to zero below.  We might not reach that if some later
		 * WRITETUP fails (e.g. due to running out of disk space).  If so,
		 * undo_failed_put() resumes the dump from memtupdeleted.
		 */
		state->memtupdeleted++;

		/* After freeing the tuple, as the entry may take its slot */
		if (TUPPOS_WANTED(state, base + i))
			note_tuple_pos(state, base + i, pos);
	}
	/* Now we can reset memtupdeleted along with memtupcount */
	state->memtupdeleted = 0;
	state->memtupcount = 0;

	/* File states need no memtuples, unless the index has taken it over */
	if ((void *) state->posindex != (void *) state->memtuples)
	{
		FREEMEM(state, GetMemoryChunkSpace(state->memtuples));
		pfree(state->memtuples);
	}
	state->memtuples = NULL;
	state->memtupsize = 0;
}

/*
 * begin_posindex - set up the file position index for dumptuples()
 *
 * On 64-bit builds the index takes over the memtuples array.  An entry fits
 * in a slot and is written at or below its row's slot once that tuple is
 * freed, so the dump never outgrows the array or overwrites a tuple.  32-bit
 * builds allocate a small array here, before the dump starts, so a failed
 * allocation leaves nothing to undo.
 */
static void
begin_posindex(Tuplestorestate *state)
{
	Assert(state->status == TSS_INMEM);
	Assert(state->posindex == NULL);

#if SIZEOF_VOID_P >= 8
	StaticAssertStmt(sizeof(TSFilePos) <= sizeof(void *),
					 "posindex entries must fit memtuples slots");
	state->posindex = (void *) state->memtuples;
	state->posindexsize = state->memtupsize;
#else
	/* Not checked against availMem, as the first row always needs an entry */
	state->posindex = MemoryContextAlloc(state->context->parent, 64);
	state->posindexsize = 64 / sizeof(TSFilePos);
	USEMEM(state, GetMemoryChunkSpace(state->posindex));
#endif
	state->posshift = 0;
}

/*
 * end_posindex - release the file position index
 *
 * A dump that failed leaves the index sharing the memtuples array, which
 * memtuples still owns until undo_failed_put() finishes the dump.
 */
static void
end_posindex(Tuplestorestate *state)
{
	if (state->posindex &&
		(void *) state->posindex != (void *) state->memtuples)
	{
		FREEMEM(state, GetMemoryChunkSpace(state->posindex));
		pfree(state->posindex);
	}
	state->posindex = NULL;
	state->posindexsize = 0;
	state->posshift = 0;
}

/*
 * grow_posindex - make room in the full file position index
 *
 * Grow the array, doubling it or taking what is left of work_mem.  Once
 * nothing is left, keep every other entry and double the spacing, so that the
 * index stays within work_mem however many rows there are.
 */
static void
grow_posindex(Tuplestorestate *state)
{
	int64		newsize;

	Assert((void *) state->posindex != (void *) state->memtuples);

	/* A repalloc adds only the difference */
	newsize = state->posindexsize +
		state->availMem / (int64) sizeof(TSFilePos);
	newsize = Min(newsize, 2 * (int64) state->posindexsize);
	newsize = Min(newsize, (int64) (MaxAllocSize / sizeof(TSFilePos)));

	if (newsize > state->posindexsize)
	{
		int64		oldspace = GetMemoryChunkSpace(state->posindex);

		state->posindex = repalloc_array(state->posindex, TSFilePos, newsize);
		FREEMEM(state, oldspace);
		USEMEM(state, GetMemoryChunkSpace(state->posindex));
		state->posindexsize = (int) newsize;
	}
	else
	{
		/* Round up, so that an odd count keeps its last entry */
		for (int idx = 0; idx < (int) (((int64) state->posindexsize + 1) / 2); idx++)
			state->posindex[idx] = state->posindex[2 * idx];
		state->posshift++;
	}
}

/*
 * tell_tuple_pos - the file position where the next row will start
 */
static TSFilePos
tell_tuple_pos(Tuplestorestate *state)
{
	TSFilePos	pos;
	int			file;
	pgoff_t		offset;

	BufFileTell(state->myfile, &file, &offset);
	if (offset < 0 || offset > PG_UINT32_MAX)
		elog(ERROR, "tuplestore temporary file offset %lld out of range",
			 (long long) offset);
	pos.file = file;
	pos.offset = (uint32) offset;
	return pos;
}

/*
 * note_tuple_pos - record that a row starts at file position "pos"
 *
 * Callers check TUPPOS_WANTED first.  Lookups ignore entries for rows at or
 * beyond state->tuples, so failing to append a row leaves no stale entry in
 * use.
 */
static void
note_tuple_pos(Tuplestorestate *state, int64 row, TSFilePos pos)
{
	int64		nrows = row - state->rowstrimmed;	/* rows before it */
	int64		idx;

	Assert(TUPPOS_WANTED(state, row));

	if ((nrows >> state->posshift) >= state->posindexsize)
	{
		grow_posindex(state);
		if (!TUPPOS_WANTED(state, row))
			return;
	}

	idx = nrows >> state->posshift;
	Assert(idx < state->posindexsize);
	state->posindex[idx] = pos;
}

/*
 * jump_steps - steps to reach "target" by jumping to known row "from"
 *
 * One for the jump, which may have to read another block, plus the walk; none
 * if "from" is the target.  Walking back needs the length words for backward
 * scans; without them this returns PG_INT64_MAX, so the candidate is never
 * chosen.
 */
static inline int64
jump_steps(Tuplestorestate *state, int64 from, int64 target)
{
	if (from == target)
		return 0;
	if (from > target && !state->backward)
		return PG_INT64_MAX;
	return 1 + (from > target ? from - target : target - from);
}

/*
 * seek_nearest_known - jump the active read pointer to a known file position
 * near "row" if that saves steps; the caller walks the rest
 *
 * Known positions are the index entries on either side of the target (the
 * write position stands for the end) and the other read pointers.  The one
 * with the fewest jump_steps is used, unless walking from where the pointer
 * is takes no more; a backward walk loses a tie, as its steps cost more.
 */
static void
seek_nearest_known(Tuplestorestate *state, int64 row)
{
	TSReadPointer *readptr = &state->readptrs[state->activeptr];
	int64		target = Min(row, state->tuples);	/* caller walks to EOF */
	int64		prev;
	int64		next;
	int64		start;
	int64		steps;
	int64		cur;
	int			anchor = -1;
	int			file;
	pgoff_t		offset;

	/* Rows of the entry at or before target and of the next, or the end */
	if (state->indexed)
	{
		Assert(state->posindex != NULL);
		prev = state->rowstrimmed +
			(((target - state->rowstrimmed) >> state->posshift)
			 << state->posshift);
		next = Min(prev + ((int64) 1 << state->posshift), state->tuples);
	}
	else
	{
		/* Only the two ends of the file are known */
		prev = state->rowstrimmed;
		next = state->tuples;
	}

	start = prev;
	steps = jump_steps(state, prev, target);
	if (jump_steps(state, next, target) < steps)
	{
		start = next;
		steps = jump_steps(state, next, target);
	}

	/* Steps of a walk from the current position */
	if (target >= readptr->row)
		cur = target - readptr->row;
	else
	{
		/* tuplestore_seek moves back only with EXEC_FLAG_BACKWARD */
		Assert(state->backward);
		cur = readptr->row - target;
	}

	/*
	 * An inactive read pointer's row and file position are exact.  Search the
	 * pointers only if every way so far takes more than one step, as most
	 * moves are by one row.
	 */
	if (Min(cur, steps) > 1)
	{
		for (int i = 0; i < state->readptrcount; i++)
		{
			TSReadPointer *other = &state->readptrs[i];
			int64		dist;

			if (i == state->activeptr || other->eof_reached)
				continue;
			dist = jump_steps(state, other->row, target);
			if (dist < steps)
			{
				steps = dist;
				start = other->row;
				anchor = i;
			}
		}
	}

	/* Walk from the current position unless that takes longer */
	if (target >= readptr->row ? cur <= steps : cur < steps)
		return;

	/* The end has no index entry, so its position is the write position */
	if (anchor >= 0)
	{
		file = state->readptrs[anchor].file;
		offset = state->readptrs[anchor].offset;
	}
	else if (start == state->tuples)
	{
		file = state->writepos_file;
		offset = state->writepos_offset;
	}
	else if (!state->indexed)
	{
		file = 0;
		offset = 0;
	}
	else
	{
		int64		idx = (start - state->rowstrimmed) >> state->posshift;

		Assert(idx < state->posindexsize);
		file = state->posindex[idx].file;
		offset = state->posindex[idx].offset;
	}

	if (BufFileSeek(state->myfile, file, offset, SEEK_SET) != 0)
		ereport(ERROR,
				(errcode_for_file_access(),
				 errmsg("could not seek in tuplestore temporary file")));
	readptr->row = start;
}

/*
 * release_heldtuple - free the tuple held for a slot by tuplestore_trim()
 */
static void
release_heldtuple(Tuplestorestate *state)
{
	if (state->heldtuple == NULL)
		return;
	FREEMEM(state, GetMemoryChunkSpace(state->heldtuple));
	pfree(state->heldtuple);
	state->heldtuple = NULL;
}

/*
 * switch_to_readfile - switch from state TSS_WRITEFILE to TSS_READFILE
 *
 * Save the write position and seek to the active read pointer's position.
 */
static void
switch_to_readfile(Tuplestorestate *state)
{
	TSReadPointer *readptr = &state->readptrs[state->activeptr];

	Assert(state->status == TSS_WRITEFILE);
	if (unlikely(PUT_FAILED(state)))
		undo_failed_put(state);
	BufFileTell(state->myfile,
				&state->writepos_file, &state->writepos_offset);
	rest_position(state, -1);
	if (!readptr->eof_reached)
		if (BufFileSeek(state->myfile,
						readptr->file, readptr->offset,
						SEEK_SET) != 0)
			ereport(ERROR,
					(errcode_for_file_access(),
					 errmsg("could not seek in tuplestore temporary file")));
	start_moving(state, state->activeptr);
	state->status = TSS_READFILE;
}

/*
 * undo_failed_put - leave the store as it was before a put that failed
 *
 * The failed put's tuple was never added to the store, so it is freed here.
 * A failed write is undone by truncating the file back to putstart, as the
 * put changed nothing else (see tuplestore_puttuple_common()).  A dump that
 * failed part way is finished without the tuple, so the store then holds the
 * rows it held before, in the file.  If that fails again, the next call
 * retries it.
 */
static void
undo_failed_put(Tuplestorestate *state)
{
	if (state->puttuple)
	{
		FREEMEM(state, GetMemoryChunkSpace(state->puttuple));
		heap_free_minimal_tuple(state->puttuple);
		state->puttuple = NULL;
	}
	if (state->status == TSS_INMEM)
		return;

	/* An index exists by now, and a failed dump misses no entry */
	Assert((state->posindex != NULL) == state->indexed);
	if (state->putstart_file >= 0)
	{
		/* This also moves the file's position back to there */
		BufFileTruncate(state->myfile, state->putstart_file,
						state->putstart_offset);
		state->putstart_file = -1;
	}
	if (state->memtuples != NULL)
		dumptuples(state);
}

/*
 * step_record_forward - move the temp file position forward by one tuple
 *
 * Returns false, without moving, at the end of the file.
 */
static bool
step_record_forward(Tuplestorestate *state)
{
	unsigned int tuplen = getlen(state, true);
	pgoff_t		rest;

	if (tuplen == 0)
		return false;
	if (state->backward)
		rest = tuplen;
	else
		rest = tuplen - sizeof(unsigned int);
	if (BufFileSeek(state->myfile, 0, rest, SEEK_CUR) != 0)
		ereport(ERROR,
				(errcode_for_file_access(),
				 errmsg("could not seek in tuplestore temporary file")));
	return true;
}

/*
 * step_record_backward - move the temp file position backward by one tuple
 *
 * Returns false, without moving, at the start of the file.
 */
static bool
step_record_backward(Tuplestorestate *state)
{
	unsigned int tuplen;

	Assert(state->backward);
	if ((tuplen = getlen(state, false)) == 0)
		return false;
	if (BufFileSeek(state->myfile, 0,
					-(pgoff_t) (tuplen + sizeof(unsigned int)),
					SEEK_CUR) != 0)
		ereport(ERROR,
				(errcode_for_file_access(),
				 errmsg("could not seek in tuplestore temporary file")));
	return true;
}

/*
 * tuplestore_rescan		- rewind the active read pointer to start
 */
void
tuplestore_rescan(Tuplestorestate *state)
{
	TSReadPointer *readptr = &state->readptrs[state->activeptr];

	Assert(readptr->eflags & EXEC_FLAG_REWIND);
	/* REWIND should have prevented trimming any tuples */
	Assert(state->rowstrimmed == 0);

	switch (state->status)
	{
		case TSS_INMEM:
			readptr->eof_reached = false;
			readptr->row = 0;
			readptr->current = 0;
			break;
		case TSS_WRITEFILE:
			/* Finish a failed dump first, as it sets file/offset from current */
			if (unlikely(PUT_FAILED(state)))
				undo_failed_put(state);
			readptr->eof_reached = false;
			readptr->row = 0;
			readptr->file = 0;
			readptr->offset = 0;
			hold_block(state, state->activeptr, 0);
			break;
		case TSS_READFILE:
			readptr->eof_reached = false;
			readptr->row = 0;
			if (BufFileSeek(state->myfile, 0, 0, SEEK_SET) != 0)
				ereport(ERROR,
						(errcode_for_file_access(),
						 errmsg("could not seek in tuplestore temporary file")));
			break;
		default:
			elog(ERROR, "invalid tuplestore state");
			break;
	}
}

/*
 * tuplestore_copy_read_pointer - copy a read pointer's state to another
 */
void
tuplestore_copy_read_pointer(Tuplestorestate *state,
							 int srcptr, int destptr)
{
	TSReadPointer *sptr = &state->readptrs[srcptr];
	TSReadPointer *dptr = &state->readptrs[destptr];
	int64		dheld;

	Assert(srcptr >= 0 && srcptr < state->readptrcount);
	Assert(destptr >= 0 && destptr < state->readptrcount);

	/* Assigning to self is a no-op */
	if (srcptr == destptr)
		return;

	check_read_pointer_rows(state);

	/* Keep dptr's own hold, which hold_block() below must release */
	dheld = dptr->heldblk;

	if (dptr->eflags != sptr->eflags)
	{
		/* Possible change of overall eflags, so copy and then recompute */
		int			eflags;
		int			i;

		*dptr = *sptr;
		eflags = state->readptrs[0].eflags;
		for (i = 1; i < state->readptrcount; i++)
			eflags |= state->readptrs[i].eflags;
		state->eflags = eflags;
	}
	else
		*dptr = *sptr;
	dptr->heldblk = dheld;

	switch (state->status)
	{
		case TSS_INMEM:
		case TSS_WRITEFILE:
			/* no work */
			break;
		case TSS_READFILE:

			/*
			 * This case is a bit tricky since the active read pointer's
			 * position corresponds to the seek point, not what is in its
			 * variables.  Assigning to the active requires a seek, and
			 * assigning from the active requires a tell, except when
			 * eof_reached.
			 */
			if (destptr == state->activeptr)
			{
				if (dptr->eof_reached)
				{
					if (BufFileSeek(state->myfile,
									state->writepos_file,
									state->writepos_offset,
									SEEK_SET) != 0)
						ereport(ERROR,
								(errcode_for_file_access(),
								 errmsg("could not seek in tuplestore temporary file")));
				}
				else
				{
					if (BufFileSeek(state->myfile,
									dptr->file, dptr->offset,
									SEEK_SET) != 0)
						ereport(ERROR,
								(errcode_for_file_access(),
								 errmsg("could not seek in tuplestore temporary file")));
				}
			}
			else if (srcptr == state->activeptr)
			{
				if (!dptr->eof_reached)
					BufFileTell(state->myfile,
								&dptr->file,
								&dptr->offset);
			}
			break;
		default:
			elog(ERROR, "invalid tuplestore state");
			break;
	}
	/* Hold dptr's new block, unless it is the one moving, which holds none */
	if (state->status == TSS_READFILE && destptr == state->activeptr)
		hold_block(state, destptr, -1);
	else if (state->status == TSS_READFILE && srcptr == state->activeptr)
		hold_block(state, destptr, dptr->eof_reached ? -1 :
				   BufFileRestBlock(state->myfile));
	else if (state->status != TSS_INMEM)
		hold_block(state, destptr, sptr->heldblk);
}

/*
 * tuplestore_trim	- remove all no-longer-needed tuples
 *
 * Calling this function authorizes the tuplestore to delete all tuples
 * before the oldest read pointer, if no read pointer is marked as requiring
 * REWIND capability.  However, such deletion doesn't change the absolute
 * row numbers associated with tuples or read pointer positions.
 *
 * Note: this is obviously safe if no pointer has BACKWARD capability either.
 * If a pointer is marked as BACKWARD but not REWIND capable, it means that
 * the pointer can be moved backward but not before the oldest other read
 * pointer.
 */
void
tuplestore_trim(Tuplestorestate *state)
{
	int			oldest;
	int			nremove;
	int			i;

	/*
	 * Truncation is disallowed if any read pointer requires rewind
	 * capability.
	 */
	if (state->eflags & EXEC_FLAG_REWIND)
		return;

	/*
	 * We don't bother trimming temp files since it usually would mean more
	 * work than just letting them sit in kernel buffers until they age out.
	 */
	if (state->status != TSS_INMEM)
		return;

	check_read_pointer_rows(state);

	/* Find the oldest read pointer */
	oldest = state->memtupcount;
	for (i = 0; i < state->readptrcount; i++)
	{
		if (!state->readptrs[i].eof_reached)
			oldest = Min(oldest, state->readptrs[i].current);
	}

	/*
	 * Note: you might think we could simply free all the tuples before the
	 * oldest "current", since that one is the next to be returned.  However,
	 * since tuplestore_gettuple returns a direct pointer to our internal copy
	 * of the tuple, it's likely that the caller has still got the tuple just
	 * before "current" referenced in a slot.  So we remove that tuple from
	 * the array like the others, but temporarily keep it in heldtuple instead
	 * of freeing it.  It is then not a position any read pointer can move to.
	 * (Strictly speaking, we could require such callers to use the "copy"
	 * flag to tuplestore_gettupleslot, but for efficiency we allow this one
	 * case to not use "copy".)
	 */
	nremove = oldest;
	if (nremove <= state->memtupdeleted)
		return;					/* nothing to do */

	Assert(nremove <= state->memtupcount);

	/* before freeing any memory, update the statistics */
	tuplestore_updatemax(state);

	/* Any tuple held from an earlier trim is older still, so free it now */
	release_heldtuple(state);

	/* Release no-longer-needed tuples, except the last one */
	for (i = state->memtupdeleted; i < nremove - 1; i++)
	{
		FREEMEM(state, GetMemoryChunkSpace(state->memtuples[i]));
		pfree(state->memtuples[i]);
		state->memtuples[i] = NULL;
		/* As in dumptuples(), increment memtupdeleted synchronously */
		state->memtupdeleted++;
		state->rowstrimmed++;
	}

	/* Hold the last one instead, as a caller may still have it in a slot */
	state->heldtuple = state->memtuples[i];
	state->memtuples[i] = NULL;
	state->memtupdeleted++;
	state->rowstrimmed++;

	Assert(state->memtupdeleted == nremove);

	/*
	 * If nremove is less than 1/8th memtupcount, just stop here, leaving the
	 * "deleted" slots as NULL.  This prevents us from expending O(N^2) time
	 * repeatedly memmove-ing a large pointer array.  The worst case space
	 * wastage is pretty small, since it's just pointers and not whole tuples.
	 */
	if (nremove < state->memtupcount / 8)
		return;

	/*
	 * Slide the array down and readjust pointers.
	 *
	 * It is extremely common for there to be exactly one non-removed tuple;
	 * so optimize that case.
	 */
	if (state->memtupcount - nremove == 1)
		state->memtuples[0] = state->memtuples[nremove];
	else
		memmove(state->memtuples, state->memtuples + nremove,
				(state->memtupcount - nremove) * sizeof(void *));

	state->memtupdeleted = 0;
	state->memtupcount -= nremove;
	for (i = 0; i < state->readptrcount; i++)
	{
		if (!state->readptrs[i].eof_reached)
			state->readptrs[i].current -= nremove;
	}

	check_read_pointer_rows(state);
}

/*
 * Validate each read pointer's absolute row number against other state.
 */
#ifdef USE_ASSERT_CHECKING
static void
check_read_pointer_rows(Tuplestorestate *state)
{
	/* base is the row number of memtuples[0], if we're in INMEM state */
	int64		base = state->tuples - state->memtupcount;

	if (state->status == TSS_INMEM)
		Assert(base == state->rowstrimmed - state->memtupdeleted);

	for (int i = 0; i < state->readptrcount; i++)
	{
		TSReadPointer *readptr = &state->readptrs[i];

		if (readptr->eof_reached)
			continue;			/* row is not valid in eof_reached state */
		/* row mustn't be before oldest tuple, nor beyond the EOF point */
		Assert(readptr->row >= state->rowstrimmed &&
			   readptr->row <= state->tuples);
		if (state->status == TSS_INMEM)
			Assert(readptr->row == base + readptr->current);
		/* in the file states there's no equivalently simple check */
	}

	/*
	 * The position that moves holds no block, nor does a pointer at EOF, and
	 * BufFile has the holds of the others; see hold_block().
	 */
	if (state->status != TSS_READFILE)
		Assert(state->writeblk == -1);
	if (state->status == TSS_READFILE)
		Assert(state->readptrs[state->activeptr].heldblk == -1);
	if (state->myfile != NULL)
	{
		int			nholds = state->writeblk >= 0 ? 1 : 0;

		for (int i = 0; i < state->readptrcount; i++)
		{
			TSReadPointer *readptr = &state->readptrs[i];

			if (readptr->heldblk < 0)
				continue;
			Assert(!readptr->eof_reached && state->status != TSS_INMEM);
			nholds++;
		}
		Assert(nholds == BufFileCountHolds(state->myfile, -1));
	}
}
#endif

/*
 * create_tempfile - create the store's temp file, to dump into
 */
static void
create_tempfile(Tuplestorestate *state)
{
	ResourceOwner oldowner;
	MemoryContext oldcxt;

	/* Make sure that the temp file(s) are created in suitable tablespaces */
	PrepareTempTablespaces();

	/* associate the file with the store's resource owner */
	oldowner = CurrentResourceOwner;
	CurrentResourceOwner = state->resowner;

	/*
	 * We switch out of the state->context as this is a generation context,
	 * which isn't ideal for allocations relating to the BufFile.
	 */
	oldcxt = MemoryContextSwitchTo(state->context->parent);

	state->myfile = BufFileCreateTemp(state->interXact);
	if (state->use_stones)
		BufFileUseSteppingStones(state->myfile);

	MemoryContextSwitchTo(oldcxt);

	CurrentResourceOwner = oldowner;
}

/*
 * tuplestore_updatemax
 *		Update the maximum space used by this tuplestore and the method used
 *		for storage.
 */
static void
tuplestore_updatemax(Tuplestorestate *state)
{
	if (state->status == TSS_INMEM)
		state->maxSpace = Max(state->maxSpace,
							  state->allowedMem - state->availMem);
	else
	{
		state->maxSpace = Max(state->maxSpace,
							  BufFileSize(state->myfile));

		/*
		 * usedDisk never gets set to false again after spilling to disk, even
		 * if tuplestore_clear() is called and new tuples go to memory again.
		 */
		state->usedDisk = true;
	}
}

/*
 * tuplestore_get_stats
 *		Obtain statistics about the maximum space used by the tuplestore.
 *		These statistics are the maximums and are not reset by calls to
 *		tuplestore_trim() or tuplestore_clear().
 */
void
tuplestore_get_stats(Tuplestorestate *state, bool *used_disk, int64 *max_space)
{
	tuplestore_updatemax(state);

	*used_disk = state->usedDisk;
	*max_space = state->maxSpace;
}

/*
 * tuplestore_in_memory
 *
 * Returns true if the tuplestore has not spilled to disk since it was
 * created or last cleared.
 *
 * XXX exposing this is a violation of modularity ... should get rid of it.
 */
bool
tuplestore_in_memory(Tuplestorestate *state)
{
	return (state->status == TSS_INMEM);
}


/*
 * Tape interface routines
 */

/*
 * forget_held_blocks - clear holds and cached length words
 *
 * The holds went away with the old file, or a new one has none yet.
 */
static void
forget_held_blocks(Tuplestorestate *state)
{
	for (int i = 0; i < state->readptrcount; i++)
	{
		state->readptrs[i].heldblk = -1;
		state->readptrs[i].backlenpos.file = -1;
	}
	state->writeblk = -1;
}

/*
 * hold_pointers_at - read pointers at memtuples index 'current' hold 'blk'
 */
static void
hold_pointers_at(Tuplestorestate *state, int current, int64 blk)
{
	for (int j = 0; j < state->readptrcount; j++)
	{
		if (state->readptrs[j].current == current &&
			!state->readptrs[j].eof_reached)
			hold_block(state, j, blk);
	}
}

/*
 * hold_block - make read pointer 'ptr', or the write end for -1, hold block
 * 'blk' in place of its current one
 *
 * BufFile never reuses the buffer of a held block, so a position finds it there
 * when it moves again.  With 'blk' -1, or a block that is not in a buffer, it
 * holds none.
 *
 * One position moves in the file at a time: the write end in state
 * WRITEFILE, the active read pointer in state READFILE.  It holds no block
 * (see BufFileStartWalk()).  Every other position is at rest and holds the
 * block it stopped in, except a read pointer at EOF, which holds none.
 */
static void
hold_block(Tuplestorestate *state, int ptr, int64 blk)
{
	int64	   *held = ptr >= 0 ? &state->readptrs[ptr].heldblk : &state->writeblk;

	if (*held == blk)
		return;
	if (*held >= 0)
		BufFileUnholdBlock(state->myfile, *held);
	*held = blk >= 0 && BufFileHoldBlock(state->myfile, blk) ? blk : -1;
}

/*
 * rest_position - read pointer 'ptr', or the write end for -1, stops moving
 * at the file's current position and holds its block
 */
static void
rest_position(Tuplestorestate *state, int ptr)
{
	bool		eof = ptr >= 0 && state->readptrs[ptr].eof_reached;

	hold_block(state, ptr, eof ? -1 : BufFileRestBlock(state->myfile));
}

/*
 * start_moving - read pointer 'ptr', or the write end for -1, starts moving
 * from the file's current position, to which the caller has sought
 *
 * It gives up its hold, and its block becomes the first of its walk.
 */
static void
start_moving(Tuplestorestate *state, int ptr)
{
	int64	   *held = ptr >= 0 ? &state->readptrs[ptr].heldblk : &state->writeblk;
	int64		blk = *held;

	if (blk >= 0)
		BufFileUnholdBlock(state->myfile, blk);
	*held = -1;
	BufFileStartWalk(state->myfile, blk);
}

/*
 * getlen - read the next length word in the direction the read position
 *		moves ('forward')
 *
 * Forward, read the front length word and move past it.  Backward, read the
 * trailing length word just before the position without moving it.  Returns
 * 0 at the end of the file (the start, backward), where there is no word.
 */
static unsigned int
getlen(Tuplestorestate *state, bool forward)
{
	TSReadPointer *readptr = &state->readptrs[state->activeptr];
	unsigned int len;
	size_t		nbytes;

	if (forward)
		nbytes = BufFileReadMaybeEOF(state->myfile, &len, sizeof(len), true);
	else
	{
		TSFilePos	pos = tell_tuple_pos(state);

		/*
		 * The word read here before is still valid, as the file is never
		 * truncated below what was read.  Not reading it again keeps a
		 * backward scan from going back into the block of the position once
		 * it has read the tuple before it.
		 */
		if (pos.file == readptr->backlenpos.file &&
			pos.offset == readptr->backlenpos.offset)
			return readptr->backlen;
		nbytes = BufFilePeekBackward(state->myfile, &len, sizeof(len), 0);
		if (nbytes != 0)
		{
			readptr->backlenpos = pos;
			readptr->backlen = len;
		}
	}
	if (nbytes == 0)
		return 0;
	else
		return len;
}


/*
 * Routines specialized for HeapTuple case
 *
 * The stored form is actually a MinimalTuple, but for largely historical
 * reasons we allow COPYTUP to work from a HeapTuple.
 *
 * Since MinimalTuple already has length in its first word, we don't need
 * to write that separately.
 */

static void *
copytup_heap(Tuplestorestate *state, void *tup)
{
	MinimalTuple tuple;

	tuple = minimal_tuple_from_heap_tuple((HeapTuple) tup, 0);
	USEMEM(state, GetMemoryChunkSpace(tuple));
	return tuple;
}

static void
writetup_heap(Tuplestorestate *state, void *tup)
{
	MinimalTuple tuple = (MinimalTuple) tup;

	/* the part of the MinimalTuple we'll write: */
	char	   *tupbody = (char *) tuple + MINIMAL_TUPLE_DATA_OFFSET;
	unsigned int tupbodylen = tuple->t_len - MINIMAL_TUPLE_DATA_OFFSET;

	/* total on-disk footprint: */
	unsigned int tuplen = tupbodylen + sizeof(int);

	BufFileWrite(state->myfile, &tuplen, sizeof(tuplen));
	BufFileWrite(state->myfile, tupbody, tupbodylen);
	if (state->backward)		/* need trailing length word? */
		BufFileWrite(state->myfile, &tuplen, sizeof(tuplen));

	FREEMEM(state, GetMemoryChunkSpace(tuple));
	heap_free_minimal_tuple(tuple);
}

/*
 * tuple_file_size - bytes writetup_heap() writes for a tuple, where 'trailer'
 * is the size of the trailing length word, or 0 if there is none
 */
static int64
tuple_file_size(void *tup, int trailer)
{
	MinimalTuple tuple = (MinimalTuple) tup;

	return tuple->t_len - MINIMAL_TUPLE_DATA_OFFSET + sizeof(int) + trailer;
}

/*
 * dump_file_size - bytes dumptuples() would write for the rows in memory,
 * and then a put of 'tuple' in the file state
 */
static int64
dump_file_size(Tuplestorestate *state, void *tuple)
{
	int			trailer =
		(state->eflags & EXEC_FLAG_BACKWARD) ? sizeof(int) : 0;
	int64		total = tuple_file_size(tuple, trailer);

	Assert(state->writetup == writetup_heap);
	for (int i = state->memtupdeleted; i < state->memtupcount; i++)
		total += tuple_file_size(state->memtuples[i], trailer);
	return total;
}

static void *
readtup_heap(Tuplestorestate *state, unsigned int len, bool forward)
{
	unsigned int tupbodylen = len - sizeof(int);
	unsigned int tuplen = tupbodylen + MINIMAL_TUPLE_DATA_OFFSET;
	MinimalTuple tuple = (MinimalTuple) palloc(tuplen);
	char	   *tupbody = (char *) tuple + MINIMAL_TUPLE_DATA_OFFSET;

	tuple->t_len = tuplen;
	if (forward)
	{
		/* read in the tuple proper */
		BufFileReadExact(state->myfile, tupbody, tupbodylen);
		if (state->backward)	/* need trailing length word? */
			BufFileReadExact(state->myfile, &tuplen, sizeof(tuplen));
		return tuple;
	}

	/*
	 * Backward: the position is just after the trailing length word, where a
	 * forward read of the record would end up anyway, so read the tuple
	 * proper before that word in place instead of seeking back and forth. The
	 * next step back reads the word, so skip it; see BufFilePeekBackward().
	 */
	Assert(state->backward);
	BufFilePeekBackward(state->myfile, tupbody, tupbodylen,
						sizeof(unsigned int));
	return tuple;
}
