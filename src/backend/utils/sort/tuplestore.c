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
 * when needed.  If the store may be read backward, a second temp file then
 * keeps the position of every row, so that a seek is one jump however far it
 * goes; otherwise each row has a length word before it, and a seek steps
 * over the rows in between.
 *
 * Upon creation, a tuplestore supports a single read pointer, numbered 0.
 * Additional read pointers can be created using tuplestore_alloc_read_pointer,
 * and given back with tuplestore_free_read_pointer when done; a later
 * allocation reuses the freed slot.  Pointer 0 cannot be freed.
 * Mark/restore behavior is supported by copying read pointers.
 *
 * Backward scan is allowed only when the caller requests that capability.
 * Capabilities must be requested before putting any tuples into the
 * tuplestore (see tuplestore_set_eflags and tuplestore_alloc_read_pointer).
 * Rewind is normally allowed but can be turned off via tuplestore_set_eflags;
 * turning off rewind for all read pointers enables truncation of the
 * tuplestore at the oldest read point for minimal memory usage.  (The caller
 * must explicitly call tuplestore_trim at appropriate times for truncation to
 * actually happen.)
 *
 * Note: in TSS_WRITEFILE state, the temp file's seek position is the
 * current write position, which is always the end of the file, or is within
 * a tuple whose put failed (see putstart).  In TSS_READFILE state the temp
 * file's seek position is the active read pointer's position, or anywhere
 * if that pointer is at EOF after a failed read or seek (see TSReadPointer),
 * and that read pointer isn't kept up to date.  We update it using
 * BufFileTellPos() before switching to the other state or activating a
 * different read pointer.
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
 * State for a single read pointer.
 *
 * eflags shows the capability flags required for this pointer (which can
 * be different from one pointer to another).
 *
 * eof_reached is set true when the pointer is moved to EOF, as by a forward
 * read that fails to fetch another tuple.  While it is true, the pointer's
 * read position is implicitly equal to the write position, and we do not
 * maintain row/current/pos.  This rule saves us from having to
 * update such read pointers each time we write.  A read in a file state also
 * sets it until it has read its tuple, so that a read that fails part way
 * leaves the pointer at EOF; whatever leaves EOF then sets the position
 * outright (from the index, a saved pos, the file's start, or for a put the
 * row just written) and never trusts where the file was left.
 *
 * unused is set by tuplestore_free_read_pointer(); the slot then stays at
 * EOF, holds no block, and waits for tuplestore_alloc_read_pointer() to
 * reuse it.
 *
 * row is the absolute row number of the next record to be read by this
 * pointer, counting from 0 as the first record inserted after tuplestore
 * creation or tuplestore_clear().  (Note that tuplestore_trim() does not
 * renumber rows, though it does make earlier rows inaccessible.)
 *
 * current is valid only in state INMEM: it is the pointer's current read
 * position as an index into the in-memory array.
 *
 * pos is valid in the non-INMEM states: it is the pointer's current read
 * position in the underlying BufFile.  In state WRITEFILE, all pointers' pos
 * fields are valid.  In state READFILE, inactive read pointers have valid
 * pos, but the active read pointer implicitly has position equal to the temp
 * file's seek position, and we do not update its pos field.  Until
 * undo_failed_put() finishes a dump that failed part way, pointers at rows
 * still in memory keep using current.
 */
typedef struct
{
	int			eflags;			/* capability flags */
	bool		eof_reached;	/* read has reached EOF */
	bool		unused;			/* freed, waiting to be reused */
	int64		heldblk;		/* file block it holds in BufFile, -1 if none */
	int64		idxheldblk;		/* index file block it holds, -1 if none */
	/* remaining fields are only valid when !eof_reached */
	int64		row;			/* next absolute row number to read */
	/* fields only valid in INMEM state: */
	int			current;		/* next array index to read */
	/* fields only valid in WRITEFILE/READFILE state: */
	int64		pos;			/* byte position in temp file */
} TSReadPointer;

/*
 * Private state of a Tuplestore operation.
 */
struct Tuplestorestate
{
	TupStoreStatus status;		/* enumerated value as shown above */
	int			eflags;			/* capability flags (OR of pointers' flags) */
	bool		interXact;		/* keep open through transactions? */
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
	 * Function to read a stored tuple of 'len' bytes from tape back into
	 * memory.  Create and return a palloc'd copy, and decrease
	 * state->availMem by the amount of memory space consumed.
	 */
	void	   *(*readtup) (Tuplestorestate *state, unsigned int len);

	/*
	 * This array holds pointers to tuples in memory if we are in state INMEM.
	 * Once a dump to the file has succeeded it is freed and NULL.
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
	 * The read positions are in the read pointers.  The write position is
	 * always the end of the file.
	 */
	TSReadPointer *readptrs;	/* array of read pointers */
	int			activeptr;		/* index of the active read pointer */
	int			readptrcount;	/* number of slots in use or freed */
	int			readptrsinuse;	/* number of slots in use */
	int			readptrsize;	/* allocated length of readptrs array */

	/*
	 * In file states, idxfile has the data file position of absolute row
	 * idxbase + i at byte 8 * i, for every row and then the end of the file,
	 * so row r is pos[r + 1] - pos[r] bytes long.  The data file has only the
	 * tuple bodies.  A store without EXEC_FLAG_BACKWARD has no index file;
	 * its data file has a length word before each body, and it reads and
	 * seeks forward only.
	 */
	BufFile    *idxfile;
	int64		idxbase;
	int64		idxentries;		/* entries written in full */

	/* The block the write end holds in BufFile, or -1; see hold_block() */
	int64		writeblk;
	int64		idxwriteblk;	/* and in the index file */

	/*
	 * putstart is where the row being written to the file started, for a put
	 * or a dump.  puttuple is the tuple of the put under way.  A failed put
	 * can leave either one set, for undo_failed_put().  They are -1 and NULL
	 * when no put is under way.
	 */
	int64		putstart;
	void	   *puttuple;

	/*
	 * The functions that put and get a tuple in the current state, chosen by
	 * set_access() whenever the state changes.  put is put_undo while a put
	 * that may fail is under way, and stays so if it failed.
	 */
	void		(*put) (Tuplestorestate *state, void *tuple);
	void	   *(*get) (Tuplestorestate *state, bool forward, bool *should_free);
};

/*
 * Initial size of the memtuples array; must be more than
 * ALLOCSET_SEPARATE_THRESHOLD, see comments in grow_memtuples().
 */
#define TUPLESTORE_INITIAL_MEMTUPSIZE \
	Max(16384 / sizeof(void *), ALLOCSET_SEPARATE_THRESHOLD / sizeof(void *) + 1)

#define COPYTUP(state,tup)	((*(state)->copytup) (state, tup))
#define WRITETUP(state,tup) ((*(state)->writetup) (state, tup))
#define READTUP(state,len)	((*(state)->readtup) (state, len))
#define LACKMEM(state)		((state)->availMem < 0)
#define USEMEM(state,amt)	((state)->availMem -= (amt))
#define FREEMEM(state,amt)	((state)->availMem += (amt))

/*
 * Did a put fail part way, leaving work for undo_failed_put()?  See putstart,
 * puttuple and memtuples.
 */
#define PUT_FAILED(state) \
	((state)->puttuple != NULL || (state)->putstart >= 0 || \
	 ((state)->status != TSS_INMEM && (state)->memtuples != NULL))

/*
 * Undo a failed put before forming the next tuple, so that an error in the
 * undo leaks no new tuple.  Only put_undo can mean that a put failed.
 */
#define UNDO_FAILED_PUT(state) \
	do { \
		if (unlikely((state)->put == put_undo)) \
			undo_failed_put(state); \
	} while (0)

/*--------------------
 *
 * NOTES about on-tape representation of tuples:
 *
 * The data file holds the stored tuples one after another.  The stored tuple
 * need not match the in-memory representation of the tuple --- any
 * conversion needed is the job of the writetup and readtup routines.  With
 * an index file, which holds the data file position of every tuple and then
 * the end of the data file, each an int64, a tuple's length is the
 * difference of two neighboring entries and nothing is between the tuples.
 * Without one, writetup writes an unsigned int length before each tuple.
 *
 * Either way, when readtup is called, the tape is positioned at the start of
 * the tuple data, and readtup must read 'len' bytes and advance past them.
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
 * plus the space used by the variable-size array memtuples.
 * The BufFiles' buffers are not counted.  The write end and the read
 * pointers hold at most one block of each file, and the one of them that is
 * moving holds none (see hold_block()).  BufFile allocates a new buffer only
 * while the pool has fewer than one per held block, one for the position
 * that is moving, and temp_file_extra_buffers.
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
static void set_access(Tuplestorestate *state);
static void put_inmem(Tuplestorestate *state, void *tuple);
static void put_writefile(Tuplestorestate *state, void *tuple);
static void put_readfile(Tuplestorestate *state, void *tuple);
static void put_undo(Tuplestorestate *state, void *tuple);
static void *get_inmem(Tuplestorestate *state, bool forward,
					   bool *should_free);
static void *get_writefile(Tuplestorestate *state, bool forward,
						   bool *should_free);
static void *get_readfile(Tuplestorestate *state, bool forward,
						  bool *should_free);
static void *get_readfile_index(Tuplestorestate *state, bool forward,
								bool *should_free);
static void dumptuples(Tuplestorestate *state);
static void begin_idxfile(Tuplestorestate *state);
static void end_idxfile(Tuplestorestate *state);
static void append_tuple_end(Tuplestorestate *state, int64 row, int64 end);
static int64 lookup_tuple_pos(Tuplestorestate *state, int64 row);
static void seek_data(Tuplestorestate *state, int64 pos);
static bool seek_forward(Tuplestorestate *state, int64 row);
static void release_heldtuple(Tuplestorestate *state);
static void switch_to_readfile(Tuplestorestate *state);
static void undo_failed_put(Tuplestorestate *state);
static void forget_held_blocks(Tuplestorestate *state);
static void hold_block(Tuplestorestate *state, int ptr, int64 blk);
static void rest_position(Tuplestorestate *state, int ptr);
static void start_moving(Tuplestorestate *state, int ptr);
static void hold_pointers_at(Tuplestorestate *state, int current, int64 blk);
#ifdef USE_ASSERT_CHECKING
static void check_read_pointer_rows(Tuplestorestate *state);
#else
#define check_read_pointer_rows(state)	((void) 0)
#endif
static void create_tempfile(Tuplestorestate *state);
static void tuplestore_updatemax(Tuplestorestate *state);
static void *copytup_heap(Tuplestorestate *state, void *tup);
static void writetup_heap(Tuplestorestate *state, void *tup);
static int64 tuple_file_size(Tuplestorestate *state, void *tup);
static int64 dump_file_size(Tuplestorestate *state, void *tuple);
static void *readtup_heap(Tuplestorestate *state, unsigned int len);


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
	state->putstart = -1;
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
	state->readptrsinuse = 1;
	state->readptrsize = 8;		/* arbitrary */
	state->readptrs = palloc_array(TSReadPointer, state->readptrsize);

	state->readptrs[0].eflags = eflags;
	state->readptrs[0].eof_reached = false;
	state->readptrs[0].unused = false;
	state->readptrs[0].row = 0;
	state->readptrs[0].current = 0;
	state->readptrs[0].heldblk = -1;
	state->readptrs[0].idxheldblk = -1;
	state->writeblk = -1;
	state->idxwriteblk = -1;

	set_access(state);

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
	if (state->idxfile)
		BufFileUseSteppingStones(state->idxfile);
}

/*
 * tuplestore_alloc_read_pointer - allocate another read pointer.
 *
 * Returns the pointer's index.
 *
 * The new pointer initially copies the position of read pointer 0.
 * It can have its own eflags, but if any data has been inserted into
 * the tuplestore, these eflags must not represent an increase in
 * requirements.  A slot freed by tuplestore_free_read_pointer() is reused.
 */
int
tuplestore_alloc_read_pointer(Tuplestorestate *state, int eflags)
{
	int			ptr;

	/* Check for possible increase of requirements */
	if (state->status != TSS_INMEM || state->tuples != 0)
	{
		if ((state->eflags | eflags) != state->eflags)
			elog(ERROR, "too late to require new tuplestore eflags");
	}

	/* Reuse a freed slot if there is one, else make room for another */
	ptr = state->readptrcount;
	if (state->readptrsinuse < state->readptrcount)
	{
		for (ptr = 1; ptr < state->readptrcount; ptr++)
		{
			if (state->readptrs[ptr].unused)
				break;
		}
	}
	if (ptr == state->readptrcount &&
		state->readptrcount >= state->readptrsize)
	{
		int			newcnt = state->readptrsize * 2;

		state->readptrs = repalloc_array(state->readptrs, TSReadPointer, newcnt);
		state->readptrsize = newcnt;
	}

	/* And set it up */
	state->readptrs[ptr] = state->readptrs[0];
	state->readptrs[ptr].eflags = eflags;
	state->readptrs[ptr].unused = false;

	/*
	 * In READFILE state the active read pointer's position is the temp file's
	 * seek point, not what is in its variables.  So if we copied the active
	 * pointer, we must update the new pointer's position with a tell().
	 */
	if (state->status == TSS_READFILE &&
		state->activeptr == 0 &&
		!state->readptrs[0].eof_reached)
		state->readptrs[ptr].pos = BufFileTellPos(state->myfile);

	state->eflags |= eflags;

	if (ptr == state->readptrcount)
		state->readptrcount++;
	state->readptrsinuse++;
	state->readptrs[ptr].heldblk = -1;
	state->readptrs[ptr].idxheldblk = -1;
	if (state->status != TSS_INMEM)
		hold_block(state, ptr,
				   state->status != TSS_READFILE || state->activeptr != 0 ?
				   state->readptrs[0].heldblk :
				   state->readptrs[0].eof_reached ? -1 :
				   BufFileRestBlock(state->myfile));

	return ptr;
}

/*
 * tuplestore_free_read_pointer - give back a read pointer that is done
 *
 * Its slot holds no block and waits for tuplestore_alloc_read_pointer() to
 * reuse it.  If it is active, read pointer 0 becomes active.  Read pointer 0
 * cannot be freed, as new pointers copy it.  The freed slot keeps its eflags,
 * so the overall eflags do not change until the slot is reused; dropping a
 * flag here would make a later allocation that needs it fail.
 */
void
tuplestore_free_read_pointer(Tuplestorestate *state, int ptr)
{
	TSReadPointer *readptr = &state->readptrs[ptr];

	Assert(ptr > 0 && ptr < state->readptrcount);
	Assert(!readptr->unused);

	if (ptr == state->activeptr)
		tuplestore_select_read_pointer(state, 0);

	hold_block(state, ptr, -1);
	readptr->eof_reached = true;
	readptr->unused = true;
	state->readptrsinuse--;

	check_read_pointer_rows(state);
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
	end_idxfile(state);
	forget_held_blocks(state);
	state->putstart = -1;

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
		if (readptr->unused)
			continue;
		readptr->eof_reached = false;
		readptr->row = 0;
		readptr->current = 0;
	}
	set_access(state);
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
	end_idxfile(state);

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
	if (unlikely(state->readptrs[ptr].unused))
		elog(ERROR, "cannot use freed tuplestore read pointer %d", ptr);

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
				oldptr->pos = BufFileTellPos(state->myfile);
			rest_position(state, state->activeptr);

			/*
			 * We have to make the temp file's seek position equal to the
			 * logical position of the new read pointer.  In eof_reached
			 * state, that's the EOF.
			 */
			if (BufFileSeekPos(state->myfile,
							   readptr->eof_reached ?
							   BufFileSize(state->myfile) : readptr->pos,
							   SEEK_SET) != 0)
				ereport(ERROR,
						(errcode_for_file_access(),
						 errmsg("could not seek in tuplestore temporary file")));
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

	UNDO_FAILED_PUT(state);

	oldcxt = MemoryContextSwitchTo(state->context);

	/*
	 * Form a MinimalTuple in working memory
	 */
	tuple = ExecCopySlotMinimalTuple(slot);
	USEMEM(state, GetMemoryChunkSpace(tuple));

	check_read_pointer_rows(state);
	state->put(state, tuple);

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

	UNDO_FAILED_PUT(state);

	oldcxt = MemoryContextSwitchTo(state->context);

	/*
	 * Copy the tuple.  (Must do this even in WRITEFILE case.  Note that
	 * COPYTUP includes USEMEM, so we needn't do that here.)
	 */
	tuple = COPYTUP(state, tuple);

	check_read_pointer_rows(state);
	state->put(state, tuple);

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

	UNDO_FAILED_PUT(state);

	oldcxt = MemoryContextSwitchTo(state->context);

	tuple = heap_form_minimal_tuple(tdesc, values, isnull, 0);
	USEMEM(state, GetMemoryChunkSpace(tuple));

	check_read_pointer_rows(state);
	state->put(state, tuple);

	MemoryContextSwitchTo(oldcxt);
}

/*
 * set_access - choose the put and get functions for the store's state
 *
 * This runs right after every change of state, before anything that can
 * fail, so that a put or a get does not test the state.  After a put that
 * failed part way, put_undo is chosen.
 */
static void
set_access(Tuplestorestate *state)
{
	switch (state->status)
	{
		case TSS_INMEM:
			state->put = put_inmem;
			state->get = get_inmem;
			break;
		case TSS_WRITEFILE:
			state->put = put_writefile;
			state->get = get_writefile;
			break;
		case TSS_READFILE:
			state->put = put_readfile;
			state->get = state->idxfile ? get_readfile_index : get_readfile;
			break;
	}
	if (PUT_FAILED(state))
		state->put = put_undo;
}

/*
 * put_inmem - put a tuple into the array, or dump the store to a file
 */
static void
put_inmem(Tuplestorestate *state, void *tuple)
{
	TSReadPointer *readptr;
	int			i;

	/*
	 * Grow the array as needed.  We try while one free slot remains; if that
	 * fails, the tuple is not stashed and we switch to tape-based operation.
	 */
	if (unlikely(state->memtupcount >= state->memtupsize - 1))
	{
		state->put = put_undo;
		state->puttuple = tuple;
		(void) grow_memtuples(state);
		state->puttuple = NULL;
		state->put = put_inmem;
		Assert(state->memtupcount < state->memtupsize);
	}

	/* Stash the tuple if it leaves array slots and memory to spare */
	if (likely(state->memtupcount + 1 < state->memtupsize && !LACKMEM(state)))
	{
		state->memtuples[state->memtupcount++] = tuple;
		state->tuples++;

		/* Update read pointers as needed; see API spec above */
		readptr = state->readptrs;
		for (i = 0; i < state->readptrcount; readptr++, i++)
		{
			if (readptr->eof_reached && !readptr->unused &&
				i != state->activeptr)
			{
				readptr->eof_reached = false;
				readptr->row = state->tuples - 1;
				readptr->current = state->memtupcount - 1;
			}
		}
		return;
	}

	/*
	 * Nope; time to switch to tape-based operation.  Check temp_file_limit
	 * for the whole dump and the tuple first, so that exceeding it refuses
	 * only the tuple and leaves the store in memory, with no file.  The count
	 * includes bytes that would stay in buffers.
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

	/* Then the file; a failure there leaves the store as it was */
	state->put = put_undo;
	if (state->myfile == NULL)
	{
		state->puttuple = tuple;
		create_tempfile(state);
		state->puttuple = NULL;
	}

	forget_held_blocks(state);

	/*
	 * Update the maximum space used before dumping the tuples.  It's possible
	 * that more space will be used by the tuples in memory than the space
	 * that will be used on disk.
	 */
	tuplestore_updatemax(state);

	/*
	 * A dump that fails part way leaves the tuple for the next put to free,
	 * as undo_failed_put() then finishes the dump without it.  A get then
	 * finishes it too, through get_writefile().
	 */
	state->puttuple = tuple;
	begin_idxfile(state);
	state->status = TSS_WRITEFILE;
	set_access(state);
	dumptuples(state);
	state->puttuple = NULL;
	set_access(state);

	/* Now write the tuple as in the file state */
	put_writefile(state, tuple);
}

/*
 * put_writefile - write a tuple at the end of the file
 */
static void
put_writefile(Tuplestorestate *state, void *tuple)
{
	TSReadPointer *readptr;
	int			i;
	int64		start;

	/* The put functions undid any failed put before this one */
	Assert(!PUT_FAILED(state));

	/*
	 * Write the tuple first, and change nothing else until it is all written,
	 * so that a failed write can be undone by truncating the file back to
	 * where it started.
	 */
	state->put = put_undo;
	start = BufFileTellPos(state->myfile);
	state->putstart = start;
	state->puttuple = tuple;
	WRITETUP(state, tuple);
	state->puttuple = NULL;

	if (state->idxfile)
		append_tuple_end(state, state->tuples, BufFileTellPos(state->myfile));

	/* Update read pointers as needed; see API spec above */
	readptr = state->readptrs;
	for (i = 0; i < state->readptrcount; readptr++, i++)
	{
		if (readptr->eof_reached && !readptr->unused &&
			i != state->activeptr)
		{
			readptr->eof_reached = false;
			readptr->row = state->tuples;
			readptr->pos = start;
			hold_block(state, i, BufFilePosBlock(start));
		}
	}

	state->tuples++;
	state->putstart = -1;
	state->put = put_writefile;
}

/*
 * put_readfile - switch from reading to writing, then write a tuple
 */
static void
put_readfile(Tuplestorestate *state, void *tuple)
{
	if (!state->readptrs[state->activeptr].eof_reached)
		state->readptrs[state->activeptr].pos = BufFileTellPos(state->myfile);
	rest_position(state, state->activeptr);
	if (BufFileSeekPos(state->myfile, BufFileSize(state->myfile),
					   SEEK_SET) != 0)
		ereport(ERROR,
				(errcode_for_file_access(),
				 errmsg("could not seek in tuplestore temporary file")));
	start_moving(state, -1);
	state->status = TSS_WRITEFILE;
	set_access(state);
	put_writefile(state, tuple);
}

/*
 * put_undo - mark a put that may have failed
 *
 * The put entry points undo a failed put before forming the tuple, so this is
 * not expected to run; it undoes and puts all the same.
 */
static void
put_undo(Tuplestorestate *state, void *tuple)
{
	undo_failed_put(state);
	state->put(state, tuple);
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
static inline void *
tuplestore_gettuple(Tuplestorestate *state, bool forward,
					bool *should_free)
{
	Assert(forward ||
		   (state->readptrs[state->activeptr].eflags & EXEC_FLAG_BACKWARD));
	check_read_pointer_rows(state);

	return state->get(state, forward, should_free);
}

/*
 * get_inmem - get a tuple from the array
 */
static void *
get_inmem(Tuplestorestate *state, bool forward, bool *should_free)
{
	TSReadPointer *readptr = &state->readptrs[state->activeptr];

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

	/*
	 * if all tuples are fetched already then we return last tuple, else tuple
	 * before last returned.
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
		readptr->row--;			/* last returned tuple */
		readptr->current--;
	}
	if (readptr->current <= state->memtupdeleted)
	{
		Assert(state->rowstrimmed == 0);
		return NULL;
	}
	return state->memtuples[readptr->current - 1];
}

/*
 * get_writefile - switch from writing to reading, then get a tuple
 */
static void *
get_writefile(Tuplestorestate *state, bool forward, bool *should_free)
{
	/* Skip state change if we'll just return NULL */
	if (forward && state->readptrs[state->activeptr].eof_reached)
		return NULL;
	switch_to_readfile(state);
	return state->get(state, forward, should_free);
}

/*
 * get_readfile - get the next tuple from a file without an index
 *
 * Such a store cannot be read backward; a length word precedes each tuple.
 */
static void *
get_readfile(Tuplestorestate *state, bool forward, bool *should_free)
{
	TSReadPointer *readptr = &state->readptrs[state->activeptr];
	unsigned int tuplen;
	void	   *tup;

	Assert(forward);
	*should_free = true;

	/*
	 * Stay at EOF until the tuple is read, so that a read failing part way
	 * leaves no position for a later read to trust.
	 */
	if (readptr->eof_reached)
		return NULL;
	readptr->eof_reached = true;
	if (readptr->row >= state->tuples)
		return NULL;
	BufFileReadExact(state->myfile, &tuplen, sizeof(tuplen));
	tup = READTUP(state, tuplen);
	readptr->eof_reached = false;
	readptr->row++;
	return tup;
}

/*
 * get_readfile_index - get a tuple from a file with an index
 */
static void *
get_readfile_index(Tuplestorestate *state, bool forward, bool *should_free)
{
	TSReadPointer *readptr = &state->readptrs[state->activeptr];
	void	   *tup;
	int64		newrow;
	int64		ext[2];

	*should_free = true;
	if (forward)
	{
		/* As in get_readfile(), but the length comes from the index */
		if (readptr->eof_reached)
			return NULL;
		readptr->eof_reached = true;
		if (readptr->row >= state->tuples)
			return NULL;
		tup = READTUP(state, (unsigned int)
					  (lookup_tuple_pos(state, readptr->row + 1) -
					   BufFileTellPos(state->myfile)));
		readptr->eof_reached = false;
		readptr->row++;
		return tup;
	}

	/*
	 * Backward.
	 *
	 * if all tuples are fetched already then we return last tuple, else tuple
	 * before last returned, stepping back over that one.  The position stays
	 * at the start of row readptr->row, just after the tuple returned.  Stay
	 * at EOF until the tuple is read, as a forward read does.
	 */
	if (readptr->eof_reached)
		newrow = state->tuples;
	else if (readptr->row > state->idxbase)
		newrow = readptr->row - 1;
	else
		newrow = readptr->row;

	if (newrow <= state->idxbase)
	{
		Assert(state->rowstrimmed == 0);
		seek_data(state, lookup_tuple_pos(state, state->rowstrimmed));
		readptr->eof_reached = false;
		readptr->row = state->rowstrimmed;
		return NULL;
	}
	readptr->eof_reached = true;

	/* Both ends of the tuple in one read of the index */
	if (BufFileSeekPos(state->idxfile,
					   (newrow - 1 - state->idxbase) * (int64) sizeof(int64),
					   SEEK_SET) != 0)
		ereport(ERROR,
				(errcode_for_file_access(),
				 errmsg("could not seek in tuplestore index file")));
	BufFileReadExact(state->idxfile, ext, sizeof(ext));

	/*
	 * Touch the tuple's last block first.  The row after it was just read
	 * from there, and as the most recently used buffer it then outlives the
	 * blocks this read takes buffers for.
	 */
	if ((ext[1] - 1) / BLCKSZ != ext[0] / BLCKSZ)
	{
		char		byte;

		seek_data(state, ext[1] - 1);
		BufFileReadExact(state->myfile, &byte, 1);
	}
	seek_data(state, ext[0]);
	tup = READTUP(state, (unsigned int) (ext[1] - ext[0]));
	readptr->eof_reached = false;
	readptr->row = newrow;
	return tup;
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
			if (state->idxfile == NULL)
				return seek_forward(state, row);

			/* Every row's position, and the end's, is in the index */
			if (row > state->tuples)
			{
				seek_data(state, lookup_tuple_pos(state, state->tuples));
				readptr->row = state->tuples;
				readptr->eof_reached = true;
				return true;
			}
			seek_data(state, lookup_tuple_pos(state, row));
			readptr->eof_reached = false;
			readptr->row = row;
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
 * "current" to file position format.  But eof_reached pointers don't
 * need to change state.  We also write the index entry of every row, if
 * there is an index file.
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
		int64		pos = BufFileTellPos(state->myfile);
		TSReadPointer *readptr = state->readptrs;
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
					readptr->pos = pos;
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

		/* Note where the row starts, so that a failed write can be undone */
		state->putstart = pos;
		WRITETUP(state, state->memtuples[i]);
		state->putstart = -1;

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

		if (state->idxfile)
			append_tuple_end(state, base + i, BufFileTellPos(state->myfile));
	}
	/* Now we can reset memtupdeleted along with memtupcount */
	state->memtupdeleted = 0;
	state->memtupcount = 0;

	/* File states need no memtuples */
	FREEMEM(state, GetMemoryChunkSpace(state->memtuples));
	pfree(state->memtuples);
	state->memtuples = NULL;
	state->memtupsize = 0;
}

/*
 * begin_idxfile - create the index file at the spill, with the position of
 * the first row
 *
 * Like the data file, it has BufFile's own buffers and stepping stones if
 * the data file has them, and each position at rest holds the block of its
 * row's entry; see hold_block().
 */
static void
begin_idxfile(Tuplestorestate *state)
{
	ResourceOwner oldowner = CurrentResourceOwner;
	MemoryContext oldcxt;
	int64		first = BufFileTellPos(state->myfile);

	Assert(state->idxfile == NULL);
	state->idxbase = state->rowstrimmed;
	state->idxentries = 0;
	/* Without backward reads, the length words in the data file suffice */
	if (!(state->eflags & EXEC_FLAG_BACKWARD))
		return;
	CurrentResourceOwner = state->resowner;
	oldcxt = MemoryContextSwitchTo(state->context->parent);
	state->idxfile = BufFileCreateTemp(state->interXact);
	if (state->use_stones)
		BufFileUseSteppingStones(state->idxfile);
	MemoryContextSwitchTo(oldcxt);
	CurrentResourceOwner = oldowner;

	BufFileWrite(state->idxfile, &first, sizeof(first));
	state->idxentries = 1;
}

/*
 * end_idxfile - close the index file
 */
static void
end_idxfile(Tuplestorestate *state)
{
	if (state->idxfile)
		BufFileClose(state->idxfile);
	state->idxfile = NULL;
}

/*
 * append_tuple_end - record that row 'row' ends, and the next one starts, at
 * data file position 'end'
 */
static void
append_tuple_end(Tuplestorestate *state, int64 row, int64 end)
{
	if (BufFileSeekPos(state->idxfile,
					   (row + 1 - state->idxbase) * (int64) sizeof(int64),
					   SEEK_SET) != 0)
		ereport(ERROR,
				(errcode_for_file_access(),
				 errmsg("could not seek in tuplestore index file")));
	BufFileWrite(state->idxfile, &end, sizeof(end));
	state->idxentries = row + 2 - state->idxbase;
}

/*
 * lookup_tuple_pos - data file position of row 'row', or of the end of the
 * file for state->tuples
 */
static int64
lookup_tuple_pos(Tuplestorestate *state, int64 row)
{
	int64		pos;

	Assert(row >= state->idxbase && row <= state->tuples);
	if (BufFileSeekPos(state->idxfile,
					   (row - state->idxbase) * (int64) sizeof(int64),
					   SEEK_SET) != 0)
		ereport(ERROR,
				(errcode_for_file_access(),
				 errmsg("could not seek in tuplestore index file")));
	BufFileReadExact(state->idxfile, &pos, sizeof(pos));
	return pos;
}

/*
 * seek_forward - tuplestore_seek() of a store without an index file, which
 * steps over the rows in between by their length words
 *
 * Like a read, it stays at EOF until it completes.
 */
static bool
seek_forward(Tuplestorestate *state, int64 row)
{
	TSReadPointer *readptr = &state->readptrs[state->activeptr];
	int64		currow = readptr->row;

	Assert(!readptr->eof_reached && row > currow);
	readptr->eof_reached = true;
	while (currow < Min(row, state->tuples))
	{
		unsigned int tuplen;

		BufFileReadExact(state->myfile, &tuplen, sizeof(tuplen));
		if (BufFileSeekPos(state->myfile, tuplen, SEEK_CUR) != 0)
			ereport(ERROR,
					(errcode_for_file_access(),
					 errmsg("could not seek in tuplestore temporary file")));
		currow++;
		readptr->row = currow;
		CHECK_FOR_INTERRUPTS();
	}
	if (row <= state->tuples)
		readptr->eof_reached = false;
	return true;
}

/*
 * seek_data - move the data file's position
 */
static void
seek_data(Tuplestorestate *state, int64 pos)
{
	if (BufFileSeekPos(state->myfile, pos, SEEK_SET) != 0)
		ereport(ERROR,
				(errcode_for_file_access(),
				 errmsg("could not seek in tuplestore temporary file")));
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
 * Seek to the active read pointer's position, unless that is the end.
 */
static void
switch_to_readfile(Tuplestorestate *state)
{
	TSReadPointer *readptr = &state->readptrs[state->activeptr];

	Assert(state->status == TSS_WRITEFILE);
	if (unlikely(PUT_FAILED(state)))
		undo_failed_put(state);
	rest_position(state, -1);
	if (!readptr->eof_reached)
		if (BufFileSeekPos(state->myfile, readptr->pos, SEEK_SET) != 0)
			ereport(ERROR,
					(errcode_for_file_access(),
					 errmsg("could not seek in tuplestore temporary file")));
	start_moving(state, state->activeptr);
	state->status = TSS_READFILE;
	set_access(state);
}

/*
 * undo_failed_put - leave the store as it was before a put that failed
 *
 * The failed put's tuple was never added to the store, so it is freed here.
 * A failed write is undone by truncating the file back to putstart, as the
 * put changed nothing else (see put_writefile()).  A dump that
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
	{
		/* Nothing was dumped, but the index file may have been created */
		end_idxfile(state);
		set_access(state);
		return;
	}
	if (state->putstart >= 0)
	{
		/* This also moves the file's position back to there */
		BufFileTruncatePos(state->myfile, state->putstart);
		Assert(BufFileTellPos(state->myfile) == state->putstart);
		state->putstart = -1;
	}

	/* A row written in full may still lack its entry, which ends it */
	{
		int64		nextrow = state->tuples - state->memtupcount +
			state->memtupdeleted;

		if (state->idxfile &&
			state->idxentries < nextrow - state->idxbase + 1)
			append_tuple_end(state, nextrow - 1,
							 BufFileTellPos(state->myfile));
	}
	if (state->memtuples != NULL)
		dumptuples(state);
	set_access(state);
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
			/* Finish a failed dump first, as it sets pos from current */
			if (unlikely(PUT_FAILED(state)))
				undo_failed_put(state);
			readptr->eof_reached = false;
			readptr->row = 0;
			readptr->pos = 0;
			hold_block(state, state->activeptr, 0);
			break;
		case TSS_READFILE:
			/* Stay at EOF until the seek completes, as a read does */
			readptr->eof_reached = true;
			if (BufFileSeekPos(state->myfile, 0, SEEK_SET) != 0)
				ereport(ERROR,
						(errcode_for_file_access(),
						 errmsg("could not seek in tuplestore temporary file")));
			readptr->eof_reached = false;
			readptr->row = 0;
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
	int64		diheld;

	Assert(srcptr >= 0 && srcptr < state->readptrcount);
	Assert(destptr >= 0 && destptr < state->readptrcount);
	if (unlikely(sptr->unused || dptr->unused))
		elog(ERROR, "cannot use freed tuplestore read pointer %d",
			 sptr->unused ? srcptr : destptr);

	/* Assigning to self is a no-op */
	if (srcptr == destptr)
		return;

	check_read_pointer_rows(state);

	/* Keep dptr's own holds, which hold_block() below must release */
	dheld = dptr->heldblk;
	diheld = dptr->idxheldblk;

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
	dptr->idxheldblk = diheld;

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
				/* Stay at EOF until the seek completes, as a read does */
				bool		eof = dptr->eof_reached;

				dptr->eof_reached = true;
				if (BufFileSeekPos(state->myfile,
								   eof ? BufFileSize(state->myfile) : dptr->pos,
								   SEEK_SET) != 0)
					ereport(ERROR,
							(errcode_for_file_access(),
							 errmsg("could not seek in tuplestore temporary file")));
				dptr->eof_reached = eof;
			}
			else if (srcptr == state->activeptr)
			{
				if (!dptr->eof_reached)
					dptr->pos = BufFileTellPos(state->myfile);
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

	int			inuse = 0;

	if (state->status == TSS_INMEM)
		Assert(base == state->rowstrimmed - state->memtupdeleted);

	for (int i = 0; i < state->readptrcount; i++)
	{
		if (!state->readptrs[i].unused)
			inuse++;
	}
	Assert(inuse == state->readptrsinuse);

	for (int i = 0; i < state->readptrcount; i++)
	{
		TSReadPointer *readptr = &state->readptrs[i];

		Assert(readptr->eof_reached || !readptr->unused);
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
							  BufFileSize(state->myfile) +
							  (state->idxfile ? BufFileSize(state->idxfile) : 0));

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
 * Holds on the blocks of the read and write positions
 */

/*
 * forget_held_blocks - clear the holds of the positions
 *
 * The holds went away with the old file, or a new one has none yet.
 */
static void
forget_held_blocks(Tuplestorestate *state)
{
	for (int i = 0; i < state->readptrcount; i++)
	{
		state->readptrs[i].heldblk = -1;
		state->readptrs[i].idxheldblk = -1;
	}
	state->writeblk = -1;
	state->idxwriteblk = -1;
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

	Assert(ptr < 0 || blk < 0 || !state->readptrs[ptr].unused);

	/* The index block of the position's row goes along with its data block */
	if (state->idxfile)
	{
		int64	   *iheld = ptr >= 0 ? &state->readptrs[ptr].idxheldblk :
			&state->idxwriteblk;
		int64		iblk = -1;

		if (blk >= 0)
			iblk = ((ptr >= 0 ? state->readptrs[ptr].row : state->tuples) -
					state->idxbase) * (int64) sizeof(int64) / BLCKSZ;
		if (*iheld != iblk)
		{
			if (*iheld >= 0)
				BufFileUnholdBlock(state->idxfile, *iheld);
			*iheld = iblk >= 0 && BufFileHoldBlock(state->idxfile, iblk) ?
				iblk : -1;
		}
	}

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

	if (state->idxfile)
	{
		int64	   *iheld = ptr >= 0 ? &state->readptrs[ptr].idxheldblk :
			&state->idxwriteblk;

		if (*iheld >= 0)
			BufFileUnholdBlock(state->idxfile, *iheld);
		BufFileStartWalk(state->idxfile, *iheld);
		*iheld = -1;
	}
}


/*
 * Routines specialized for HeapTuple case
 *
 * The stored form is actually a MinimalTuple, but for largely historical
 * reasons we allow COPYTUP to work from a HeapTuple.
 *
 * Only the tuple body is written; t_len is not stored, as the length comes
 * from the index file, or from the length word before the body, and
 * readtup_heap() sets it again.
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

	unsigned int tuplen = tuple->t_len - MINIMAL_TUPLE_DATA_OFFSET;

	/* The body; its length comes from the index, or a length word before */
	if (state->idxfile == NULL)
		BufFileWrite(state->myfile, &tuplen, sizeof(tuplen));
	BufFileWrite(state->myfile, (char *) tuple + MINIMAL_TUPLE_DATA_OFFSET,
				 tuplen);

	FREEMEM(state, GetMemoryChunkSpace(tuple));
	heap_free_minimal_tuple(tuple);
}

/*
 * tuple_file_size - bytes a tuple takes in the files: its body in the data
 * file and its entry in the index file, or its length word without one
 */
static int64
tuple_file_size(Tuplestorestate *state, void *tup)
{
	MinimalTuple tuple = (MinimalTuple) tup;

	return tuple->t_len - MINIMAL_TUPLE_DATA_OFFSET +
		((state->eflags & EXEC_FLAG_BACKWARD) ? sizeof(int64) :
		 sizeof(unsigned int));
}

/*
 * dump_file_size - bytes dumptuples() would write for the rows in memory,
 * and then a put of 'tuple' in the file state, the index's first entry
 * included
 */
static int64
dump_file_size(Tuplestorestate *state, void *tuple)
{
	int64		total = tuple_file_size(state, tuple) +
		((state->eflags & EXEC_FLAG_BACKWARD) ? sizeof(int64) : 0);

	Assert(state->writetup == writetup_heap);
	for (int i = state->memtupdeleted; i < state->memtupcount; i++)
		total += tuple_file_size(state, state->memtuples[i]);
	return total;
}

/*
 * readtup_heap - read a tuple body of 'len' bytes at the data file's position
 */
static void *
readtup_heap(Tuplestorestate *state, unsigned int len)
{
	unsigned int tuplen = len + MINIMAL_TUPLE_DATA_OFFSET;
	MinimalTuple tuple = (MinimalTuple) palloc(tuplen);

	tuple->t_len = tuplen;
	BufFileReadExact(state->myfile, (char *) tuple + MINIMAL_TUPLE_DATA_OFFSET,
					 len);
	return tuple;
}
