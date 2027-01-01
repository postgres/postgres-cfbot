/*--------------------------------------------------------------------------
 *
 * test_spill.c
 *		Stress tests and semantic checks for the code that spills to
 *		temporary files: BufFile and tuplestore.
 *
 * test_spill_buffile_stress() drives a BufFile with random operations and
 * checks every result against an in-memory model.
 *
 * test_spill_buffile_semantics() checks fixed BufFile cases and seeks in a
 * spilled tuplestore, and reports whether each holds.
 *
 * test_spill_tuplestore_stress() applies the same random calls to a
 * tuplestore that stays in memory and to one that spills, and checks that
 * every result agrees.
 *
 * test_spill_tuplestore_failed_put() checks that a tuplestore stays usable
 * after puts that fail on temp_file_limit.
 *
 * test_spill_tuplestore_buffers() checks fixed cases of the buffers a
 * spilled tuplestore's file keeps and writes, and reports whether each holds.
 *
 * Copyright (c) 2026, PostgreSQL Global Development Group
 *
 * IDENTIFICATION
 *		src/test/modules/test_spill/test_spill.c
 *
 *--------------------------------------------------------------------------
 */
#include "postgres.h"

#include <fcntl.h>

#include "access/tupdesc.h"
#include "access/xact.h"
#include "catalog/pg_type.h"
#include "common/pg_prng.h"
#include "executor/executor.h"
#include "executor/instrument.h"
#include "executor/tuptable.h"
#include "fmgr.h"
#include "funcapi.h"
#include "miscadmin.h"
#include "storage/buffile.h"
#include "storage/fileset.h"
#include "utils/builtins.h"
#include "utils/guc.h"
#include "utils/memutils.h"
#include "utils/resowner.h"
#include "utils/tuplestore.h"
#include "varatt.h"

PG_MODULE_MAGIC;

/* BufFile's segment size, MAX_PHYSICAL_FILESIZE in buffile.c */
#define SEGSIZE		((int64) 0x40000000)

/* Region exercised by the stress test */
#define WINDOW		((int64) 4 * 1024 * 1024)
#define MAXIO		((int64) 5 * BLCKSZ)

#define FSNAME		"stress"

/* Holds the stress test keeps at most */
#define MAXHOLDS	16

typedef struct BufFileSpillStress
{
	int			kind;			/* 0 temporary, 1 fileset */
	BufFile    *f;
	FileSet		fs;

	/* model: bytes below base follow pattern_byte(), the window is stored */
	int64		base;
	uint8	   *data;
	int64		size;
	int64		pos;
	bool		readonly;
	bool		fixedbufs;		/* keep the number of buffers it starts with */
	bool		use_stones;		/* walks keep to two buffers */
	int64		heldblks[MAXHOLDS]; /* blocks held, one entry per hold */
	int			nheldblks;

	pg_prng_state rng;
	int			opno;
	char		lastop[128];
	uint8	   *wbuf;
	uint8	   *rbuf;
} BufFileSpillStress;

/* Content depends on the position, so misplaced data shows */
static inline uint8
pattern_byte(uint32 seed, int64 p)
{
	return (uint8) (seed * 131 + p * 7 + (p >> 9) + (p >> 30) * 13);
}

static inline uint8
m_byte(BufFileSpillStress *s, int64 p)
{
	return p < s->base ? pattern_byte(0, p) : s->data[p - s->base];
}

static int64
rnd(BufFileSpillStress *s, int64 lo, int64 hi)
{
	if (hi <= lo)
		return lo;
	return lo + (int64) pg_prng_uint64_range(&s->rng, 0, hi - lo);
}

static int64
rnd_len(BufFileSpillStress *s, int64 maxlen)
{
	int64		l;

	switch (rnd(s, 0, 9))
	{
		case 0:
			l = rnd(s, 1, 16);
			break;
		case 1:
			l = BLCKSZ - 1;
			break;
		case 2:
			l = BLCKSZ;
			break;
		case 3:
			l = BLCKSZ + 1;
			break;
		case 4:
			l = 2 * BLCKSZ;
			break;
		case 5:
			l = rnd(s, 1, 300);
			break;
		case 6:
			l = rnd(s, 2 * BLCKSZ + 1, MAXIO);
			break;
		default:
			l = rnd(s, 0, MAXIO);
	}
	return Max(0, Min(l, maxlen));
}

/* A position in the window, often near a boundary or the current position */
static int64
rnd_pos(BufFileSpillStress *s)
{
	int64		hi = s->size;
	int64		p;

	switch (rnd(s, 0, 5))
	{
		case 0:
			/* One draw per statement, for the same sequence everywhere */
			p = (rnd(s, s->base, hi) / BLCKSZ) * BLCKSZ;
			p += rnd(s, -2, 2);
			break;
		case 1:
			p = SEGSIZE + rnd(s, -BLCKSZ, BLCKSZ);
			break;
		case 2:
			p = s->pos + rnd(s, -BLCKSZ, BLCKSZ);
			break;
		default:
			p = rnd(s, s->base, hi);
	}
	return Max(s->base, Min(p, hi));
}

/* Works for any struct with opno and lastop */
#define FAIL(s, ...) \
	ereport(ERROR, \
			(errmsg_internal("op %d (%s) failed", (s)->opno, (s)->lastop), \
			 errdetail_internal(__VA_ARGS__)))

static void
do_seek(BufFileSpillStress *s, int64 target)
{
	if (BufFileSeek(s->f, (int) (target / SEGSIZE), (pgoff_t) (target % SEGSIZE),
					SEEK_SET) != 0)
		FAIL(s, "seek to " INT64_FORMAT " failed", target);
	s->pos = target;
}

static void
write_len(BufFileSpillStress *s, int64 len)
{
	uint32		seed = (uint32) rnd(s, 1, 1000000);

	snprintf(s->lastop, sizeof(s->lastop), "write " INT64_FORMAT " at " INT64_FORMAT,
			 len, s->pos);
	for (int64 i = 0; i < len; i++)
		s->wbuf[i] = s->data[s->pos + i - s->base] = pattern_byte(seed, s->pos + i);
	BufFileWrite(s->f, s->wbuf, len);
	s->pos += len;
	/* writing nothing past the end does not extend the file */
	if (len > 0)
		s->size = Max(s->size, s->pos);
}

static void
op_write(BufFileSpillStress *s)
{
	write_len(s, rnd_len(s, s->base + WINDOW - s->pos));
}

static void
read_len(BufFileSpillStress *s, int64 len)
{
	int64		expect = Max(0, Min(len, s->size - s->pos));
	size_t		got;

	snprintf(s->lastop, sizeof(s->lastop), "read " INT64_FORMAT " at " INT64_FORMAT,
			 len, s->pos);
	got = BufFileRead(s->f, s->rbuf, len);
	if ((int64) got != expect)
		FAIL(s, "read returned %zu, expected " INT64_FORMAT, got, expect);
	for (int64 i = 0; i < expect; i++)
		if (s->rbuf[i] != m_byte(s, s->pos + i))
			FAIL(s, "byte at " INT64_FORMAT " is %d, expected %d",
				 s->pos + i, s->rbuf[i], m_byte(s, s->pos + i));
	s->pos += expect;
}

static void
op_read(BufFileSpillStress *s)
{
	read_len(s, rnd_len(s, MAXIO));
}

/* A run of reads or writes of more than a block, as the window allows */
static void
op_wide_run(BufFileSpillStress *s)
{
	bool		writing = !s->readonly && rnd(s, 0, 1) == 0;
	int			n = (int) rnd(s, 2, 8);

	for (int i = 0; i < n; i++)
	{
		int64		len = rnd(s, BLCKSZ + 1, MAXIO);

		if (writing)
			write_len(s, Min(len, s->base + WINDOW - s->pos));
		else
			read_len(s, len);
	}
}

/* Forget the holds on blocks that a truncation to 'size' drops */
static void
forget_holds_from(BufFileSpillStress *s, int64 size)
{
	int			n = 0;

	for (int i = 0; i < s->nheldblks; i++)
	{
		if (s->heldblks[i] * BLCKSZ < size)
			s->heldblks[n++] = s->heldblks[i];
	}
	s->nheldblks = n;
}

/*
 * Lower the number of buffers of a file, hold the current block, give up a
 * hold, or start a walk as a position that held a block or none does
 */
static void
op_buffers(BufFileSpillStress *s)
{
	int			n = (int) rnd(s, 1, 16);
	int			what = (int) rnd(s, s->fixedbufs ? 4 : 0, 7);
	int64		blk = BufFileTellBlock(s->f);
	int			k = s->nheldblks > 0 ? (int) rnd(s, 0, s->nheldblks - 1) : -1;

	if (what < 4)
	{
		snprintf(s->lastop, sizeof(s->lastop), "limit buffers %d", n);
		BufFileLimitBuffers(s->f, n);
	}
	else if (what < 6 && s->nheldblks < MAXHOLDS)
	{
		blk = rnd(s, 0, 1) == 0 ? blk : BufFileRestBlock(s->f);
		snprintf(s->lastop, sizeof(s->lastop), "hold block %d", (int) blk);
		if (BufFileHoldBlock(s->f, blk))
			s->heldblks[s->nheldblks++] = blk;
	}
	else if (k >= 0)
	{
		bool		walk = what == 7;

		blk = s->heldblks[k];
		s->heldblks[k] = s->heldblks[--s->nheldblks];
		snprintf(s->lastop, sizeof(s->lastop), "%s block %d",
				 walk ? "start walk from held" : "unhold", (int) blk);
		BufFileUnholdBlock(s->f, blk);
		if (walk)
			BufFileStartWalk(s->f, blk);
	}
	else
	{
		snprintf(s->lastop, sizeof(s->lastop), "start walk");
		BufFileStartWalk(s->f, -1);
	}
}

static void
op_tell(BufFileSpillStress *s)
{
	int			fileno;
	pgoff_t		offset;

	snprintf(s->lastop, sizeof(s->lastop), "tell at " INT64_FORMAT, s->pos);
	BufFileTell(s->f, &fileno, &offset);
	if ((int64) fileno * SEGSIZE + offset != s->pos)
		FAIL(s, "tell gave (%d, " INT64_FORMAT ")", fileno, (int64) offset);
}

/* The end of the segment the file ends in */
static int64
seek_limit(BufFileSpillStress *s)
{
	return s->size > 0 ? ((s->size - 1) / SEGSIZE + 1) * SEGSIZE : SEGSIZE;
}

static void
op_seek(BufFileSpillStress *s)
{
	int64		target = rnd_pos(s);
	int64		save;
	int			r;

	switch (rnd(s, 0, 5))
	{
		case 0:
			snprintf(s->lastop, sizeof(s->lastop), "seek cur to " INT64_FORMAT, target);
			r = BufFileSeek(s->f, 0, (pgoff_t) (target - s->pos), SEEK_CUR);
			break;
		case 1:
			target = s->size;
			snprintf(s->lastop, sizeof(s->lastop), "seek end " INT64_FORMAT, target);
			r = BufFileSeek(s->f, 0, 0, SEEK_END);
			break;
		case 2:
			target = (target / BLCKSZ) * BLCKSZ;
			if (target < s->base)
				return;
			snprintf(s->lastop, sizeof(s->lastop), "seek block to " INT64_FORMAT, target);
			r = BufFileSeekBlock(s->f, target / BLCKSZ);
			break;
		case 4:
			/* past the end so a write leaves a hole, at times block-aligned */
			target = s->size + rnd(s, 1, 3 * BLCKSZ);
			if (rnd(s, 0, 1))
				target = (target + BLCKSZ - 1) / BLCKSZ * BLCKSZ;
			target = Min(target, s->base + WINDOW);
			if (target <= s->size)
				return;
			snprintf(s->lastop, sizeof(s->lastop), "seek past end to " INT64_FORMAT,
					 target);
			do_seek(s, target);
			return;
		case 5:
			/* into the segment after the last one, where reads get nothing */
			save = s->pos;
			target = seek_limit(s) + rnd(s, 1, BLCKSZ);
			snprintf(s->lastop, sizeof(s->lastop), "seek far to " INT64_FORMAT,
					 target);
			do_seek(s, target);
			op_tell(s);
			snprintf(s->lastop, sizeof(s->lastop), "read far at " INT64_FORMAT,
					 target);
			if (BufFileRead(s->f, s->rbuf, 1) != 0)
				FAIL(s, "read past the end returned data");
			do_seek(s, save);
			return;
		default:
			snprintf(s->lastop, sizeof(s->lastop), "seek to " INT64_FORMAT, target);
			do_seek(s, target);
			return;
	}
	if (r != 0)
		FAIL(s, "seek failed");
	s->pos = target;
}

static void
op_verify(BufFileSpillStress *s)
{
	int64		save = s->pos;

	snprintf(s->lastop, sizeof(s->lastop), "verify");
	do_seek(s, s->base);
	while (s->pos < s->size)
		op_read(s);
	do_seek(s, save);
}

/* Truncate, or close and open again, a fileset file */
static void
op_fileset(BufFileSpillStress *s)
{
	if (!s->readonly && rnd(s, 0, 2) == 0)
	{
		int64		target = rnd_pos(s);

		snprintf(s->lastop, sizeof(s->lastop), "truncate to " INT64_FORMAT, target);
		BufFileTruncateFileSet(s->f, (int) (target / SEGSIZE),
							   (pgoff_t) (target % SEGSIZE));
		forget_holds_from(s, target);
		/* what was cut off reads as a hole if the file grows again */
		memset(s->data + (target - s->base), 0, s->size - target);
		s->size = target;
		s->pos = Min(s->pos, target);
	}
	else
	{
		bool		rdonly = rnd(s, 0, 3) == 0;
		int64		save = s->pos;

		snprintf(s->lastop, sizeof(s->lastop), "reopen %s",
				 rdonly ? "read-only" : "read-write");
		BufFileClose(s->f);
		s->f = BufFileOpenFileSet(&s->fs, FSNAME, rdonly ? O_RDONLY : O_RDWR,
								  false);
		s->nheldblks = 0;
		if (s->use_stones)
			BufFileUseSteppingStones(s->f);
		s->readonly = rdonly;
		do_seek(s, save);
	}
}

/* Cut a temporary file back, as undoing a failed write does */
static void
op_truncate_temp(BufFileSpillStress *s)
{
	int64		target = rnd_pos(s);

	snprintf(s->lastop, sizeof(s->lastop), "truncate temporary to " INT64_FORMAT,
			 target);
	BufFileTruncatePos(s->f, target);
	forget_holds_from(s, target);
	memset(s->data + (target - s->base), 0, s->size - target);
	s->size = target;
	s->pos = Min(s->pos, target);
}

/* Export a fileset file, which makes it read-only */
static void
op_export(BufFileSpillStress *s)
{
	if (s->kind != 1 || s->readonly)
		return;
	snprintf(s->lastop, sizeof(s->lastop), "export");
	BufFileExportFileSet(s->f);
	s->readonly = true;
}

static void
stress_one(BufFileSpillStress *s, int nops)
{
	for (s->opno = 1; s->opno <= nops; s->opno++)
	{
		int64		c = rnd(s, 0, 999);

		CHECK_FOR_INTERRUPTS();
		if (c < 320)
		{
			if (s->readonly)
				op_read(s);
			else
				op_write(s);
		}
		else if (c < 560)
			op_read(s);
		else if (c < 720)
			op_seek(s);
		else if (c < 780)
			op_tell(s);
		else if (c < 900)
			op_verify(s);
		else if (c < 960)
		{
			if (s->kind == 1)
				op_fileset(s);
			else if (rnd(s, 0, 2) == 0)
				op_truncate_temp(s);
		}
		else if (c < 963)
			op_export(s);
		else if (c < 983)
			op_wide_run(s);
		else
			op_buffers(s);
	}
	op_verify(s);
}

/*
 * test_spill_buffile_stress(seed, nops, kind, boundary)
 *
 * Runs nops random operations on a temporary file (kind 0) or a fileset file
 * (kind 1).  Without boundary they stay in the first WINDOW bytes; with it
 * the file first gets nearly a full segment and they stay around the end of
 * that segment.  Odd seeds never lower the number of buffers of the file, and
 * every other pair of seeds walks on stones.
 * Returns 'ok', or raises an error naming the failing step.
 */
PG_FUNCTION_INFO_V1(test_spill_buffile_stress);
Datum
test_spill_buffile_stress(PG_FUNCTION_ARGS)
{
	int64		seed = PG_GETARG_INT64(0);
	int32		nops = PG_GETARG_INT32(1);
	int32		kind = PG_GETARG_INT32(2);
	bool		boundary = PG_GETARG_BOOL(3);
	BufFileSpillStress s;

	memset(&s, 0, sizeof(s));
	s.kind = kind;
	pg_prng_seed(&s.rng, (uint64) seed);
	s.fixedbufs = (seed % 2) != 0;
	/* Start just before the first segment ends, so the file crosses it */
	s.base = boundary ? SEGSIZE - 16 * BLCKSZ : 0;
	s.data = palloc0(WINDOW);
	s.wbuf = palloc(MAXIO);
	s.rbuf = palloc(MAXIO);

	if (kind == 1)
	{
		FileSetInit(&s.fs);
		s.f = BufFileCreateFileSet(&s.fs, FSNAME);
	}
	else
		s.f = BufFileCreateTemp(false);

	/* Every other pair of seeds walks on stones */
	s.use_stones = (seed / 2) % 2 != 0;
	if (s.use_stones)
		BufFileUseSteppingStones(s.f);

	/* A fileset's files outlive an error, so delete them on one too */
	PG_TRY();
	{
		/* Fill below the window sequentially */
		if (s.base > 0)
		{
			uint8	   *chunk = palloc(1024 * 1024);

			for (int64 p = 0; p < s.base; p += 1024 * 1024)
			{
				int64		n = Min(1024 * 1024, s.base - p);

				for (int64 i = 0; i < n; i++)
					chunk[i] = pattern_byte(0, p + i);
				BufFileWrite(s.f, chunk, n);
				CHECK_FOR_INTERRUPTS();
			}
			pfree(chunk);
			s.size = s.pos = s.base;
		}

		stress_one(&s, nops);

		BufFileClose(s.f);
	}
	PG_FINALLY();
	{
		if (kind == 1)
			FileSetDeleteAll(&s.fs);
	}
	PG_END_TRY();
	PG_RETURN_TEXT_P(cstring_to_text("ok"));
}

/*
 * Semantic checks.  Each one sets up its own file and reports true or false.
 */

/* Whether writing one byte raises an error, run in a subtransaction */
static bool
write_errors(BufFile *f)
{
	MemoryContext oldcxt = CurrentMemoryContext;
	ResourceOwner oldowner = CurrentResourceOwner;
	bool		errored = false;
	char		c = 'x';

	BeginInternalSubTransaction(NULL);
	MemoryContextSwitchTo(oldcxt);
	PG_TRY();
	{
		BufFileWrite(f, &c, 1);
		BufFileSeek(f, 0, 0, SEEK_SET);
		ReleaseCurrentSubTransaction();
	}
	PG_CATCH();
	{
		MemoryContextSwitchTo(oldcxt);
		FlushErrorState();
		RollbackAndReleaseCurrentSubTransaction();
		errored = true;
	}
	PG_END_TRY();
	MemoryContextSwitchTo(oldcxt);
	CurrentResourceOwner = oldowner;
	return errored;
}

static bool
all_zero(const char *buf, size_t n)
{
	for (size_t i = 0; i < n; i++)
		if (buf[i] != 0)
			return false;
	return true;
}

/* A write past the end, in the same segment, leaves a hole of zeros */
static bool
check_hole_in_segment(void)
{
	BufFile    *f = BufFileCreateTemp(false);
	char		buf[100];
	bool		ok;

	BufFileWrite(f, "0123456789", 10);
	BufFileSeek(f, 0, 100, SEEK_SET);
	BufFileWrite(f, "x", 1);
	BufFileSeek(f, 0, 10, SEEK_SET);
	ok = BufFileRead(f, buf, 90) == 90 && all_zero(buf, 90);
	BufFileClose(f);
	return ok;
}

/* A write starting in the next segment leaves a hole that reads as zeros */
static bool
check_hole_across_segments(void)
{
	BufFile    *f = BufFileCreateTemp(false);
	char		buf[100];
	bool		ok;

	BufFileWrite(f, "0123456789", 10);
	BufFileSeek(f, 1, 0, SEEK_SET);
	BufFileWrite(f, "x", 1);
	BufFileSeek(f, 0, 10, SEEK_SET);
	ok = BufFileRead(f, buf, 100) == 100 && all_zero(buf, 100);
	BufFileClose(f);
	return ok;
}

/* The end of a full segment is reported as the start of the next */
static bool
check_tell_at_segment_end(void)
{
	BufFile    *f = BufFileCreateTemp(false);
	int			fileno;
	pgoff_t		offset;

	BufFileSeek(f, 0, (pgoff_t) (SEGSIZE - 1), SEEK_SET);
	BufFileWrite(f, "x", 1);
	BufFileTell(f, &fileno, &offset);
	BufFileClose(f);
	return fileno == 1 && offset == 0;
}

/* The size of a fileset file counts what is not written out yet */
static bool
check_size_counts_buffer(void)
{
	FileSet		fs;
	BufFile    *f;
	bool		ok;

	FileSetInit(&fs);
	f = BufFileCreateFileSet(&fs, "size");
	BufFileWrite(f, "0123456789", 10);
	ok = BufFileSize(f) == 10;
	BufFileClose(f);
	FileSetDeleteAll(&fs);
	return ok;
}

/* Seeking to the end counts what is not written out yet */
static bool
check_seek_end_counts_buffer(void)
{
	BufFile    *f = BufFileCreateTemp(false);
	int			fileno;
	pgoff_t		offset;

	BufFileWrite(f, "0123456789", 10);
	BufFileSeek(f, 0, 0, SEEK_SET);
	BufFileSeek(f, 0, 0, SEEK_END);
	BufFileTell(f, &fileno, &offset);
	BufFileClose(f);
	return fileno == 0 && offset == 10;
}

/* Bytes in use in a memory context and its children */
static int64
context_used(MemoryContext cxt)
{
	MemoryContextCounters c;

	MemoryContextMemConsumed(cxt, &c);
	return (int64) (c.totalspace - c.freespace);
}

/* A temporary file made with temp_file_extra_buffers set to 'extra' */
static BufFile *
temp_file_with_extra(int extra)
{
	int			nestlevel = NewGUCNestLevel();
	char		val[12];
	BufFile    *f;

	snprintf(val, sizeof(val), "%d", extra);
	(void) set_config_option("temp_file_extra_buffers", val, PGC_USERSET,
							 PGC_S_SESSION, GUC_ACTION_SAVE, true, 0, false);
	f = BufFileCreateTemp(false);
	AtEOXact_GUC(true, nestlevel);
	return f;
}

/* Buffers allocated in 'cxt' since it used 'base' bytes */
static int
pool_buffers(MemoryContext cxt, int64 base)
{
	return (int) ((context_used(cxt) - base) / BLCKSZ);
}

/* Read 100 bytes at the start of block 'blk'; returns the blocks read */
static int64
read_in_block(BufFile *f, int blk)
{
	char		buf[100];
	int64		before = pgBufferUsage.temp_blks_read;

	BufFileSeekBlock(f, blk);
	BufFileReadExact(f, buf, sizeof(buf));
	return pgBufferUsage.temp_blks_read - before;
}

/*
 * Whether records that span several blocks, written and then read one after
 * another, need no buffer memory beyond what the first two took, which is the
 * two buffers of the default settings
 */
static void
check_wide_memory(bool *write_kept, bool *read_kept)
{
	MemoryContext cxt = AllocSetContextCreate(CurrentMemoryContext,
											  "test_spill wide",
											  ALLOCSET_DEFAULT_SIZES);
	MemoryContext oldcxt = MemoryContextSwitchTo(cxt);
	char	   *rec = palloc0(20000);
	BufFile    *f;
	int64		base;

	f = temp_file_with_extra(1);
	BufFileWrite(f, rec, 20000);
	BufFileWrite(f, rec, 20000);
	base = context_used(cxt);
	for (int i = 0; i < 40; i++)
		BufFileWrite(f, rec, 20000);
	*write_kept = context_used(cxt) - base < BLCKSZ;

	BufFileSeek(f, 0, 0, SEEK_SET);
	BufFileReadExact(f, rec, 20000);
	BufFileReadExact(f, rec, 20000);
	base = context_used(cxt);
	for (int i = 0; i < 40; i++)
		BufFileReadExact(f, rec, 20000);
	*read_kept = context_used(cxt) - base < BLCKSZ;

	BufFileClose(f);
	MemoryContextSwitchTo(oldcxt);
	MemoryContextDelete(cxt);
}

/*
 * A seek to a negative position or past the farthest one fails, moving
 * nothing.
 */
static bool
check_seek_rejects(void)
{
	BufFile    *f = BufFileCreateTemp(false);
	int			fileno;
	pgoff_t		offset;
	bool		ok;

	BufFileWrite(f, "0123456789", 10);
	BufFileSeek(f, 0, 5, SEEK_SET);
	ok = BufFileSeek(f, 0, -6, SEEK_CUR) == EOF &&
		BufFileSeek(f, -1, 0, SEEK_SET) == EOF &&
		BufFileSeek(f, INT_MAX, 1, SEEK_SET) == EOF;
	BufFileTell(f, &fileno, &offset);
	BufFileClose(f);
	return ok && fileno == 0 && offset == 5;
}

/*
 * A write two segments past the end creates the segments before it.  Opened
 * again read-only, the file reads as zeros between its first ten bytes and
 * the write, and has its full size.
 */
static bool
check_far_write(void)
{
	FileSet		fs;
	BufFile    *f;
	char		buf[100];
	bool		ok;

	FileSetInit(&fs);
	f = BufFileCreateFileSet(&fs, "far");
	BufFileWrite(f, "0123456789", 10);
	ok = BufFileSeek(f, 2, BLCKSZ, SEEK_SET) == 0;
	BufFileWrite(f, "y", 1);
	BufFileClose(f);
	f = BufFileOpenFileSet(&fs, "far", O_RDONLY, false);
	BufFileSeek(f, 0, 10, SEEK_SET);
	ok = ok && BufFileRead(f, buf, 100) == 100 && all_zero(buf, 100);
	BufFileSeek(f, 1, SEGSIZE - 50, SEEK_SET);
	ok = ok && BufFileRead(f, buf, 100) == 100 && all_zero(buf, 100);
	BufFileSeek(f, 2, BLCKSZ - 1, SEEK_SET);
	ok = ok && BufFileRead(f, buf, 100) == 2 && buf[0] == 0 && buf[1] == 'y';
	ok = ok && BufFileSize(f) == 2 * SEGSIZE + BLCKSZ + 1;
	BufFileClose(f);
	FileSetDeleteAll(&fs);
	return ok;
}

/*
 * After appending, the hole before the appended part reads as zeros and
 * the target is read-only.
 */
static void
check_append(bool *hole_zero, bool *read_only)
{
	FileSet		fs;
	BufFile    *t;
	BufFile    *src;
	char		buf[10];

	FileSetInit(&fs);
	t = BufFileCreateFileSet(&fs, "target");
	BufFileWrite(t, "0123456789", 10);
	src = BufFileCreateFileSet(&fs, "source");
	BufFileWrite(src, "abcdefghij", 10);
	BufFileClose(src);
	src = BufFileOpenFileSet(&fs, "source", O_RDONLY, false);
	BufFileAppend(t, src);
	BufFileSeek(t, 0, 10, SEEK_SET);
	*hole_zero = BufFileRead(t, buf, 10) == 10 && all_zero(buf, 10);
	*read_only = write_errors(t);
	BufFileClose(t);
	FileSetDeleteAll(&fs);
}

/*
 * Appending to a target opened read-only, as a sort's leader does, gives the
 * size and data of both, with the target's short segment reading as zeros
 */
static bool
check_append_read_only(void)
{
	FileSet		fs;
	BufFile    *t;
	BufFile    *src;
	char		buf[10];
	bool		ok;

	FileSetInit(&fs);
	t = BufFileCreateFileSet(&fs, "target");
	BufFileWrite(t, "0123456789", 10);
	BufFileClose(t);
	src = BufFileCreateFileSet(&fs, "source");
	BufFileWrite(src, "abcdefghij", 10);
	BufFileClose(src);
	t = BufFileOpenFileSet(&fs, "target", O_RDONLY, false);
	src = BufFileOpenFileSet(&fs, "source", O_RDONLY, false);
	ok = BufFileAppend(t, src) == SEGSIZE / BLCKSZ;
	ok = ok && BufFileSize(t) == SEGSIZE + 10;
	BufFileSeek(t, 1, 0, SEEK_SET);
	ok = ok && BufFileRead(t, buf, 10) == 10 && memcmp(buf, "abcdefghij", 10) == 0;
	BufFileSeek(t, 0, 10, SEEK_SET);
	ok = ok && BufFileRead(t, buf, 10) == 10 && all_zero(buf, 10);
	BufFileSeek(t, 0, 0, SEEK_SET);
	ok = ok && BufFileRead(t, buf, 10) == 10 && memcmp(buf, "0123456789", 10) == 0;
	BufFileClose(t);
	FileSetDeleteAll(&fs);
	return ok;
}

/* Write at a position, then read elsewhere, so that it is written out */
static void
write_out(BufFile *f, int fileno, pgoff_t offset, const char *data, size_t n)
{
	char		c;

	BufFileSeek(f, fileno, offset, SEEK_SET);
	BufFileWrite(f, data, n);
	BufFileSeek(f, 0, 0, SEEK_SET);
	BufFileReadExact(f, &c, 1);
}

/*
 * Truncating a temporary file from its second segment back into its first
 * keeps the data before the truncation point.  Data past that point does not
 * come back when the second segment is written again.
 */
static bool
check_truncate_temp_across_segments(void)
{
	BufFile    *f = BufFileCreateTemp(false);
	char		buf[10];
	int			fileno;
	pgoff_t		offset;
	bool		ok;

	write_out(f, 0, (pgoff_t) (SEGSIZE - 5), "0123456789", 10);
	BufFileSeek(f, 1, 5, SEEK_SET);
	BufFileTruncatePos(f, SEGSIZE - 2);
	BufFileTell(f, &fileno, &offset);
	ok = fileno == 0 && offset == SEGSIZE - 2 && BufFileRead(f, buf, 1) == 0;
	write_out(f, 0, (pgoff_t) (SEGSIZE - 2), "ab", 2);
	write_out(f, 1, 0, "z", 1);
	write_out(f, 1, 3, "y", 1);
	BufFileSeek(f, 0, (pgoff_t) (SEGSIZE - 5), SEEK_SET);
	ok = ok && BufFileRead(f, buf, 10) == 9 && memcmp(buf, "012abz", 6) == 0 &&
		all_zero(buf + 6, 2) && buf[8] == 'y';
	BufFileClose(f);
	return ok;
}

/*
 * Reading back and forth across a block boundary, after a pass through the
 * file has filled the pool, reads neither block again
 */
static bool
check_round_trip_keeps_blocks(void)
{
	BufFile    *f = temp_file_with_extra(4);
	char		buf[1000];
	int64		boundary = 11 * BLCKSZ;
	int64		before = 0;
	bool		ok = true;

	memset(buf, 'x', sizeof(buf));
	for (int64 n = 0; n < 20 * BLCKSZ; n += sizeof(buf))
		BufFileWrite(f, buf, sizeof(buf));
	BufFileSeek(f, 0, 0, SEEK_SET);
	for (int64 n = sizeof(buf); n < boundary; n += sizeof(buf))
		BufFileReadExact(f, buf, sizeof(buf));

	for (int i = 0; i < 51 && ok; i++)
	{
		/* Count from the second trip, once both blocks are in */
		if (i == 1)
			before = pgBufferUsage.temp_blks_read;
		BufFileSeek(f, 0, (pgoff_t) (boundary - 4), SEEK_SET);
		ok = BufFileRead(f, buf, 8) == 8 &&
			BufFileSeek(f, 0, (pgoff_t) (boundary - 4), SEEK_SET) == 0 &&
			BufFileRead(f, buf, 8) == 8;
	}
	BufFileClose(f);
	return ok && pgBufferUsage.temp_blks_read == before;
}

/*
 * Lowering the number of buffers writes out and frees the ones over the new
 * limit, and the file reads back as written
 */
static bool
check_limit_buffers(void)
{
	MemoryContext cxt = AllocSetContextCreate(CurrentMemoryContext,
											  "test_spill limit",
											  ALLOCSET_DEFAULT_SIZES);
	MemoryContext oldcxt = MemoryContextSwitchTo(cxt);
	BufFile    *f = temp_file_with_extra(8);
	char		buf[BLCKSZ];
	int64		used;
	bool		ok = true;

	for (int b = 0; b < 8; b++)
	{
		memset(buf, 'a' + b, BLCKSZ);
		BufFileWrite(f, buf, BLCKSZ);
	}
	/* Leave a part of each block dirty in a buffer of its own */
	for (int b = 7; b >= 0; b--)
	{
		BufFileSeek(f, 0, (pgoff_t) b * BLCKSZ + 100, SEEK_SET);
		BufFileWrite(f, "0123456789", 10);
	}
	used = context_used(cxt);
	BufFileLimitBuffers(f, 2);
	ok = used - context_used(cxt) >= 6 * BLCKSZ;

	BufFileSeek(f, 0, 0, SEEK_SET);
	for (int b = 0; b < 8 && ok; b++)
		ok = BufFileRead(f, buf, BLCKSZ) == BLCKSZ && buf[0] == 'a' + b &&
			memcmp(buf + 100, "0123456789", 10) == 0 &&
			buf[110] == 'a' + b && buf[BLCKSZ - 1] == 'a' + b;
	BufFileClose(f);
	MemoryContextSwitchTo(oldcxt);
	MemoryContextDelete(cxt);
	return ok;
}

/*
 * The functions that take a position as one offset.  A seek that fails moves
 * nothing.  The fileset truncation needs a second segment, so it runs only if
 * 'segments'.
 */
static bool
check_pos_functions(bool segments)
{
	int64		maxpos = (int64) INT_MAX * SEGSIZE;
	FileSet		fs;
	BufFile    *f;
	char		buf[10];
	bool		ok;

	FileSetInit(&fs);
	f = BufFileCreateFileSet(&fs, "pos");
	BufFileWrite(f, "0123456789", 10);
	ok = BufFileTellPos(f) == 10 &&
		BufFileSeekPos(f, -3, SEEK_END) == 0 && BufFileTellPos(f) == 7 &&
		BufFileRead(f, buf, 10) == 3 && memcmp(buf, "789", 3) == 0;
	/* BufFileSeek() with SEEK_END ignores the segment and the offset */
	ok = ok && BufFileSeek(f, 0, -3, SEEK_END) == 0 && BufFileTellPos(f) == 10;
	ok = ok && BufFileSeekPos(f, -11, SEEK_END) == EOF &&
		BufFileSeekPos(f, PG_INT64_MAX, SEEK_END) == EOF &&
		BufFileSeekPos(f, PG_INT64_MAX, SEEK_CUR) == EOF &&
		BufFileSeekPos(f, maxpos + 1, SEEK_SET) == EOF &&
		BufFileTellPos(f) == 10;
	ok = ok && BufFileSeekPos(f, maxpos, SEEK_SET) == 0 &&
		BufFileTellPos(f) == maxpos && BufFileRead(f, buf, 1) == 0;

	/* A block number past the last position, or overflowing, or negative */
	ok = ok && BufFileSeekBlock(f, maxpos / BLCKSZ) == 0 &&
		BufFileTellPos(f) == maxpos &&
		BufFileSeekBlock(f, maxpos / BLCKSZ + 1) == EOF &&
		BufFileSeekBlock(f, PG_INT64_MAX / BLCKSZ + 1) == EOF &&
		BufFileSeekBlock(f, -1) == EOF && BufFileTellPos(f) == maxpos;

	if (segments)
	{
		ok = ok && BufFileSeekPos(f, SEGSIZE + 5, SEEK_SET) == 0;
		BufFileWrite(f, "abcde", 5);
		BufFileTruncatePos(f, SEGSIZE - 2);
		ok = ok && BufFileSize(f) == SEGSIZE - 2 &&
			BufFileTellPos(f) == SEGSIZE - 2;
		BufFileSeekPos(f, SEGSIZE - 4, SEEK_SET);
		ok = ok && BufFileRead(f, buf, 10) == 2 && all_zero(buf, 2);
	}
	BufFileClose(f);
	FileSetDeleteAll(&fs);

	/* A temporary file cut back by position */
	f = BufFileCreateTemp(false);
	BufFileWrite(f, "0123456789", 10);
	BufFileTruncatePos(f, 4);
	ok = ok && BufFileSize(f) == 4 && BufFileTellPos(f) == 4 &&
		BufFileSeekPos(f, 0, SEEK_SET) == 0 &&
		BufFileRead(f, buf, 10) == 4 && memcmp(buf, "0123", 4) == 0;
	BufFileClose(f);
	return ok;
}

/* Seek to an offset in the logical file */
static void
seek_to(BufFile *f, int64 pos)
{
	BufFileSeek(f, (int) (pos / SEGSIZE), (pgoff_t) (pos % SEGSIZE), SEEK_SET);
}

static int64
tell_pos(BufFile *f)
{
	int			fileno;
	pgoff_t		offset;

	BufFileTell(f, &fileno, &offset);
	return (int64) fileno * SEGSIZE + offset;
}

/*
 * Whether the file, read from 'from' to its end, is 'n' bytes that start
 * with 'head' and are zeros after it, but for 'tail' at its end
 */
static bool
reads_as(BufFile *f, int64 from, int64 n, const char *head, int nhead,
		 const char *tail, int ntail)
{
	char		buf[BLCKSZ];
	int64		got = 0;
	size_t		r;

	seek_to(f, from);
	while ((r = BufFileRead(f, buf, sizeof(buf))) > 0)
	{
		for (size_t i = 0; i < r; i++, got++)
		{
			char		want = 0;

			if (got >= n)
				return false;
			if (got < nhead)
				want = head[got];
			else if (got >= n - ntail)
				want = tail[got - (n - ntail)];
			if (buf[i] != want)
				return false;
		}
	}
	return got == n;
}

/*
 * A temporary file with ten bytes written out, and a hole up to a byte at
 * 3 * BLCKSZ that is still only in the buffer
 */
static BufFile *
file_with_hole(void)
{
	BufFile    *f = BufFileCreateTemp(false);

	write_out(f, 0, 0, "0123456789", 10);
	seek_to(f, 3 * BLCKSZ);
	BufFileWrite(f, "x", 1);
	return f;
}

/*
 * Truncating inside that hole leaves the file that long.  The file then grows
 * from there and can be truncated further in.
 */
static bool
check_truncate_temp_in_hole(void)
{
	BufFile    *f = file_with_hole();
	bool		ok;

	BufFileTruncatePos(f, 100);
	ok = tell_pos(f) == 100 && reads_as(f, 0, 100, "0123456789", 10, NULL, 0);
	BufFileWrite(f, "y", 1);
	ok = ok && reads_as(f, 0, 101, "0123456789", 10, "y", 1);
	BufFileTruncatePos(f, 50);
	ok = ok && reads_as(f, 0, 50, "0123456789", 10, NULL, 0);
	BufFileTruncatePos(f, 5);
	ok = ok && reads_as(f, 0, 5, "01234", 5, NULL, 0);
	BufFileClose(f);
	return ok;
}

/* The same, cut where that write starts and just after it */
static bool
check_truncate_temp_at_buffer(void)
{
	BufFile    *f = file_with_hole();
	bool		ok;

	BufFileTruncatePos(f, 3 * BLCKSZ);
	ok = tell_pos(f) == 3 * BLCKSZ &&
		reads_as(f, 0, 3 * BLCKSZ, "0123456789", 10, NULL, 0);
	BufFileClose(f);

	f = file_with_hole();
	BufFileWrite(f, "yz", 2);
	BufFileTruncatePos(f, 3 * BLCKSZ + 1);
	ok = ok && tell_pos(f) == 3 * BLCKSZ + 1 &&
		reads_as(f, 0, 3 * BLCKSZ + 1, "0123456789", 10, "x", 1);
	BufFileClose(f);
	return ok;
}

/*
 * Truncations below the end on disk, in a block read into the buffer and
 * before appended data not written out yet
 */
static bool
check_truncate_temp_on_disk(void)
{
	BufFile    *f = BufFileCreateTemp(false);
	char		data[100];
	char		c;
	bool		ok;

	for (int i = 0; i < 100; i++)
		data[i] = 'a' + i % 26;
	write_out(f, 0, 0, data, 100);
	seek_to(f, 50);
	BufFileReadExact(f, &c, 1);
	BufFileTruncatePos(f, 70);
	ok = reads_as(f, 0, 70, data, 70, NULL, 0);
	BufFileTruncatePos(f, 20);
	ok = ok && reads_as(f, 0, 20, data, 20, NULL, 0);
	BufFileClose(f);

	f = BufFileCreateTemp(false);
	write_out(f, 0, 0, data, 100);
	seek_to(f, 100);
	BufFileWrite(f, data, 50);
	BufFileTruncatePos(f, 80);
	ok = ok && reads_as(f, 0, 80, data, 80, NULL, 0);
	BufFileClose(f);
	return ok;
}

/* Truncations around the end of a full segment */
static bool
check_truncate_temp_segment_end(void)
{
	BufFile    *f;
	bool		ok = true;

	/* At the end */
	f = BufFileCreateTemp(false);
	write_out(f, 0, (pgoff_t) (SEGSIZE - 5), "0123456789", 10);
	BufFileSeekPos(f, SEGSIZE, SEEK_SET);
	BufFileTruncatePos(f, SEGSIZE);
	ok = ok && tell_pos(f) == SEGSIZE;
	BufFileWrite(f, "ab", 2);
	ok = ok && reads_as(f, SEGSIZE - 5, 7, "01234ab", 7, NULL, 0);
	BufFileClose(f);

	/* Past it */
	f = BufFileCreateTemp(false);
	write_out(f, 0, (pgoff_t) (SEGSIZE - 5), "0123456789", 10);
	BufFileTruncatePos(f, SEGSIZE + 3);
	ok = ok && reads_as(f, SEGSIZE - 5, 8, "01234567", 8, NULL, 0);
	BufFileClose(f);

	/* Into data not written out yet that crosses the end, then before it */
	f = BufFileCreateTemp(false);
	seek_to(f, SEGSIZE - 10);
	BufFileWrite(f, "0123456789abcdefghij", 20);
	BufFileTruncatePos(f, SEGSIZE + 5);
	ok = ok && reads_as(f, SEGSIZE - 10, 15, "0123456789abcde", 15, NULL, 0);
	BufFileTruncatePos(f, SEGSIZE - 20);
	ok = ok && tell_pos(f) == SEGSIZE - 20 &&
		reads_as(f, SEGSIZE - 25, 5, NULL, 0, NULL, 0);
	BufFileClose(f);
	return ok;
}

/*
 * Cutting a fileset file back inside data not written out yet that spans the
 * end of a segment leaves the file that long
 */
static bool
check_truncate_fileset_unwritten(void)
{
	FileSet		fs;
	BufFile    *f;
	bool		ok;

	FileSetInit(&fs);
	f = BufFileCreateFileSet(&fs, "cut");
	BufFileSeek(f, 0, (pgoff_t) (SEGSIZE - 10), SEEK_SET);
	BufFileWrite(f, "0123456789abcdefghij", 20);
	BufFileTruncateFileSet(f, 1, 5);
	ok = BufFileSize(f) == SEGSIZE + 5 && tell_pos(f) == SEGSIZE + 5 &&
		reads_as(f, SEGSIZE - 10, 15, "0123456789abcde", 15, NULL, 0);
	BufFileClose(f);
	FileSetDeleteAll(&fs);
	return ok;
}

static void
put_check(ReturnSetInfo *rsinfo, const char *name, bool holds)
{
	Datum		values[2];
	bool		nulls[2] = {false, false};

	values[0] = CStringGetTextDatum(name);
	values[1] = BoolGetDatum(holds);
	tuplestore_putvalues(rsinfo->setResult, rsinfo->setDesc, values, nulls);
}

/*
 * Seeks in a spilled store of many rows: three read pointers in turn reach
 * rows far apart, pointer 2 just past pointer 1, and must read back the right
 * keys.
 */
static bool
check_index_seeks(void)
{
	int			eflags = EXEC_FLAG_BACKWARD | EXEC_FLAG_REWIND;
	int64		nrows = 300000;
	int64		prev = 0;
	TupleDesc	desc;
	Tuplestorestate *ts;
	TupleTableSlot *slot;
	Datum		values[1];
	bool		nulls[1] = {false};
	bool		isnull;
	bool		ok = true;

	desc = CreateTemplateTupleDesc(1);
	TupleDescInitEntry(desc, 1, "k", INT8OID, -1, 0);
	TupleDescFinalize(desc);
	ts = tuplestore_begin_heap(true, false, 64);
	tuplestore_set_eflags(ts, eflags);
	for (int p = 1; p < 3; p++)
		(void) tuplestore_alloc_read_pointer(ts, eflags);
	slot = MakeSingleTupleTableSlot(desc, &TTSOpsMinimalTuple);
	for (int64 i = 0; i < nrows; i++)
	{
		values[0] = Int64GetDatum(i);
		tuplestore_putvalues(ts, desc, values, nulls);
	}

	for (int64 k = 0; ok && k < 300; k++)
	{
		int			p = k % 3;
		int64		target = p == 2 ? prev + 3 : (k * 7919) % nrows;

		tuplestore_select_read_pointer(ts, p);
		ok = tuplestore_seek(ts, target) &&
			tuplestore_gettupleslot(ts, true, false, slot) &&
			DatumGetInt64(slot_getattr(slot, 1, &isnull)) == target;
		prev = target;
	}

	/* After the last row, and at EOF, where going back gives the last row */
	ok = ok && tuplestore_seek(ts, nrows) &&
		tuplestore_gettupleslot(ts, false, false, slot) &&
		DatumGetInt64(slot_getattr(slot, 1, &isnull)) == nrows - 2;
	ok = ok && tuplestore_seek(ts, nrows + 1) &&
		tuplestore_gettupleslot(ts, false, false, slot) &&
		DatumGetInt64(slot_getattr(slot, 1, &isnull)) == nrows - 1;
	ok = ok && !tuplestore_seek(ts, nrows + 2);

	ExecDropSingleTupleTableSlot(slot);
	tuplestore_end(ts);
	return ok;
}

/*
 * Seeks in a spilled store with no backward scan, which has no index file:
 * three read pointers in turn step forward over rows, starting again from
 * the start when a target is behind them.
 */
static bool
check_forward_seeks(void)
{
	int			eflags = EXEC_FLAG_REWIND;
	int64		nrows = 300000;
	int64		at[3] = {0, 0, 0};
	TupleDesc	desc;
	Tuplestorestate *ts;
	TupleTableSlot *slot;
	Datum		values[1];
	bool		nulls[1] = {false};
	bool		isnull;
	bool		ok = true;

	desc = CreateTemplateTupleDesc(1);
	TupleDescInitEntry(desc, 1, "k", INT8OID, -1, 0);
	TupleDescFinalize(desc);
	ts = tuplestore_begin_heap(false, false, 64);
	tuplestore_set_eflags(ts, eflags);
	for (int p = 1; p < 3; p++)
		(void) tuplestore_alloc_read_pointer(ts, eflags);
	slot = MakeSingleTupleTableSlot(desc, &TTSOpsMinimalTuple);
	for (int64 i = 0; i < nrows; i++)
	{
		values[0] = Int64GetDatum(i);
		tuplestore_putvalues(ts, desc, values, nulls);
	}

	for (int64 k = 0; ok && k < 60; k++)
	{
		int			p = k % 3;
		int64		target = (k * 7919) % nrows;

		tuplestore_select_read_pointer(ts, p);
		if (target < at[p])
			tuplestore_rescan(ts);
		ok = tuplestore_seek(ts, target) &&
			tuplestore_gettupleslot(ts, true, false, slot) &&
			DatumGetInt64(slot_getattr(slot, 1, &isnull)) == target;
		at[p] = target + 1;
	}

	/* After the last row nothing is read; then EOF, and past it no seek */
	ok = ok && tuplestore_seek(ts, nrows) &&
		!tuplestore_gettupleslot(ts, true, false, slot);
	tuplestore_rescan(ts);
	ok = ok && tuplestore_seek(ts, nrows + 1) &&
		tuplestore_tell(ts) == nrows + 1 &&
		!tuplestore_gettupleslot(ts, true, false, slot);
	ok = ok && !tuplestore_seek(ts, nrows + 2);

	ExecDropSingleTupleTableSlot(slot);
	tuplestore_end(ts);
	return ok;
}

/*
 * Checks that write near the end of a 1GB segment need that much disk where
 * files are not sparse, so they run only if 'segments' is true
 */
PG_FUNCTION_INFO_V1(test_spill_buffile_semantics);
Datum
test_spill_buffile_semantics(PG_FUNCTION_ARGS)
{
	ReturnSetInfo *rsinfo = (ReturnSetInfo *) fcinfo->resultinfo;
	bool		segments = PG_GETARG_BOOL(0);
	bool		hole_zero,
				read_only,
				write_kept,
				read_kept;

	InitMaterializedSRF(fcinfo, 0);

	put_check(rsinfo, "hole_in_segment_reads_zero", check_hole_in_segment());
	if (segments)
	{
		put_check(rsinfo, "hole_across_segments_reads_zero",
				  check_hole_across_segments());
		put_check(rsinfo, "tell_at_segment_end_is_next_segment",
				  check_tell_at_segment_end());
	}
	put_check(rsinfo, "size_counts_buffered_data", check_size_counts_buffer());
	put_check(rsinfo, "seek_end_counts_buffered_data", check_seek_end_counts_buffer());
	put_check(rsinfo, "seek_rejects_negative_and_too_far", check_seek_rejects());
	if (segments)
		put_check(rsinfo, "far_write_fills_segments_with_zeros",
				  check_far_write());
	put_check(rsinfo, "append_to_read_only_target", check_append_read_only());
	if (segments)
		put_check(rsinfo, "truncate_temporary_across_segments",
				  check_truncate_temp_across_segments());
	put_check(rsinfo, "truncate_temporary_in_hole", check_truncate_temp_in_hole());
	put_check(rsinfo, "truncate_temporary_at_buffer",
			  check_truncate_temp_at_buffer());
	put_check(rsinfo, "truncate_temporary_on_disk", check_truncate_temp_on_disk());
	if (segments)
	{
		put_check(rsinfo, "truncate_temporary_segment_end",
				  check_truncate_temp_segment_end());
		put_check(rsinfo, "truncate_fileset_unwritten_across_segments",
				  check_truncate_fileset_unwritten());
	}
	put_check(rsinfo, "round_trip_at_boundary_keeps_blocks",
			  check_round_trip_keeps_blocks());
	put_check(rsinfo, "limit_buffers_writes_out_and_frees",
			  check_limit_buffers());
	put_check(rsinfo, "position_functions", check_pos_functions(segments));
	check_append(&hole_zero, &read_only);
	put_check(rsinfo, "append_hole_reads_zero", hole_zero);
	put_check(rsinfo, "append_leaves_target_read_only", read_only);
	check_wide_memory(&write_kept, &read_kept);
	put_check(rsinfo, "wide_sequential_write_keeps_memory", write_kept);
	put_check(rsinfo, "wide_sequential_read_keeps_memory", read_kept);
	put_check(rsinfo, "tuplestore_seeks_by_index", check_index_seeks());
	put_check(rsinfo, "tuplestore_seeks_forward", check_forward_seeks());
	return (Datum) 0;
}

/*
 * Tuplestore stress.  Two stores get the same calls: ts[0] keeps everything
 * in memory and ts[1] spills after a few blocks, so every result of one must
 * be the result of the other.  Rows hold a key and a payload whose length
 * and bytes follow from the key.
 */
#define TS_MEM_KB	(1024 * 1024)
#define TS_SPILL_KB 64
#define TS_NPTRS	4
#define TS_MAXBYTES ((int64) 64 * 1024 * 1024)

typedef struct TupstoreSpillStress
{
	Tuplestorestate *ts[2];
	TupleDesc	desc;
	TupleTableSlot *slot[2];
	int			eflags[TS_NPTRS];	/* each read pointer's flags */
	int			nptrs;
	int			active;
	bool		trimming;		/* trim, so nothing moves backward */
	int64		nextkey;
	int32	   *width;			/* payload width by key */
	int64		widthsize;
	int			maxwidth;
	bool		narrow;			/* rows of a few bytes, rarely cleared */
	int64		bytes;
	char	   *payload;
	pg_prng_state rng;
	int			opno;
	char		lastop[128];
} TupstoreSpillStress;

static int64
ts_rnd(TupstoreSpillStress *t, int64 lo, int64 hi)
{
	if (hi <= lo)
		return lo;
	return lo + (int64) pg_prng_uint64_range(&t->rng, 0, hi - lo);
}

static inline char
payload_byte(int64 key, int i)
{
	return 'a' + (key * 7 + i) % 26;
}

static bool
ts_backward_ok(TupstoreSpillStress *t)
{
	return !t->trimming && (t->eflags[t->active] & EXEC_FLAG_BACKWARD) != 0;
}

static void
ts_put(TupstoreSpillStress *t)
{
	int64		key = t->nextkey++;
	int64		c = ts_rnd(t, 0, 99);
	int			w;
	Datum		values[2];
	bool		nulls[2] = {false, false};
	text	   *p;

	if (t->narrow)
		w = ts_rnd(t, 1, 8);
	else if (c < 60)
		w = ts_rnd(t, 1, 200);
	else if (c < 85)
		w = ts_rnd(t, 200, 2000);
	else if (c < 95)
		w = ts_rnd(t, 2000, 9000);
	else
		w = ts_rnd(t, 9000, t->maxwidth);
	if (t->bytes + w > TS_MAXBYTES)
		w = 1;
	t->bytes += w;

	if (key >= t->widthsize)
	{
		t->widthsize *= 2;
		t->width = repalloc_array(t->width, int32, t->widthsize);
	}
	t->width[key] = w;
	for (int i = 0; i < w; i++)
		t->payload[i] = payload_byte(key, i);
	p = cstring_to_text_with_len(t->payload, w);

	snprintf(t->lastop, sizeof(t->lastop), "put key " INT64_FORMAT " width %d",
			 key, w);
	values[0] = Int64GetDatum(key);
	values[1] = PointerGetDatum(p);
	for (int i = 0; i < 2; i++)
		tuplestore_putvalues(t->ts[i], t->desc, values, nulls);
	pfree(p);
}

/* The key of the row in slot i, after checking its payload */
static int64
ts_slot_key(TupstoreSpillStress *t, int i)
{
	bool		isnull;
	int64		key = DatumGetInt64(slot_getattr(t->slot[i], 1, &isnull));
	text	   *p = DatumGetTextPP(slot_getattr(t->slot[i], 2, &isnull));
	char	   *d = VARDATA_ANY(p);

	if (key < 0 || key >= t->nextkey || VARSIZE_ANY_EXHDR(p) != t->width[key])
		FAIL(t, "store %d returned key " INT64_FORMAT " with width %zu",
			 i, key, (size_t) VARSIZE_ANY_EXHDR(p));
	for (int j = 0; j < t->width[key]; j++)
		if (d[j] != payload_byte(key, j))
			FAIL(t, "store %d key " INT64_FORMAT " byte %d is wrong", i, key, j);
	return key;
}

static void
ts_get(TupstoreSpillStress *t)
{
	bool		forward = !ts_backward_ok(t) || ts_rnd(t, 0, 2) != 0;
	bool		copy = ts_rnd(t, 0, 1) == 0;
	bool		found[2];

	snprintf(t->lastop, sizeof(t->lastop), "get %s on pointer %d",
			 forward ? "forward" : "backward", t->active);
	for (int i = 0; i < 2; i++)
		found[i] = tuplestore_gettupleslot(t->ts[i], forward, copy, t->slot[i]);
	if (found[0] != found[1])
		FAIL(t, "in memory %s, spilled %s", found[0] ? "found" : "none",
			 found[1] ? "found" : "none");
	if (found[0] && ts_slot_key(t, 0) != ts_slot_key(t, 1))
		FAIL(t, "keys differ");
}

static void
ts_move(TupstoreSpillStress *t)
{
	bool		forward = !ts_backward_ok(t) || ts_rnd(t, 0, 2) != 0;
	bool		r[2];
	int64		n = ts_rnd(t, 0, 3) == 0 ? 1 : ts_rnd(t, 0, 60);
	bool		advance = ts_rnd(t, 0, 1) == 0;

	snprintf(t->lastop, sizeof(t->lastop), "%s " INT64_FORMAT " %s on pointer %d",
			 advance ? "advance" : "skip", advance ? 1 : n,
			 forward ? "forward" : "backward", t->active);
	for (int i = 0; i < 2; i++)
		r[i] = advance ? tuplestore_advance(t->ts[i], forward) :
			tuplestore_skiptuples(t->ts[i], n, forward);
	if (r[0] != r[1])
		FAIL(t, "in memory %d, spilled %d", r[0], r[1]);
}

static void
ts_seek(TupstoreSpillStress *t)
{
	int64		tell = tuplestore_tell(t->ts[0]);
	int64		count = tuplestore_tuple_count(t->ts[0]);
	int64		target;
	bool		r[2];

	if (ts_backward_ok(t))
		target = ts_rnd(t, 0, count + 1);
	else if (tell <= count)
		target = ts_rnd(t, tell + 1, count + 1);
	else
		return;

	snprintf(t->lastop, sizeof(t->lastop), "seek to " INT64_FORMAT " from "
			 INT64_FORMAT " of " INT64_FORMAT " on pointer %d",
			 target, tell, count, t->active);
	for (int i = 0; i < 2; i++)
		r[i] = tuplestore_seek(t->ts[i], target);
	if (r[0] != r[1])
		FAIL(t, "in memory %d, spilled %d", r[0], r[1]);
}

static void
ts_pointer(TupstoreSpillStress *t)
{
	int64		c = ts_rnd(t, 0, 9);

	if (c < 5)
	{
		t->active = ts_rnd(t, 0, t->nptrs - 1);
		snprintf(t->lastop, sizeof(t->lastop), "select pointer %d", t->active);
		for (int i = 0; i < 2; i++)
			tuplestore_select_read_pointer(t->ts[i], t->active);
	}
	else if (c < 8)
	{
		int			src = ts_rnd(t, 0, t->nptrs - 1);
		int			dst = ts_rnd(t, 0, t->nptrs - 1);

		snprintf(t->lastop, sizeof(t->lastop), "copy pointer %d to %d", src, dst);
		for (int i = 0; i < 2; i++)
			tuplestore_copy_read_pointer(t->ts[i], src, dst);
		t->eflags[dst] = t->eflags[src];
	}
	else if (c < 9)
	{
		if (!(t->eflags[t->active] & EXEC_FLAG_REWIND))
			return;
		snprintf(t->lastop, sizeof(t->lastop), "rescan pointer %d", t->active);
		for (int i = 0; i < 2; i++)
			tuplestore_rescan(t->ts[i]);
	}
	else
	{
		/* With narrow rows only early on, or the store would never spill */
		if (!t->trimming || (t->narrow && t->nextkey >= 500))
			return;
		snprintf(t->lastop, sizeof(t->lastop), "trim");
		for (int i = 0; i < 2; i++)
			tuplestore_trim(t->ts[i]);
	}
}

static void
ts_compare_state(TupstoreSpillStress *t)
{
	if (tuplestore_tell(t->ts[0]) != tuplestore_tell(t->ts[1]))
		FAIL(t, "tell " INT64_FORMAT " in memory, " INT64_FORMAT " spilled",
			 tuplestore_tell(t->ts[0]), tuplestore_tell(t->ts[1]));
	if (tuplestore_ateof(t->ts[0]) != tuplestore_ateof(t->ts[1]))
		FAIL(t, "at EOF differs");
	if (tuplestore_tuple_count(t->ts[0]) != tuplestore_tuple_count(t->ts[1]))
		FAIL(t, "tuple count differs");
}

/*
 * test_spill_tuplestore_stress(seed, nops, maxwidth)
 *
 * Runs nops random calls on both stores, with rows up to maxwidth bytes.
 * With maxwidth 0 the rows are 1 to 8 bytes and the stores are rarely
 * cleared, so that the spilled one gets many rows for the size of its file.
 * tuplestore_trim() acts only on a store in memory, so seeds that trim never
 * move backward; the other seeds give their read pointers random BACKWARD
 * and REWIND flags and never trim.
 */
PG_FUNCTION_INFO_V1(test_spill_tuplestore_stress);
Datum
test_spill_tuplestore_stress(PG_FUNCTION_ARGS)
{
	int64		seed = PG_GETARG_INT64(0);
	int32		nops = PG_GETARG_INT32(1);
	int32		maxwidth = PG_GETARG_INT32(2);
	TupstoreSpillStress t;
	bool		spilled = false;

	memset(&t, 0, sizeof(t));
	pg_prng_seed(&t.rng, (uint64) seed);
	t.narrow = maxwidth == 0;
	t.maxwidth = Max(maxwidth, 9000);
	t.payload = palloc(t.maxwidth);
	t.widthsize = 1024;
	t.width = palloc_array(int32, t.widthsize);
	t.trimming = ts_rnd(&t, 0, 2) == 0;
	t.nptrs = ts_rnd(&t, 1, TS_NPTRS);
	for (int p = 0; p < t.nptrs; p++)
	{
		bool		backward;

		if (t.trimming)
		{
			t.eflags[p] = 0;
			continue;
		}
		backward = ts_rnd(&t, 0, 1) != 0;
		t.eflags[p] = (backward ? EXEC_FLAG_BACKWARD : 0) |
			(ts_rnd(&t, 0, 1) ? EXEC_FLAG_REWIND : 0);
	}

	t.desc = CreateTemplateTupleDesc(2);
	TupleDescInitEntry(t.desc, 1, "k", INT8OID, -1, 0);
	TupleDescInitEntry(t.desc, 2, "p", TEXTOID, -1, 0);
	TupleDescFinalize(t.desc);

	for (int i = 0; i < 2; i++)
	{
		t.ts[i] = tuplestore_begin_heap(false, false,
										i == 0 ? TS_MEM_KB : TS_SPILL_KB);
		tuplestore_set_eflags(t.ts[i], t.eflags[0]);
		/* Every other eight walk on stepping stones, as WindowAgg's does */
		if ((seed / 8) % 2 == 0)
			tuplestore_use_stepping_stones(t.ts[i]);
		for (int p = 1; p < t.nptrs; p++)
			(void) tuplestore_alloc_read_pointer(t.ts[i], t.eflags[p]);
		t.slot[i] = MakeSingleTupleTableSlot(t.desc, &TTSOpsMinimalTuple);
	}

	for (t.opno = 1; t.opno <= nops; t.opno++)
	{
		int64		c = ts_rnd(&t, 0, 999);

		CHECK_FOR_INTERRUPTS();
		if (c < 280)
			ts_put(&t);
		else if (c < 580)
			ts_get(&t);
		else if (c < 740)
			ts_move(&t);
		else if (c < 820)
			ts_seek(&t);
		else if (c < 998)
			ts_pointer(&t);
		else if (!t.narrow || ts_rnd(&t, 0, 399) == 0)
		{
			snprintf(t.lastop, sizeof(t.lastop), "clear");
			for (int i = 0; i < 2; i++)
				tuplestore_clear(t.ts[i]);
		}
		ts_compare_state(&t);
		if (!tuplestore_in_memory(t.ts[1]))
			spilled = true;
	}

	/* Put more rows if the run never spilled, so that a spill is tested */
	while (!spilled)
	{
		ts_put(&t);
		ts_compare_state(&t);
		spilled = !tuplestore_in_memory(t.ts[1]);
	}

	for (int i = 0; i < 2; i++)
	{
		ExecDropSingleTupleTableSlot(t.slot[i]);
		tuplestore_end(t.ts[i]);
	}
	PG_RETURN_TEXT_P(cstring_to_text("ok"));
}

/*
 * Fetch the next row of the active read pointer and check its key.
 */
static void
ts_expect_row(Tuplestorestate *ts, TupleTableSlot *slot, bool forward,
			  int64 expect)
{
	bool		isnull;

	if (!tuplestore_gettupleslot(ts, forward, false, slot))
		ereport(ERROR,
				(errmsg_internal("no row where " INT64_FORMAT " should be",
								 expect)));
	if (DatumGetInt64(slot_getattr(slot, 1, &isnull)) != expect)
		ereport(ERROR,
				(errmsg_internal("row " INT64_FORMAT " where " INT64_FORMAT
								 " should be",
								 DatumGetInt64(slot_getattr(slot, 1, &isnull)),
								 expect)));
}

/*
 * Put rows from key 'from' on, with temp_file_limit set to 'limit', until a
 * put fails, keeping read pointer 1 at the end while its reads succeed.
 * Returns the key whose put failed, and in *back the row pointer 1 then reads
 * going back: the last row if still at the end, else the one before the last
 * read.
 */
static int64
ts_put_until_failure(Tuplestorestate *ts, TupleDesc desc, Datum *values,
					 bool *nulls, TupleTableSlot *slot, int64 from,
					 const char *limit, int64 *back)
{
	MemoryContext oldcxt = CurrentMemoryContext;
	ResourceOwner oldowner = CurrentResourceOwner;
	volatile int64 row = from;	/* kept across the longjmp of an error */
	volatile bool putting = false;
	bool		reading = true;

	for (;;)
	{
		int64		start = row;
		bool		failed = false;

		BeginInternalSubTransaction(NULL);
		MemoryContextSwitchTo(oldcxt);
		PG_TRY();
		{
			(void) set_config_option("temp_file_limit", limit, PGC_SUSET,
									 PGC_S_SESSION, GUC_ACTION_LOCAL, true, 0,
									 false);
			for (; row < from + 100000; row++)
			{
				values[0] = Int64GetDatum(row);
				putting = true;
				tuplestore_putvalues(ts, desc, values, nulls);
				putting = false;
				if (!reading)
					continue;

				/* Keep the other read pointer at the end, past the last row */
				tuplestore_select_read_pointer(ts, 1);
				while (tuplestore_gettupleslot(ts, true, false, slot))
					;
				tuplestore_select_read_pointer(ts, 0);
			}
			ReleaseCurrentSubTransaction();
		}
		PG_CATCH();
		{
			ErrorData  *edata;

			MemoryContextSwitchTo(oldcxt);
			edata = CopyErrorData();
			FlushErrorState();
			RollbackAndReleaseCurrentSubTransaction();
			/* Only the failure this waits for is expected */
			if (edata->sqlerrcode != ERRCODE_CONFIGURATION_LIMIT_EXCEEDED)
				ReThrowError(edata);
			FreeErrorData(edata);
			failed = true;
		}
		PG_END_TRY();
		MemoryContextSwitchTo(oldcxt);
		CurrentResourceOwner = oldowner;
		if (!failed)
			ereport(ERROR,
					(errmsg_internal("no put failed on temp_file_limit")));
		if (putting)
		{
			*back = reading || row == start ? row - 1 : start - 2;
			return row;
		}

		/* The put went in and the read failed: finish it, then only put */
		tuplestore_select_read_pointer(ts, 1);
		while (tuplestore_gettupleslot(ts, true, false, slot))
			;
		tuplestore_select_read_pointer(ts, 0);
		row++;
		reading = false;
	}
}

/*
 * A put past temp_file_limit leaves the store usable as it was, also when
 * cleared right after.  The put is refused before the dump, or with
 * 'spilled' fails part way into the file.  With 'trimmed' the store cannot go
 * back and has a trimmed row in memory when the dump is refused.  Without
 * 'backward' the spilled store has no index file.  Errors out on a failed
 * check, else returns true.
 */
PG_FUNCTION_INFO_V1(test_spill_tuplestore_failed_put);
Datum
test_spill_tuplestore_failed_put(PG_FUNCTION_ARGS)
{
	bool		spilled = PG_GETARG_BOOL(0);
	bool		trimmed = PG_GETARG_BOOL(1);
	bool		backward = PG_GETARG_BOOL(2) && !trimmed;
	int			eflags = trimmed ? 0 :
		(backward ? EXEC_FLAG_BACKWARD : 0) | EXEC_FLAG_REWIND;
	int64		back;
	TupleDesc	desc;
	Tuplestorestate *ts;
	TupleTableSlot *slot;
	Datum		values[2];
	bool		nulls[2] = {false, false};
	char		payload[100];
	int64		row = 0;

	memset(payload, 'x', sizeof(payload));
	desc = CreateTemplateTupleDesc(2);
	TupleDescInitEntry(desc, 1, "k", INT8OID, -1, 0);
	TupleDescInitEntry(desc, 2, "p", TEXTOID, -1, 0);
	TupleDescFinalize(desc);
	values[1] = PointerGetDatum(cstring_to_text_with_len(payload,
														 sizeof(payload)));

	ts = tuplestore_begin_heap(backward, false, 64);
	tuplestore_set_eflags(ts, eflags);
	(void) tuplestore_alloc_read_pointer(ts, eflags);
	slot = MakeSingleTupleTableSlot(desc, &TTSOpsMinimalTuple);

	/* Put the store in the file first if asked, with no limit yet */
	if (spilled)
	{
		for (; tuplestore_in_memory(ts); row++)
		{
			values[0] = Int64GetDatum(row);
			tuplestore_putvalues(ts, desc, values, nulls);
		}
	}

	/* Or trim the first row, too few to slide the array down */
	if (trimmed)
	{
		for (; row < 100; row++)
		{
			values[0] = Int64GetDatum(row);
			tuplestore_putvalues(ts, desc, values, nulls);
		}
		for (int p = 1; p >= 0; p--)
		{
			tuplestore_select_read_pointer(ts, p);
			ts_expect_row(ts, slot, true, 0);
		}
		tuplestore_trim(ts);
	}

	/* 16kB refuses the dump; 1MB lets the spilled file grow first */
	row = ts_put_until_failure(ts, desc, values, nulls, slot, row,
							   spilled ? "1024" : "16", &back);

	/* The pointer that was at the end still has the same row behind it */
	if (backward)
	{
		tuplestore_select_read_pointer(ts, 1);
		ts_expect_row(ts, slot, false, back);
		tuplestore_select_read_pointer(ts, 0);
	}

	/*
	 * The failed put left nothing, so go on from its key, well past the
	 * memtuples array
	 */
	for (int i = 0; i < 50000; i++, row++)
	{
		values[0] = Int64GetDatum(row);
		tuplestore_putvalues(ts, desc, values, nulls);
	}
	if (!trimmed)
		tuplestore_rescan(ts);
	for (int64 k = trimmed ? 1 : 0; k < row; k++)
		ts_expect_row(ts, slot, true, k);
	if (tuplestore_gettupleslot(ts, true, false, slot))
		ereport(ERROR,
				(errmsg_internal("a row past the " INT64_FORMAT " put", row)));

	if (!trimmed)
	{
		tuplestore_rescan(ts);
		(void) tuplestore_skiptuples(ts, 30000, true);
		ts_expect_row(ts, slot, true, 30000);
		/* Going back starts from the row before the one just fetched */
		if (backward)
		{
			(void) tuplestore_skiptuples(ts, 20000, false);
			ts_expect_row(ts, slot, false, 9999);
		}
		tuplestore_select_read_pointer(ts, 1);
		tuplestore_rescan(ts);
		(void) tuplestore_skiptuples(ts, 45000, true);
		ts_expect_row(ts, slot, true, 45000);
	}

	/* Clearing the store right after a failed put leaves it usable too */
	(void) ts_put_until_failure(ts, desc, values, nulls, slot, row,
								spilled ? "1024" : "16", &back);
	tuplestore_clear(ts);
	for (row = 0; row < 10; row++)
	{
		values[0] = Int64GetDatum(row);
		tuplestore_putvalues(ts, desc, values, nulls);
	}
	tuplestore_select_read_pointer(ts, 0);
	if (!trimmed)
		tuplestore_rescan(ts);
	for (int64 k = 0; k < row; k++)
		ts_expect_row(ts, slot, true, k);
	if (tuplestore_gettupleslot(ts, true, false, slot))
		ereport(ERROR,
				(errmsg_internal("a row past the " INT64_FORMAT " put", row)));

	ExecDropSingleTupleTableSlot(slot);
	tuplestore_end(ts);
	PG_RETURN_BOOL(true);
}

/*
 * Buffer checks on a spilled tuplestore with 64kB of work_mem and the pool
 * it gets by default (see tuplestore.c).  Row k has key k, and every row
 * read is checked against the key its pointer expects.
 */
typedef struct TupstoreSpillBuf
{
	Tuplestorestate *ts;
	TupleDesc	desc;
	TupleTableSlot *slot;
	Datum		values[2];
	bool		nulls[2];
	int64		nextkey;
	int64	   *pos;			/* row a forward fetch of each pointer gives */
	bool	   *eof;			/* pointer ran past the end */
	int			nptrs;
	int			active;			/* active read pointer */
	bool		index;			/* spills to an index file, with backward */
	bool		bad;
} TupstoreSpillBuf;

static void
tsb_begin(TupstoreSpillBuf *b, int eflags, int nptrs, int width)
{
	char	   *payload = palloc(width);

	memset(payload, 'x', width);
	b->desc = CreateTemplateTupleDesc(2);
	TupleDescInitEntry(b->desc, 1, "k", INT8OID, -1, 0);
	TupleDescInitEntry(b->desc, 2, "p", TEXTOID, -1, 0);
	TupleDescFinalize(b->desc);
	b->values[1] = PointerGetDatum(cstring_to_text_with_len(payload, width));
	pfree(payload);
	b->nulls[0] = b->nulls[1] = false;
	b->nextkey = 0;
	b->nptrs = nptrs;
	b->active = 0;
	b->pos = palloc0_array(int64, nptrs);
	b->eof = palloc0_array(bool, nptrs);
	b->bad = false;
	b->index = (eflags & EXEC_FLAG_BACKWARD) != 0;
	b->ts = tuplestore_begin_heap((eflags & EXEC_FLAG_BACKWARD) != 0, false, 64);
	tuplestore_set_eflags(b->ts, eflags);
	for (int i = 1; i < nptrs; i++)
		(void) tuplestore_alloc_read_pointer(b->ts, eflags);
	b->slot = MakeSingleTupleTableSlot(b->desc, &TTSOpsMinimalTuple);
}

static void
tsb_put(TupstoreSpillBuf *b, int64 n)
{
	for (int64 i = 0; i < n; i++)
	{
		/* A pointer past the end, unless active, now has the new row next */
		for (int p = 0; p < b->nptrs; p++)
		{
			if (p != b->active && b->eof[p])
			{
				b->eof[p] = false;
				b->pos[p] = b->nextkey;
			}
		}
		b->values[0] = Int64GetDatum(b->nextkey++);
		tuplestore_putvalues(b->ts, b->desc, b->values, b->nulls);
	}
}

/* Move pointer p by up to n rows; returns the rows fetched */
static int64
tsb_read(TupstoreSpillBuf *b, int p, bool forward, int64 n)
{
	int64		got = 0;
	bool		isnull;

	tuplestore_select_read_pointer(b->ts, p);
	b->active = p;

	/*
	 * As a cursor: a backward fetch gives the row before the one fetched
	 * last, and the last row once forward fetches ran past the end
	 */
	while (got < n)
	{
		int64		key;
		int64		want;

		if (b->eof[p] && !forward)
		{
			b->eof[p] = false;
			b->pos[p] = b->nextkey + 1;
		}
		want = forward ? b->pos[p] : b->pos[p] - 2;
		if (!tuplestore_gettupleslot(b->ts, forward, false, b->slot))
		{
			if (forward)
				b->eof[p] = true;
			b->pos[p] = forward ? b->nextkey + 1 : 0;
			break;
		}
		key = DatumGetInt64(slot_getattr(b->slot, 1, &isnull));
		if (isnull || key != want)
			b->bad = true;
		b->pos[p] = forward ? b->pos[p] + 1 : b->pos[p] - 1;
		got++;
	}
	return got;
}

/* Blocks read by one tsb_read() */
static int64
tsb_read_cost(TupstoreSpillBuf *b, int p, bool forward, int64 n)
{
	int64		before = pgBufferUsage.temp_blks_read;

	(void) tsb_read(b, p, forward, n);
	return pgBufferUsage.temp_blks_read - before;
}

static void
tsb_seek(TupstoreSpillBuf *b, int p, int64 row)
{
	tuplestore_select_read_pointer(b->ts, p);
	b->active = p;
	if (!tuplestore_seek(b->ts, row))
		b->bad = true;
	b->pos[p] = row;
	b->eof[p] = false;
}

static void
tsb_copy(TupstoreSpillBuf *b, int from, int to)
{
	tuplestore_copy_read_pointer(b->ts, from, to);
	b->pos[to] = b->pos[from];
	b->eof[to] = b->eof[from];
}

/*
 * Bytes of the index file, which has an entry for each row and one for the
 * end, or 0 if the store has none
 */
static int64
tsb_index_size(TupstoreSpillBuf *b)
{
	return b->index ? (b->nextkey + 1) * (int64) sizeof(int64) : 0;
}

/* Files the store spills to */
static int
tsb_files(TupstoreSpillBuf *b)
{
	return b->index ? 2 : 1;
}

/* Blocks the data and any index file would hold, written once each */
static int64
tsb_blocks(TupstoreSpillBuf *b)
{
	bool		used_disk;
	int64		size;
	int64		idx = tsb_index_size(b);

	tuplestore_get_stats(b->ts, &used_disk, &size);
	return (size - idx + BLCKSZ - 1) / BLCKSZ + (idx + BLCKSZ - 1) / BLCKSZ;
}

/* End the store; false if any row read was not the one expected */
static bool
tsb_end(TupstoreSpillBuf *b)
{
	bool		ok = !b->bad;

	ExecDropSingleTupleTableSlot(b->slot);
	tuplestore_end(b->ts);
	pfree(b->pos);
	pfree(b->eof);
	return ok;
}

/*
 * Pointer 1 rests at row 'rest', and with 'pass' pointer 0 reads all 4000
 * rows.  Returns the blocks pointer 1 then reads for one more row, or -1 on a
 * wrong row.
 */
static int64
idle_pointer_reads(int64 rest, bool pass)
{
	TupstoreSpillBuf b;
	int64		n;

	tsb_begin(&b, EXEC_FLAG_REWIND, 2, 100);
	tsb_put(&b, 4000);
	(void) tsb_read(&b, 1, true, rest);
	if (pass)
		(void) tsb_read(&b, 0, true, 4000);
	n = tsb_read_cost(&b, 1, true, 1);
	return tsb_end(&b) ? n : -1;
}

/* A pointer at rest keeps its block while another one passes through */
static bool
check_idle_pointer_keeps_block(void)
{
	bool		ok = true;

	/* Two places, half a block apart, so as not to rely on one alignment */
	for (int i = 0; i < 2; i++)
	{
		int64		rest = i == 0 ? 2000 : 2035;

		ok = ok && idle_pointer_reads(rest, false) == 0 &&
			idle_pointer_reads(rest, true) == 0;
	}
	return ok;
}

/*
 * Four pointers at rest keep their blocks, one in the last block still being
 * written, while pointer 0 passes through the file and back
 */
static bool
check_idle_pointers_keep_blocks(void)
{
	TupstoreSpillBuf b;
	int64		reads = 0;

	tsb_begin(&b, EXEC_FLAG_BACKWARD | EXEC_FLAG_REWIND, 5, 100);
	tsb_put(&b, 4000);
	(void) tsb_read(&b, 1, true, 500);
	(void) tsb_read(&b, 2, true, 1500);
	(void) tsb_read(&b, 3, true, 2500);
	(void) tsb_read(&b, 4, true, 4000);
	(void) tsb_read(&b, 0, true, 4000);
	(void) tsb_read(&b, 0, false, 4000);
	for (int p = 1; p <= 3; p++)
		reads += tsb_read_cost(&b, p, true, 1);
	reads += tsb_read_cost(&b, 4, false, 1);
	return tsb_end(&b) && reads == 0;
}

/*
 * A pointer marked by copying it, moved ten blocks on and restored, finds
 * the marked row without reading, as for the inner side of a merge join
 */
static bool
check_mark_restore_keeps_block(void)
{
	TupstoreSpillBuf b;
	int64		reads;

	tsb_begin(&b, EXEC_FLAG_REWIND, 2, 100);
	tsb_put(&b, 4000);
	(void) tsb_read(&b, 0, true, 2000);
	tsb_copy(&b, 0, 1);
	(void) tsb_read(&b, 0, true, 700);
	tsb_copy(&b, 1, 0);
	reads = tsb_read_cost(&b, 0, true, 1);
	return tsb_end(&b) && reads == 0;
}

/*
 * A reader 300 rows behind the end reads each block once, while another
 * reads each row as it is added
 */
static bool
check_lagging_reader_reads_once(void)
{
	TupstoreSpillBuf b;
	int64		r0 = pgBufferUsage.temp_blks_read;
	int64		read;

	tsb_begin(&b, EXEC_FLAG_REWIND, 2, 100);
	for (int64 i = 0; i < 6000; i++)
	{
		tsb_put(&b, 1);
		(void) tsb_read(&b, 0, true, 1);
		if (i >= 300)
			(void) tsb_read(&b, 1, true, 1);
	}
	read = pgBufferUsage.temp_blks_read - r0;
	return read <= tsb_blocks(&b) + 1 && tsb_end(&b);
}

/*
 * A merge join's inner side, marked at the end, rereads a group of rows
 * several blocks long added after the mark.  No block is written twice, and
 * the last of each file is still in its buffer.
 */
static bool
check_mark_at_end_restore(void)
{
	TupstoreSpillBuf b;
	int64		w0 = pgBufferUsage.temp_blks_written;
	int64		blocks;
	int64		written;

	tsb_begin(&b, EXEC_FLAG_REWIND, 2, 100);
	tsb_put(&b, 3000);
	(void) tsb_read(&b, 0, true, 3000);
	for (int g = 0; g < 5; g++)
	{
		tsb_copy(&b, 0, 1);
		tsb_put(&b, 300);
		(void) tsb_read(&b, 0, true, 300);
		tsb_copy(&b, 1, 0);
		(void) tsb_read(&b, 0, true, 300);
	}
	tsb_put(&b, 300);
	written = pgBufferUsage.temp_blks_written - w0;
	blocks = tsb_blocks(&b);
	return written <= blocks - tsb_files(&b) && tsb_end(&b);
}

/*
 * A scroll cursor turns at the end after each row added.  Rows of 3kB cross
 * a block boundary every few rows.  No block is written twice, and the last
 * of each file is still in its buffer.
 */
static bool
check_turn_at_end_written_once(void)
{
	TupstoreSpillBuf b;
	int64		w0 = pgBufferUsage.temp_blks_written;
	int64		written;

	tsb_begin(&b, EXEC_FLAG_BACKWARD | EXEC_FLAG_REWIND, 1, 3000);
	while (tuplestore_in_memory(b.ts))
		tsb_put(&b, 1);
	(void) tsb_read(&b, 0, true, b.nextkey + 1);
	for (int i = 0; i < 300; i++)
	{
		tsb_put(&b, 1);
		(void) tsb_read(&b, 0, false, 1);
		(void) tsb_read(&b, 0, true, 2);
	}
	written = pgBufferUsage.temp_blks_written - w0;
	return written <= tsb_blocks(&b) - tsb_files(&b) && tsb_end(&b);
}

/*
 * A merge join's inner side, marked at the end, rereads the few rows added
 * since the mark without reading the file
 */
static bool
check_mark_at_frontier(void)
{
	TupstoreSpillBuf b;
	int64		reads = 0;

	tsb_begin(&b, EXEC_FLAG_REWIND, 2, 100);
	while (tuplestore_in_memory(b.ts))
		tsb_put(&b, 1);
	(void) tsb_read(&b, 0, true, b.nextkey + 1);
	for (int g = 0; g < 300; g++)
	{
		tsb_copy(&b, 0, 1);
		tsb_put(&b, 3);
		tsb_copy(&b, 1, 0);
		reads += tsb_read_cost(&b, 0, true, 4);
	}
	return tsb_end(&b) && reads == 0;
}

/* A pointer at rest keeps its block while another one rescans the file */
static bool
check_rescan_keeps_block(void)
{
	TupstoreSpillBuf b;
	int64		reads;

	tsb_begin(&b, EXEC_FLAG_REWIND, 2, 100);
	tsb_put(&b, 4000);
	(void) tsb_read(&b, 1, true, 2000);
	(void) tsb_read(&b, 0, true, 3000);
	tuplestore_select_read_pointer(b.ts, 0);
	b.active = 0;
	tuplestore_rescan(b.ts);
	b.pos[0] = 0;
	b.eof[0] = false;
	(void) tsb_read(&b, 0, true, 4000);
	reads = tsb_read_cost(&b, 1, true, 1);
	return tsb_end(&b) && reads == 0;
}

/*
 * Pointers at rest keep their blocks while another seeks all over the file,
 * also into those blocks
 */
static bool
check_seek_keeps_idle_blocks(void)
{
	TupstoreSpillBuf b;
	int64		reads = 0;
	uint32		r = 1;

	tsb_begin(&b, EXEC_FLAG_BACKWARD | EXEC_FLAG_REWIND, 3, 100);
	tsb_put(&b, 4000);
	(void) tsb_read(&b, 1, true, 1000);
	(void) tsb_read(&b, 2, true, 3000);
	for (int i = 0; i < 200; i++)
	{
		int64		row;

		r = r * 1103515245 + 12345;
		row = i % 10 == 0 ? 1000 + (i / 10) % 3 :
			i % 10 == 5 ? 3000 - (i / 10) % 3 : (r >> 8) % 3999;
		tsb_seek(&b, 0, row);
		(void) tsb_read(&b, 0, true, 1);
	}
	reads += tsb_read_cost(&b, 1, true, 1);
	reads += tsb_read_cost(&b, 2, true, 1);
	return tsb_end(&b) && reads == 0;
}

/*
 * Rows are added while pointer p reads lag[p] rows behind the end, as
 * WindowAgg does
 */
static bool
interleaved_writes_ok(int eflags, int nptrs, const int *lag, int width,
					  int64 rows)
{
	TupstoreSpillBuf b;
	int64		w0 = pgBufferUsage.temp_blks_written;
	int64		r0 = pgBufferUsage.temp_blks_read;
	int64		written;
	int64		read;
	int64		idle;
	int64		blocks;

	/* Pointer nptrs reads nothing and rests halfway into the file */
	tsb_begin(&b, eflags, nptrs + 1, width);
	while (tuplestore_in_memory(b.ts))
		tsb_put(&b, 1);
	(void) tsb_read(&b, nptrs, true, b.nextkey / 2);
	for (int p = 0; p < nptrs; p++)
		tsb_seek(&b, p, Max(b.nextkey - lag[p], 0));
	for (int64 i = 0; i < rows; i++)
	{
		tsb_put(&b, 1);
		for (int p = 0; p < nptrs; p++)
			(void) tsb_read(&b, p, true, 1);
	}
	written = pgBufferUsage.temp_blks_written - w0;
	read = pgBufferUsage.temp_blks_read - r0;
	idle = tsb_read_cost(&b, nptrs, true, 1);
	blocks = tsb_blocks(&b);

	/*
	 * No block is written twice, and the last of each file is still in its
	 * buffer.  Each reader reads each block at most once.  The resting
	 * pointer keeps its block unless its next row is wider than a block and
	 * read from the file.
	 */
	return written <= blocks - tsb_files(&b) && read <= nptrs * blocks &&
		(width >= BLCKSZ || idle == 0) && tsb_end(&b);
}

static bool
check_write_end_written_once(void)
{
	static const int lag_far[] = {300, 900};
	static const int lag_near[] = {0, 300};
	static const int lag_close[] = {10, 0};
	static const int lag_same[] = {300, 300};

	int			back = EXEC_FLAG_BACKWARD | EXEC_FLAG_REWIND;

	return interleaved_writes_ok(EXEC_FLAG_REWIND, 2, lag_far, 100, 6000) &&
		interleaved_writes_ok(EXEC_FLAG_REWIND, 2, lag_near, 100, 6000) &&
		interleaved_writes_ok(EXEC_FLAG_REWIND, 2, lag_close, 100, 6000) &&
		interleaved_writes_ok(EXEC_FLAG_REWIND, 2, lag_same, 100, 6000) &&
		interleaved_writes_ok(EXEC_FLAG_REWIND, 2, lag_near, 20000, 300) &&
		interleaved_writes_ok(back, 2, lag_near, 100, 6000);
}

/*
 * Blocks read in 'steps' steps back from the end of 4000 rows, after pointer
 * 1 moves 'skip1' rows back.  Pointers 0 and 1 step in turn, or pointer 1
 * alone if nptrs is 1.  Pointer 0 first reads back to the start and forward
 * again, so that no block is left in a buffer from the reads before.
 * *blocks is the file's size in blocks.  PG_INT64_MAX on a wrong row.
 */
static int64
backward_reads(int nptrs, int64 skip1, int64 steps, int64 *blocks)
{
	TupstoreSpillBuf b;
	int64		before;

	tsb_begin(&b, EXEC_FLAG_BACKWARD | EXEC_FLAG_REWIND, 2, 100);
	tsb_put(&b, 4000);
	for (int p = 0; p < 2; p++)
		(void) tsb_read(&b, p, true, 4000);
	(void) tsb_read(&b, 0, false, 4000);
	(void) tsb_read(&b, 0, true, 4000);
	(void) tsb_read(&b, 1, false, skip1);
	before = pgBufferUsage.temp_blks_read;
	for (int64 i = 0; i < steps; i++)
	{
		(void) tsb_read(&b, nptrs > 1 ? 0 : 1, false, 1);
		if (nptrs > 1)
			(void) tsb_read(&b, 1, false, 1);
	}
	before = pgBufferUsage.temp_blks_read - before;
	*blocks = tsb_blocks(&b);
	return tsb_end(&b) ? before : PG_INT64_MAX;
}

/*
 * A pointer walking back alone reads each block it passes once.  Two
 * pointers walking back in turn read hardly more than both alone.  A row
 * that spans two blocks leaves the hold on the later one, so the other
 * pointer may take the buffer of the earlier one, which is then read again.
 */
static bool
check_backward_pointers_in_turn(void)
{
	int64		blocks;
	int64		alone = backward_reads(1, 1500, 1500, &blocks);
	int64		alone0 = backward_reads(1, 0, 1500, &blocks);
	int64		span = (1500 * blocks + 3999) / 4000 + 1;

	return alone <= span && alone0 <= span &&
		backward_reads(2, 1500, 1500, &blocks) <= alone + alone0 + 3 &&
		backward_reads(2, 30, 1500, &blocks) <= 2 * span + 2 &&
		backward_reads(2, 0, 1500, &blocks) <= alone0 + 2;
}

/*
 * Rows wider than two blocks, read forward by two pointers in turn, read no
 * more blocks than each alone
 */
static bool
check_wide_rows_in_turn(void)
{
	int64		alone[2] = {0, 0};
	int64		both;

	for (int p = 0; p < 3; p++)
	{
		TupstoreSpillBuf b;
		int64		before;
		int64		n;

		tsb_begin(&b, EXEC_FLAG_REWIND, 2, 20000);
		tsb_put(&b, 300);
		(void) tsb_read(&b, 1, true, 100);
		before = pgBufferUsage.temp_blks_read;
		for (int i = 0; i < 100; i++)
		{
			if (p != 1)
				(void) tsb_read(&b, 0, true, 1);
			if (p != 0)
				(void) tsb_read(&b, 1, true, 1);
		}
		n = pgBufferUsage.temp_blks_read - before;
		if (!tsb_end(&b))
			return false;
		if (p < 2)
			alone[p] = n;
		else
			both = n;
	}
	return both <= alone[0] + alone[1] + 2;
}

/*
 * Turning back and forth at each row over a stretch that holds block
 * boundaries reads nothing: the block left is still in its buffer
 */
static bool
check_lone_reader_turns_read_nothing(void)
{
	TupstoreSpillBuf b;
	int64		reads = 0;

	tsb_begin(&b, EXEC_FLAG_BACKWARD | EXEC_FLAG_REWIND, 1, 100);
	tsb_put(&b, 4000);
	(void) tsb_read(&b, 0, true, 4000);
	(void) tsb_read(&b, 0, false, 3000);

	/* Rows 1000 to 1199 span several block boundaries */
	for (int64 r = 0; r < 200; r++)
	{
		(void) tsb_read(&b, 0, true, 1);
		for (int i = 0; i < 25; i++)
		{
			reads += tsb_read_cost(&b, 0, false, 1);
			reads += tsb_read_cost(&b, 0, true, 1);
		}
	}
	return tsb_end(&b) && reads == 0;
}

/*
 * 300 pointers read in turn as rows are added.  Then, with one resting in
 * each block, visiting them out of block order reads at most three blocks,
 * for the next rows that fall in a block no pointer rests in.
 */
static bool
check_many_pointers_keep_blocks(void)
{
	TupstoreSpillBuf b;
	int64		reads;

	tsb_begin(&b, EXEC_FLAG_REWIND, 300, 100);
	for (int64 i = 0; i < 3000; i++)
	{
		tsb_put(&b, 1);
		(void) tsb_read(&b, i % 300, true, 1 + i % 7);
	}
	for (int p = 0; p < 300; p++)
		(void) tsb_read(&b, p, true, 3000);
	if (!tsb_end(&b))
		return false;

	/* Rows of 100 bytes, about 70 a block: pointer p rests in block p */
	tsb_begin(&b, EXEC_FLAG_REWIND, 300, 100);
	tsb_put(&b, 300 * 70);
	for (int p = 0; p < 300; p++)
		(void) tsb_read(&b, p, true, (int64) p * 70 + 1);
	reads = 0;
	for (int p = 0; p < 300; p++)
		reads += tsb_read_cost(&b, p * 97 % 300, true, 1);
	return tsb_end(&b) && reads <= 3;
}

/*
 * Without holds a file's pool stays at one buffer more than
 * temp_file_extra_buffers, or at the limit BufFileLimitBuffers() set.  Each
 * held block adds a buffer that is not reused.  A block held twice stays held
 * after one BufFileUnholdBlock().
 */
static bool
check_pool_follows_holds(void)
{
	MemoryContext cxt = AllocSetContextCreate(CurrentMemoryContext,
											  "test_spill pool",
											  ALLOCSET_DEFAULT_SIZES);
	MemoryContext oldcxt = MemoryContextSwitchTo(cxt);
	bool		ok = true;

	for (int c = 0; c < 3 && ok; c++)
	{
		int			extra = c == 0 ? 1 : 3;
		int			spare = c == 2 ? 1 : extra + 1;
		BufFile    *f = temp_file_with_extra(extra);
		char		blk[BLCKSZ];
		int64		base;
		int64		reads = 0;

		/* Whole blocks take no buffer */
		memset(blk, 'a', BLCKSZ);
		for (int i = 0; i < 40; i++)
			BufFileWrite(f, blk, BLCKSZ);
		base = context_used(cxt);
		if (c == 2)
			BufFileLimitBuffers(f, 1);

		for (int i = 0; i < 40; i++)
			(void) read_in_block(f, i);
		ok = pool_buffers(cxt, base) == spare;

		/* Hold five blocks, block 0 twice, and pass over the rest */
		for (int i = 0; i < 20; i += 4)
		{
			(void) read_in_block(f, i);
			ok = ok && BufFileHoldBlock(f, i);
		}
		ok = ok && BufFileHoldBlock(f, 0);
		for (int i = 20; i < 40; i++)
			(void) read_in_block(f, i);
		for (int i = 0; i < 20; i += 4)
			reads += read_in_block(f, i);
		ok = ok && reads == 0 && pool_buffers(cxt, base) == 5 + spare;

		/* One hold less each: only block 0 is still held */
		for (int i = 0; i < 20; i += 4)
			BufFileUnholdBlock(f, i);
		for (int i = 20; i < 40; i++)
			(void) read_in_block(f, i);
		ok = ok && read_in_block(f, 0) == 0 && read_in_block(f, 4) == 1 &&
			pool_buffers(cxt, base) == 5 + spare;
		BufFileClose(f);
	}
	MemoryContextSwitchTo(oldcxt);
	MemoryContextDelete(cxt);
	return ok;
}

/*
 * BufFileLimitBuffers() on five held and four other buffers frees unheld
 * ones from the end of the pool until one is left, stopping at a held
 * buffer.  The held blocks keep their buffers.
 */
static bool
check_limit_keeps_held(void)
{
	MemoryContext cxt = AllocSetContextCreate(CurrentMemoryContext,
											  "test_spill limit held",
											  ALLOCSET_DEFAULT_SIZES);
	MemoryContext oldcxt = MemoryContextSwitchTo(cxt);
	bool		ok = true;

	for (int c = 0; c < 2 && ok; c++)
	{
		BufFile    *f = temp_file_with_extra(3);
		char		blk[BLCKSZ];
		int64		base;
		int64		reads = 0;

		memset(blk, 'a', BLCKSZ);
		for (int i = 0; i < 40; i++)
			BufFileWrite(f, blk, BLCKSZ);
		base = context_used(cxt);

		/*
		 * With c = 1 the pool has four buffers before the holds, so three
		 * unheld ones end up in front of held ones, out of the limit's reach.
		 */
		for (int i = 20; i < 40 && c == 1; i++)
			(void) read_in_block(f, i);
		for (int i = 0; i < 20; i += 4)
		{
			(void) read_in_block(f, i);
			ok = ok && BufFileHoldBlock(f, i);
		}
		for (int i = 20; i < 40; i++)
			(void) read_in_block(f, i);
		ok = ok && pool_buffers(cxt, base) == 9;

		BufFileLimitBuffers(f, 1);
		ok = ok && pool_buffers(cxt, base) == 6 + 2 * c;
		for (int i = 20; i < 40; i++)
			(void) read_in_block(f, i);
		for (int i = 0; i < 20; i += 4)
			reads += read_in_block(f, i);
		ok = ok && reads == 0 && pool_buffers(cxt, base) == 6 + 2 * c;
		BufFileClose(f);
	}
	MemoryContextSwitchTo(oldcxt);
	MemoryContextDelete(cxt);
	return ok;
}

/*
 * Truncation drops every hold on the blocks it removes, also a double hold.
 * Holding as many other blocks then adds no buffer, and one more adds one.
 */
static bool
check_truncate_drops_holds(void)
{
	MemoryContext cxt = AllocSetContextCreate(CurrentMemoryContext,
											  "test_spill cut held",
											  ALLOCSET_DEFAULT_SIZES);
	MemoryContext oldcxt = MemoryContextSwitchTo(cxt);
	BufFile    *f = temp_file_with_extra(1);
	char		blk[BLCKSZ];
	int64		base;
	int64		reads = 0;
	bool		ok = true;

	memset(blk, 'a', BLCKSZ);
	for (int i = 0; i < 40; i++)
		BufFileWrite(f, blk, BLCKSZ);
	base = context_used(cxt);

	/* Hold blocks 0, 4, 8, 12 and 16, the last twice: seven buffers */
	for (int i = 0; i < 20; i += 4)
	{
		(void) read_in_block(f, i);
		ok = ok && BufFileHoldBlock(f, i);
	}
	ok = ok && BufFileHoldBlock(f, 16);
	for (int i = 20; i < 40; i++)
		(void) read_in_block(f, i);
	ok = ok && pool_buffers(cxt, base) == 7;

	/* The cut drops blocks 12 and 16; two others take their place */
	BufFileTruncatePos(f, 10 * BLCKSZ);
	for (int i = 1; i < 3; i++)
	{
		(void) read_in_block(f, i);
		ok = ok && BufFileHoldBlock(f, i);
	}
	for (int i = 5; i < 8; i++)
		(void) read_in_block(f, i);
	ok = ok && pool_buffers(cxt, base) == 7;

	/* A sixth held block adds a buffer, and all six are still in theirs */
	(void) read_in_block(f, 3);
	ok = ok && BufFileHoldBlock(f, 3);
	(void) read_in_block(f, 5);
	for (int i = 0; i < 5; i++)
		reads += read_in_block(f, i);
	reads += read_in_block(f, 8);
	ok = ok && reads == 0 && pool_buffers(cxt, base) == 8;
	BufFileClose(f);
	MemoryContextSwitchTo(oldcxt);
	MemoryContextDelete(cxt);
	return ok;
}

/*
 * A walk over many blocks with stones steps on two buffers and leaves the
 * other unheld buffers alone, where the least recently used rule alone
 * would push them all out
 */
static bool
check_walk_spares_buffers(void)
{
	int64		reread[2];

	for (int stones = 0; stones < 2; stones++)
	{
		BufFile    *f = temp_file_with_extra(8);
		char		blk[BLCKSZ];
		int64		before;

		if (stones)
			BufFileUseSteppingStones(f);
		memset(blk, 'a', BLCKSZ);
		for (int i = 0; i < 40; i++)
			BufFileWrite(f, blk, BLCKSZ);
		for (int i = 0; i < 6; i++)
		{
			BufFileSeekBlock(f, i * 2);
			BufFileReadExact(f, blk, 100);
		}
		BufFileSeekBlock(f, 20);
		for (int i = 0; i < 19 * BLCKSZ / 1000; i++)
			BufFileReadExact(f, blk, 1000);
		before = pgBufferUsage.temp_blks_read;
		for (int i = 0; i < 6; i++)
		{
			BufFileSeekBlock(f, i * 2);
			BufFileReadExact(f, blk, 100);
		}
		reread[stones] = pgBufferUsage.temp_blks_read - before;
		BufFileClose(f);
	}
	return reread[0] == 6 && reread[1] == 0;
}

/* In walk_rereads(): BufFileStartWalk() for a position that held 'blk' */
#define START_WALK(blk)	(-(blk) - 2)

/*
 * Blocks read at the start of each block of 'check', after reads at the start
 * of each block of 'walk', on a file of 40 whole blocks with 'extra' extra
 * buffers.  In 'walk', -1 is BufFileStartWalk() for a position that held no
 * block, and START_WALK() for one that did.
 */
static int64
walk_rereads(int extra, bool stones, const int *walk, int nwalk,
			 const int *check, int ncheck)
{
	BufFile    *f = temp_file_with_extra(extra);
	char		blk[BLCKSZ];
	int64		reads = 0;

	if (stones)
		BufFileUseSteppingStones(f);
	memset(blk, 'a', BLCKSZ);
	for (int i = 0; i < 40; i++)
		BufFileWrite(f, blk, BLCKSZ);
	for (int i = 0; i < nwalk; i++)
	{
		if (walk[i] < 0)
			BufFileStartWalk(f, -walk[i] - 2);
		else
			(void) read_in_block(f, walk[i]);
	}
	for (int i = 0; i < ncheck; i++)
		reads += read_in_block(f, check[i]);
	BufFileClose(f);
	return reads;
}

/*
 * A walk passing a block found in another buffer keeps two stones, so it
 * still spares the other buffers
 */
static bool
check_walk_passes_borrowed_block(void)
{
	int			spares[] = {0, 2, 4, 6, 8, 25};
	int			walk[6 + 19];

	for (int i = 0; i < 6; i++)
		walk[i] = spares[i];
	for (int i = 0; i < 19; i++)
		walk[6 + i] = 20 + i;
	return walk_rereads(8, false, walk, lengthof(walk), spares, 6) == 6 &&
		walk_rereads(8, true, walk, lengthof(walk), spares, 6) == 0;
}

/* A walk backward over many blocks spares the other buffers too */
static bool
check_backward_walk_spares_buffers(void)
{
	int			spares[] = {0, 2, 4, 6, 8, 10};
	int			walk[6 + 19];

	for (int i = 0; i < 6; i++)
		walk[i] = spares[i];
	for (int i = 0; i < 19; i++)
		walk[6 + i] = 38 - i;
	return walk_rereads(8, false, walk, lengthof(walk), spares, 6) == 6 &&
		walk_rereads(8, true, walk, lengthof(walk), spares, 6) == 0;
}

/* Stepping back onto a stone makes it newest, so the next miss spares it */
static bool
check_walk_steps_back(void)
{
	int			walk[] = {21, 22, 21, 20};
	int			check[] = {21};

	return walk_rereads(2, true, walk, lengthof(walk), check, 1) == 0;
}

/*
 * A jump leaves the block it was on in the cache and takes the stone that
 * remains.  The next step has only the stone it is on, so it takes the least
 * recently used buffer of the cache.
 */
static bool
check_jump_takes_remaining_stone(void)
{
	int			jump[] = {20, 21, 22, 30};
	int			left[] = {22};
	int			taken[] = {21};
	int			after[] = {0, 2, 20, 21, 22, 30, 31};
	int			kept[] = {2, 22};
	int			oldest[] = {0};

	return walk_rereads(3, true, jump, lengthof(jump), left, 1) == 0 &&
		walk_rereads(3, true, jump, lengthof(jump), taken, 1) == 1 &&
		walk_rereads(3, false, jump, lengthof(jump), taken, 1) == 0 &&
		walk_rereads(3, true, after, lengthof(after), kept, 2) == 0 &&
		walk_rereads(3, true, after, lengthof(after), oldest, 1) == 1;
}

/* A jump onto a block found in the cache passes it: it is no stone then */
static bool
check_jump_hit_is_borrowed(void)
{
	int			walk[] = {0, 5, 9, 5, 6, 7};
	int			check[] = {5};

	return walk_rereads(3, true, walk, lengthof(walk), check, 1) == 0;
}

/*
 * A walk started for a position that held a block has that block as its
 * own, even though it was in a buffer already, and so takes one buffer from
 * the cache before it reuses its own; a walk started for a position that
 * held none takes two
 */
static bool
check_new_walk_starts_own(void)
{
	int			own[] = {10, 5, 0, START_WALK(10), 10, 11, 12};
	int			none[] = {10, 5, 0, -1, 10, 11, 12};
	int			check[] = {5};

	return walk_rereads(3, true, own, lengthof(own), check, 1) == 0 &&
		walk_rereads(3, true, none, lengthof(none), check, 1) == 1 &&
		walk_rereads(3, false, own, lengthof(own), check, 1) == 1;
}

/*
 * BufFileStartWalk() leaves the old walk's stones in the cache: the new
 * walk's miss does not take one, as a jump of the old walk would
 */
static bool
check_new_walk_spares_stones(void)
{
	int64		reads[2];

	for (int start = 0; start < 2; start++)
	{
		BufFile    *f = temp_file_with_extra(3);
		char		blk[BLCKSZ];

		BufFileUseSteppingStones(f);
		memset(blk, 'a', BLCKSZ);
		for (int i = 0; i < 40; i++)
			BufFileWrite(f, blk, BLCKSZ);
		(void) read_in_block(f, 0);
		(void) read_in_block(f, 20);
		(void) read_in_block(f, 21);
		BufFileSeekBlock(f, 30);
		if (start)
			BufFileStartWalk(f, -1);
		BufFileWrite(f, blk, 100);
		reads[start] = read_in_block(f, 20);
		BufFileClose(f);
	}
	return reads[0] == 1 && reads[1] == 0;
}

/*
 * Whole blocks read or written straight from the file move the walk too.  A
 * read away from the walk is a jump, which leaves the block it was on in the
 * cache; a write next to it is a step, after which that block is still a
 * stone and is reused.  Either way the next miss reuses the older stone.
 */
static bool
check_direct_blocks_move_walk(void)
{
	int64		reads[2];

	for (int write = 0; write < 2; write++)
	{
		BufFile    *f = temp_file_with_extra(3);
		char		blk[BLCKSZ];

		BufFileUseSteppingStones(f);
		memset(blk, 'a', BLCKSZ);
		for (int i = 0; i < 40; i++)
			BufFileWrite(f, blk, BLCKSZ);
		(void) read_in_block(f, 0);
		(void) read_in_block(f, 20);
		(void) read_in_block(f, 21);
		BufFileSeekBlock(f, write ? 22 : 30);
		if (write)
			BufFileWrite(f, blk, BLCKSZ);
		else
			BufFileReadExact(f, blk, BLCKSZ);
		(void) read_in_block(f, write ? 23 : 31);
		(void) read_in_block(f, write ? 24 : 32);
		reads[write] = read_in_block(f, 21);
		reads[write] += 2 * read_in_block(f, 20);
		BufFileClose(f);
	}
	return reads[0] == 2 && reads[1] == 3;
}

/*
 * A whole block written straight to the file over the older stone leaves
 * the walk on it as the newest, so the next miss reuses the other one
 */
static bool
check_direct_write_onto_stone(void)
{
	BufFile    *f = temp_file_with_extra(2);
	char		blk[BLCKSZ];
	int64		reads;

	BufFileUseSteppingStones(f);
	memset(blk, 'a', BLCKSZ);
	for (int i = 0; i < 40; i++)
		BufFileWrite(f, blk, BLCKSZ);
	(void) read_in_block(f, 5);
	(void) read_in_block(f, 20);
	(void) read_in_block(f, 21);
	BufFileSeekBlock(f, 20);
	BufFileWrite(f, blk, BLCKSZ);

	/* a hold elsewhere checks the pool's invariants */
	if (!BufFileHoldBlock(f, 5))
		return false;
	BufFileUnholdBlock(f, 5);
	(void) read_in_block(f, 19);
	reads = read_in_block(f, 20);
	reads += 2 * read_in_block(f, 21);
	BufFileClose(f);
	return reads == 2;
}

/*
 * A walk on stones in a file limited to one buffer has only the block it is
 * in, and with the default two buffers the block before it as well
 */
static bool
check_walk_on_few_buffers(void)
{
	int64		reads[2];

	for (int two = 0; two < 2; two++)
	{
		BufFile    *f = temp_file_with_extra(1);
		char		blk[BLCKSZ];

		BufFileUseSteppingStones(f);
		if (!two)
			BufFileLimitBuffers(f, 1);
		memset(blk, 'a', BLCKSZ);
		for (int i = 0; i < 40; i++)
			BufFileWrite(f, blk, BLCKSZ);
		reads[two] = 0;
		for (int i = 0; i < 20; i++)
			reads[two] += read_in_block(f, i);
		reads[two] += read_in_block(f, 18);
		reads[two] += read_in_block(f, 19);
		BufFileClose(f);
	}
	return reads[0] == 22 && reads[1] == 20;
}

/*
 * Twelve blocks, with positions at rest in blocks 1, 5 and 8, a write
 * position in block 11 and two extra buffers.  The position in block 1
 * starts to move: it takes one buffer from the cache, passes the file up to
 * block 10 on its two stones, jumps back to block 2 and steps on.
 */
static bool
check_walk_among_held_blocks(void)
{
	static const int rest[] = {1, 8, 11};
	static const int walk[] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 2, 3};
	static const int cost[] = {0, 1, 1, 0, 0, 1, 1, 0, 1, 1, 1, 1};
	BufFile    *f = temp_file_with_extra(2);
	char		blk[BLCKSZ];
	bool		ok = true;

	BufFileUseSteppingStones(f);
	memset(blk, 'a', BLCKSZ);
	for (int i = 0; i < 12; i++)
		BufFileWrite(f, blk, BLCKSZ);

	/* Block 7 is in the cache, the oldest there */
	(void) read_in_block(f, 7);
	for (int i = 0; i < lengthof(rest); i++)
	{
		(void) read_in_block(f, rest[i]);
		ok = BufFileHoldBlock(f, rest[i]) && ok;
	}

	/* A position that came from block 4 stops in block 5 */
	BufFileStartWalk(f, -1);
	(void) read_in_block(f, 4);
	(void) read_in_block(f, 5);
	ok = BufFileRestBlock(f) == 5 && BufFileHoldBlock(f, 5) && ok;

	/* The one in block 1 takes over; blocks 7 and then 4 give way to it */
	BufFileUnholdBlock(f, 1);
	BufFileSeekBlock(f, 1);
	BufFileStartWalk(f, 1);
	for (int i = 0; i < lengthof(walk); i++)
		ok = read_in_block(f, walk[i]) == cost[i] && ok;

	/* The jump left block 10 in the cache */
	ok = read_in_block(f, 10) == 0 && read_in_block(f, 4) == 1 && ok;
	BufFileClose(f);
	return ok;
}

/*
 * A model of the pool, as the NOTES in buffile.c describe it: the blocks in
 * buffers, their holds and order of use, and the walk with its stones
 */
#define PM_MAXBUFS	64

typedef struct PoolModel
{
	int			nbufs;
	int			nheld;
	int			maxunheld;
	bool		use_stones;
	int64		blk[PM_MAXBUFS];
	int			holds[PM_MAXBUFS];
	bool		dirty[PM_MAXBUFS];
	uint64		lastuse[PM_MAXBUFS];
	uint64		usecount;
	int64		walkblk;
	int			nstones;
	int64		stones[2];
} PoolModel;

static int
pm_find(PoolModel *m, int64 blk)
{
	for (int i = 0; i < m->nbufs; i++)
	{
		if (m->blk[i] == blk)
			return i;
	}
	return -1;
}

static bool
pm_is_stone(PoolModel *m, int64 blk)
{
	return (m->nstones > 0 && m->stones[0] == blk) ||
		(m->nstones > 1 && m->stones[1] == blk);
}

static void
pm_drop_stone(PoolModel *m, int64 blk)
{
	if (m->nstones > 0 && m->stones[0] == blk)
		m->stones[0] = m->stones[1];
	else if (!(m->nstones > 1 && m->stones[1] == blk))
		return;
	m->nstones--;
}

/* Leave block 'blk' in the cache as the most recently used, if it is a stone */
static void
pm_release_stone(PoolModel *m, int64 blk)
{
	if (pm_is_stone(m, blk))
	{
		pm_drop_stone(m, blk);
		m->lastuse[pm_find(m, blk)] = ++m->usecount;
	}
}

/* Read or write in block 'blk'; returns the blocks read and written */
static void
pm_access(PoolModel *m, int64 blk, bool write, int *nread, int *nwritten)
{
	int			i = pm_find(m, blk);
	int64		from = m->walkblk;

	*nread = *nwritten = 0;
	if (blk < from - 1 || blk > from + 1)
		pm_release_stone(m, from);
	if (i < 0)
	{
		if (m->nstones > 0 && m->stones[0] != from)
			i = pm_find(m, m->stones[0]);
		else if (m->nstones > 1)
			i = pm_find(m, m->stones[1]);
		else if (m->nbufs < m->nheld + m->maxunheld)
		{
			i = m->nbufs++;
			m->blk[i] = -1;
			m->dirty[i] = false;
			m->holds[i] = 0;
		}
		else
		{
			int			cache = -1;
			int			own = -1;

			/* the only stone left is the block the walk is on */
			for (int j = 0; j < m->nbufs; j++)
			{
				if (m->holds[j] > 0)
					continue;
				if (pm_is_stone(m, m->blk[j]))
					own = j;
				else if (cache < 0 || m->lastuse[j] < m->lastuse[cache])
					cache = j;
			}
			i = cache >= 0 ? cache : own;
		}
		if (m->dirty[i])
			*nwritten = 1;
		pm_drop_stone(m, m->blk[i]);
		m->blk[i] = blk;
		m->dirty[i] = false;
		if (!write)
			*nread = 1;
		if (m->use_stones)
			m->stones[m->nstones++] = blk;
	}
	else if (blk != from && pm_is_stone(m, blk))
	{
		pm_drop_stone(m, blk);
		m->stones[m->nstones++] = blk;
	}
	m->walkblk = blk;
	m->lastuse[i] = ++m->usecount;
	if (write)
		m->dirty[i] = true;
}

static bool
pm_hold(PoolModel *m, int64 blk)
{
	int			i = pm_find(m, blk);

	if (i < 0)
		return false;
	if (m->holds[i]++ == 0)
		m->nheld++;
	pm_drop_stone(m, blk);
	return true;
}

static void
pm_unhold(PoolModel *m, int64 blk)
{
	int			i = pm_find(m, blk);

	if (--m->holds[i] == 0)
	{
		m->nheld--;
		m->lastuse[i] = ++m->usecount;
	}
}

static void
pm_start_walk(PoolModel *m, int64 blk, bool own)
{
	int			i = pm_find(m, blk);

	while (m->nstones > 0)
		pm_release_stone(m, m->stones[0]);
	m->walkblk = blk;
	if (own && m->use_stones && i >= 0 && m->holds[i] == 0)
		m->stones[m->nstones++] = blk;
}

/*
 * Random reads and writes within blocks, holds and changes of the position
 * that moves read and write the blocks the model does, and leave the pool
 * at the model's size
 */
static bool
pool_follows_model(uint64 seed, int extra, bool use_stones)
{
#define PM_BLOCKS	48
#define PM_HOLDS	8
	MemoryContext cxt = AllocSetContextCreate(CurrentMemoryContext,
											  "test_spill model",
											  ALLOCSET_DEFAULT_SIZES);
	MemoryContext oldcxt = MemoryContextSwitchTo(cxt);
	BufFile    *f = temp_file_with_extra(extra);
	PoolModel	m;
	pg_prng_state rng;
	char		blk[BLCKSZ];
	int64		held[PM_HOLDS];
	int			nheld = 0;
	int64		base;
	bool		ok = true;

	memset(&m, 0, sizeof(m));
	m.maxunheld = extra + 1;
	m.use_stones = use_stones;
	pg_prng_seed(&rng, seed);
	if (use_stones)
		BufFileUseSteppingStones(f);
	memset(blk, 'a', BLCKSZ);
	for (int i = 0; i < PM_BLOCKS; i++)
		BufFileWrite(f, blk, BLCKSZ);
	m.walkblk = PM_BLOCKS - 1;
	base = context_used(cxt);

	for (int op = 0; op < 3000 && ok; op++)
	{
		int			c = (int) pg_prng_uint64_range(&rng, 0, 99);
		int64		r0 = pgBufferUsage.temp_blks_read;
		int64		w0 = pgBufferUsage.temp_blks_written;
		int			nread = 0;
		int			nwritten = 0;

		if (c < 80)
		{
			/* next to the walk, where it is, where it has been, or anywhere */
			int			d = (int) pg_prng_uint64_range(&rng, 0, 9);
			int64		b = m.walkblk;
			bool		write = c < 20;

			if (d < 5)
				b += d < 3 ? 1 : -1;
			else if (d < 7 && m.nbufs > 0)
				b = m.blk[pg_prng_uint64_range(&rng, 0, m.nbufs - 1)];
			else if (d < 9)
				b = (int64) pg_prng_uint64_range(&rng, 0, PM_BLOCKS - 1);
			b = Min(Max(b, 0), PM_BLOCKS - 1);

			BufFileSeekBlock(f, b);
			if (write)
				BufFileWrite(f, blk, 100);
			else
				BufFileReadExact(f, blk, 100);
			pm_access(&m, b, write, &nread, &nwritten);
		}
		else if (c < 88 && nheld < PM_HOLDS)
		{
			int64		b = (int64) pg_prng_uint64_range(&rng, 0,
														 PM_BLOCKS - 1);
			bool		got;

			if (c < 84)
				b = BufFileRestBlock(f);
			got = BufFileHoldBlock(f, b);
			ok = got == pm_hold(&m, b);
			if (got)
				held[nheld++] = b;
		}
		else if (c < 94 && nheld > 0)
		{
			/* give up a hold, half the time to move on from there */
			int			k = (int) pg_prng_uint64_range(&rng, 0, nheld - 1);
			int64		b = held[k];

			held[k] = held[--nheld];
			BufFileUnholdBlock(f, b);
			pm_unhold(&m, b);
			if (c < 91)
			{
				BufFileSeekBlock(f, b);
				BufFileStartWalk(f, b);
				pm_start_walk(&m, b, true);
			}
		}
		else
		{
			int64		b = (int64) pg_prng_uint64_range(&rng, 0,
														 PM_BLOCKS - 1);

			BufFileSeekBlock(f, b);
			BufFileStartWalk(f, -1);
			pm_start_walk(&m, b, false);
		}
		ok = ok && pgBufferUsage.temp_blks_read - r0 == nread &&
			pgBufferUsage.temp_blks_written - w0 == nwritten;
	}
	ok = ok && pool_buffers(cxt, base) == m.nbufs;
	BufFileClose(f);
	MemoryContextSwitchTo(oldcxt);
	MemoryContextDelete(cxt);
	return ok;
}

static bool
check_pool_follows_model(void)
{
	static const int extras[] = {1, 2, 16};

	for (int e = 0; e < lengthof(extras); e++)
	{
		for (uint64 seed = 1; seed <= 4; seed++)
		{
			if (!pool_follows_model(seed, extras[e], false) ||
				!pool_follows_model(seed, extras[e], true))
				return false;
		}
	}
	return true;
}

/*
 * Reads of two blocks each, starting mid-block, pass the whole block between
 * straight from the file, and still walk on stones
 */
static bool
check_wide_walk_spares_buffers(void)
{
	int64		reread[2];

	for (int stones = 0; stones < 2; stones++)
	{
		BufFile    *f = temp_file_with_extra(8);
		char	   *data = palloc0(2 * BLCKSZ);
		int64		pos;
		int64		before;

		if (stones)
			BufFileUseSteppingStones(f);
		for (int i = 0; i < 20; i++)
			BufFileWrite(f, data, 2 * BLCKSZ);
		for (int i = 0; i < 6; i++)
			(void) read_in_block(f, i * 2);
		pos = 20 * (int64) BLCKSZ + BLCKSZ / 2;
		for (int i = 0; i < 8; i++)
		{
			BufFileSeekPos(f, pos, SEEK_SET);
			BufFileReadExact(f, data, 2 * BLCKSZ);
			pos += 2 * BLCKSZ;
		}
		before = pgBufferUsage.temp_blks_read;
		for (int i = 0; i < 6; i++)
			(void) read_in_block(f, i * 2);
		reread[stones] = pgBufferUsage.temp_blks_read - before;
		BufFileClose(f);
		pfree(data);
	}
	return reread[0] == 6 && reread[1] == 0;
}

/*
 * A store of 4000 rows per 8kB of block size, made with 'extra' buffers,
 * using stones if asked
 */
static void
tsb_fill_with_extra(TupstoreSpillBuf *b, int eflags, int nptrs, int extra, bool stones)
{
	int			nestlevel = NewGUCNestLevel();
	char		val[12];

	snprintf(val, sizeof(val), "%d", extra);
	(void) set_config_option("temp_file_extra_buffers", val, PGC_USERSET,
							 PGC_S_SESSION, GUC_ACTION_SAVE, true, 0, false);
	tsb_begin(b, eflags, nptrs, 100);
	if (stones)
		tuplestore_use_stepping_stones(b->ts);
	tsb_put(b, 4000 * Max(BLCKSZ / 8192, 1));
	AtEOXact_GUC(true, nestlevel);
}

/* A row about the middle of block 'blk' */
static int64
tsb_row_in_block(TupstoreSpillBuf *b, int64 blk)
{
	bool		used_disk;
	int64		size;

	tuplestore_get_stats(b->ts, &used_disk, &size);
	/* The data file alone, without any index */
	size -= tsb_index_size(b);
	return (2 * blk + 1) * BLCKSZ * b->nextkey / (2 * size);
}

/*
 * With tuplestore_use_stepping_stones(), as WindowAgg asks, a pointer
 * walking twenty blocks leaves the blocks another pointer visited in their
 * buffers
 */
static bool
check_store_walk_spares_blocks(void)
{
	int64		reread[3];
	bool		ok = true;

	/* 2: stones asked for once the store has spilled */
	for (int stones = 0; stones < 3; stones++)
	{
		TupstoreSpillBuf b;

		tsb_fill_with_extra(&b, EXEC_FLAG_BACKWARD | EXEC_FLAG_REWIND, 2, 8,
							stones == 1);
		if (stones == 2)
			tuplestore_use_stepping_stones(b.ts);
		for (int blk = 2; blk <= 10; blk += 2)
		{
			tsb_seek(&b, 1, tsb_row_in_block(&b, blk));
			(void) tsb_read(&b, 1, true, 1);
		}
		tsb_seek(&b, 0, tsb_row_in_block(&b, 20));
		(void) tsb_read(&b, 0, true, tsb_row_in_block(&b, 40) -
						tsb_row_in_block(&b, 20));
		reread[stones] = 0;
		for (int blk = 2; blk < 10; blk += 2)
		{
			tsb_seek(&b, 1, tsb_row_in_block(&b, blk));
			reread[stones] += tsb_read_cost(&b, 1, true, 1);
		}
		ok = tsb_end(&b) && ok;
	}
	return ok && reread[0] == 4 && reread[1] == 0 && reread[2] == 0;
}

/*
 * Without stones, as for Material, a pointer restored to a mark ten blocks
 * back finds them all in buffers; with stones it reads them again, but for
 * the one its walk ended in
 */
static bool
check_store_restore_keeps_blocks(void)
{
	int64		reread[2];
	bool		ok = true;

	for (int stones = 0; stones < 2; stones++)
	{
		TupstoreSpillBuf b;
		int64		rows;

		tsb_fill_with_extra(&b, EXEC_FLAG_REWIND, 2, 16, stones);
		rows = tsb_row_in_block(&b, 30) - tsb_row_in_block(&b, 20);
		tsb_seek(&b, 0, tsb_row_in_block(&b, 20));
		tsb_copy(&b, 0, 1);
		(void) tsb_read(&b, 0, true, rows);
		tsb_copy(&b, 1, 0);
		reread[stones] = tsb_read_cost(&b, 0, true, rows);
		ok = tsb_end(&b) && ok;
	}
	return ok && reread[0] == 0 && reread[1] == 9;
}

/*
 * A pointer reading alone keeps the block it is in and the one it left last
 * in buffers, and not the one it started in
 */
static bool
check_lone_reader_leaves_blocks(void)
{
	TupstoreSpillBuf b;
	int64		back;
	int64		first;

	tsb_begin(&b, EXEC_FLAG_BACKWARD | EXEC_FLAG_REWIND, 1, 100);
	tsb_put(&b, 4000);
	(void) tsb_read(&b, 0, true, 2000);
	back = tsb_read_cost(&b, 0, false, 60);
	tuplestore_rescan(b.ts);
	b.pos[0] = 0;
	b.eof[0] = false;
	first = tsb_read_cost(&b, 0, true, 1);
	return tsb_end(&b) && back == 0 && first == 1;
}

/*
 * Memory a store of 'nptrs' pointers uses beyond an empty one.  Pointers 1
 * and up rest 400 rows apart.  Pointer 0 reads the whole file, and with
 * 'back' it also reads it backward and seeks around.  *grown is what pointer
 * 0 added after its first 200 rows.  -1 on a wrong row.
 */
static int64
store_memory(int nptrs, bool back, int64 *grown)
{
	MemoryContext cxt = AllocSetContextCreate(CurrentMemoryContext,
											  "test_spill store",
											  ALLOCSET_DEFAULT_SIZES);
	MemoryContext oldcxt = MemoryContextSwitchTo(cxt);
	int			eflags = EXEC_FLAG_REWIND | (back ? EXEC_FLAG_BACKWARD : 0);
	TupstoreSpillBuf b;
	int64		before;
	int64		empty;
	int64		used;
	void	   *arr;

	tsb_begin(&b, eflags, nptrs, 100);
	empty = context_used(cxt);
	(void) tsb_end(&b);
	MemoryContextReset(cxt);

	/* An empty store's array of tuples, which a spilled store has freed */
	used = context_used(cxt);
	arr = palloc(Max(16384, ALLOCSET_SEPARATE_THRESHOLD + sizeof(void *)));
	empty -= context_used(cxt) - used;
	pfree(arr);

	tsb_begin(&b, eflags, nptrs, 100);
	tsb_put(&b, 2000);
	for (int p = 1; p < nptrs; p++)
		(void) tsb_read(&b, p, true, 400 * p);
	(void) tsb_read(&b, 0, true, 200);
	before = context_used(cxt);
	(void) tsb_read(&b, 0, true, 1800);
	if (back)
	{
		(void) tsb_read(&b, 0, false, 1900);
		for (int i = 0; i < 40; i++)
		{
			tsb_seek(&b, 0, (int64) (i * 13 % 40) * 50);
			(void) tsb_read(&b, 0, true, 1);
		}
	}
	used = context_used(cxt);
	*grown = used - before;
	if (!tsb_end(&b))
		used = -1;
	MemoryContextSwitchTo(oldcxt);
	MemoryContextDelete(cxt);
	return used < 0 ? -1 : used - empty;
}

/*
 * A store's data file pool has a buffer for each position resting in a block
 * of its own, the write end among them, one for the pointer that moves and
 * one more.  The index file, written only with backward scan, has a pool of
 * its own under the same rule, which can have no more buffers than the file
 * has blocks.  Neither grows as a pointer passes over the file, nor as it
 * then reads backward and seeks.
 */
static bool
check_store_pool_follows_pointers(void)
{
	for (int back = 0; back < 2; back++)
	{
		/* With backward scan, an index entry for each of 2000 rows and end */
		int64		idxblocks = back ?
			(2001 * (int64) sizeof(int64) + BLCKSZ - 1) / BLCKSZ : 0;
		int64		grown1;
		int64		grown5;
		int64		one = store_memory(1, back != 0, &grown1);
		int64		five = store_memory(5, back != 0, &grown5);

		if (one < 0 || five < 0 || grown1 >= BLCKSZ || grown5 >= BLCKSZ)
			return false;

		if (one / BLCKSZ != 3 + Min(idxblocks, 3) ||
			five / BLCKSZ != 7 + Min(idxblocks, 7))
			return false;
	}
	return true;
}

/*
 * Fifty short scans, each taking a pointer of its own, stop in a block of
 * their own and free their pointer.  Every scan reuses slot 1, and
 * the pool does not grow by the blocks they stopped in.
 */
static bool
check_freed_pointers_drop_holds(void)
{
	MemoryContext cxt = AllocSetContextCreate(CurrentMemoryContext,
											  "test_spill free",
											  ALLOCSET_DEFAULT_SIZES);
	MemoryContext oldcxt = MemoryContextSwitchTo(cxt);
	TupstoreSpillBuf b;
	int64		before;
	bool		ok = true;

	tsb_begin(&b, EXEC_FLAG_REWIND, 1, 100);
	tsb_put(&b, 4000);
	(void) tsb_read(&b, 0, true, 1);
	before = context_used(cxt);

	/* Rows of 100 bytes, about 70 a block: scan i stops in block i */
	for (int i = 0; i < 50 && ok; i++)
	{
		int			ptr = tuplestore_alloc_read_pointer(b.ts, EXEC_FLAG_REWIND);

		ok = ptr == 1;
		tuplestore_select_read_pointer(b.ts, ptr);
		tuplestore_rescan(b.ts);
		for (int64 k = 0; k <= (int64) i * 70 && ok; k++)
		{
			bool		isnull;

			ok = tuplestore_gettupleslot(b.ts, true, false, b.slot) &&
				DatumGetInt64(slot_getattr(b.slot, 1, &isnull)) == k &&
				!isnull;
		}
		tuplestore_free_read_pointer(b.ts, ptr);
	}
	/* Without backward scan only the data file, whose pool may fill */
	ok = ok && context_used(cxt) - before < 3 * BLCKSZ;
	ok = tsb_end(&b) && ok;
	MemoryContextSwitchTo(oldcxt);
	MemoryContextDelete(cxt);
	return ok;
}

/*
 * Pointers freed at rest and while active stay freed as rows are added, the
 * store is cleared and it spills again; then allocation reuses the lowest
 * freed slot first and the reused pointer, a copy of pointer 0, reads from
 * the start.  Only assertions in tuplestore.c catch a freed pointer that
 * comes back to life.
 */
static bool
check_freed_pointers_stay_freed(void)
{
	TupstoreSpillBuf b;
	bool		ok;
	bool		isnull;
	int			p1;
	int			p2;
	int			p3;

	tsb_begin(&b, EXEC_FLAG_REWIND, 3, 100);
	tsb_put(&b, 4000);
	(void) tsb_read(&b, 1, true, 2000);
	(void) tsb_read(&b, 2, true, 1000);
	tuplestore_free_read_pointer(b.ts, 1);
	tuplestore_free_read_pointer(b.ts, 2);
	b.active = 0;
	tsb_put(&b, 1000);
	tuplestore_clear(b.ts);
	b.nextkey = 0;
	b.pos[0] = 0;
	b.eof[0] = false;
	tsb_put(&b, 4000);

	p1 = tuplestore_alloc_read_pointer(b.ts, EXEC_FLAG_REWIND);
	p2 = tuplestore_alloc_read_pointer(b.ts, EXEC_FLAG_REWIND);
	p3 = tuplestore_alloc_read_pointer(b.ts, EXEC_FLAG_REWIND);
	ok = p1 == 1 && p2 == 2 && p3 == 3;

	tuplestore_select_read_pointer(b.ts, p2);
	for (int64 k = 0; k < 100 && ok; k++)
		ok = tuplestore_gettupleslot(b.ts, true, false, b.slot) &&
			DatumGetInt64(slot_getattr(b.slot, 1, &isnull)) == k && !isnull;
	ok = ok && tsb_read(&b, 0, true, 4000) == 4000;
	return tsb_end(&b) && ok;
}

/*
 * A file of 'nblocks' blocks and 'tail' more bytes of 'a'.  The blocks in
 * 'held' are read in part so that a buffer has them; none is held with
 * BufFileHoldBlock().  If 'dirtyblk' is not -1, 100 bytes of 'c' are written
 * at offset 10 of that block and stay in its buffer.
 */
static BufFile *
file_with_buffers(int nblocks, int tail, const int *held, int nheld,
				  int dirtyblk)
{
	BufFile    *f = temp_file_with_extra(8);
	char		blk[BLCKSZ];

	memset(blk, 'a', BLCKSZ);
	for (int i = 0; i < nblocks; i++)
		BufFileWrite(f, blk, BLCKSZ);
	if (tail > 0)
		BufFileWrite(f, blk, tail);
	for (int i = 0; i < nheld; i++)
	{
		BufFileSeekBlock(f, held[i]);
		BufFileReadExact(f, blk, 100);
	}
	if (dirtyblk >= 0)
	{
		memset(blk, 'c', 100);
		seek_to(f, (int64) dirtyblk * BLCKSZ + 10);
		BufFileWrite(f, blk, 100);
	}
	return f;
}

/* Whether bytes [from, from + n) of the file are all 'c' */
static bool
file_bytes_are(BufFile *f, int64 from, int64 n, char c)
{
	char		buf[BLCKSZ];

	seek_to(f, from);
	while (n > 0)
	{
		int			k = (int) Min(n, (int64) BLCKSZ);

		if (BufFileRead(f, buf, k) != k)
			return false;
		for (int i = 0; i < k; i++)
		{
			if (buf[i] != c)
				return false;
		}
		from += k;
		n -= k;
	}
	return true;
}

/*
 * Write 'n' blocks of 'b' from block 'at' over file_with_buffers().  Its
 * 'dirtyblk', if any, must lie in the run.  The write writes each block of
 * the run once, writing out the buffers afterwards writes nothing more, and
 * the file reads 'b' in the run and 'a' around it.
 */
static bool
write_over_buffers_ok(int nblocks, int tail, const int *held, int nheld,
					  int dirtyblk, int at, int n)
{
	BufFile    *f = file_with_buffers(nblocks, tail, held, nheld, dirtyblk);
	char	   *data = palloc(n * BLCKSZ);
	int64		size = Max(BufFileSize(f), (int64) (at + n) * BLCKSZ);
	int64		runend = (int64) (at + n) * BLCKSZ;
	int64		w0,
				w1,
				w2;
	bool		ok;

	memset(data, 'b', n * BLCKSZ);
	BufFileSeekBlock(f, at);
	w0 = pgBufferUsage.temp_blks_written;
	BufFileWrite(f, data, n * BLCKSZ);
	w1 = pgBufferUsage.temp_blks_written;

	/* Keep one buffer and use it elsewhere, so every other one goes out */
	BufFileLimitBuffers(f, 1);
	seek_to(f, 0);
	BufFileReadExact(f, data, 100);
	w2 = pgBufferUsage.temp_blks_written;

	ok = w1 - w0 == n && w2 == w1 && BufFileSize(f) == size &&
		file_bytes_are(f, (int64) at * BLCKSZ, (int64) n * BLCKSZ, 'b') &&
		(at == 0 || file_bytes_are(f, 0, (int64) at * BLCKSZ, 'a')) &&
		(size == runend || file_bytes_are(f, runend, size - runend, 'a'));
	BufFileClose(f);
	pfree(data);
	return ok;
}

/*
 * Runs of whole blocks over buffered blocks: one in the middle, one partly
 * dirty, both ends, two side by side, and a dirty partial last block that
 * the run extends
 */
static bool
check_write_over_buffered_block(void)
{
	static const int mid[] = {5};
	static const int ends[] = {3, 6};
	static const int pair[] = {4, 5};
	static const int last[] = {10};

	return write_over_buffers_ok(10, 0, mid, 1, -1, 3, 4) &&
		write_over_buffers_ok(10, 0, NULL, 0, 5, 3, 4) &&
		write_over_buffers_ok(10, 0, ends, 2, -1, 3, 4) &&
		write_over_buffers_ok(10, 0, pair, 2, -1, 3, 4) &&
		write_over_buffers_ok(10, 100, last, 1, -1, 9, 4);
}

/*
 * A run that starts within a block, over a buffered block, reads back as
 * written
 */
static bool
check_unaligned_write_over_buffer(void)
{
	static const int mid[] = {5};
	BufFile    *f = file_with_buffers(10, 0, mid, 1, -1);
	char	   *data = palloc(3 * BLCKSZ);
	bool		ok;

	memset(data, 'b', 3 * BLCKSZ);
	seek_to(f, 3 * BLCKSZ + 100);
	BufFileWrite(f, data, 3 * BLCKSZ);
	BufFileLimitBuffers(f, 1);
	seek_to(f, 0);
	BufFileReadExact(f, data, 100);
	ok = file_bytes_are(f, 3 * BLCKSZ + 100, 3 * BLCKSZ, 'b') &&
		file_bytes_are(f, 0, 3 * BLCKSZ + 100, 'a') &&
		file_bytes_are(f, 6 * BLCKSZ + 100, 4 * BLCKSZ - 100, 'a');
	BufFileClose(f);
	pfree(data);
	return ok;
}

/*
 * A run over a buffered block that temp_file_limit refuses leaves the buffer
 * agreeing with the file, as fd.c checks the limit before writing anything
 */
static bool
check_failed_write_over_buffer(void)
{
	static const int held[] = {3};
	MemoryContext oldcxt = CurrentMemoryContext;
	ResourceOwner oldowner = CurrentResourceOwner;
	BufFile    *f = file_with_buffers(4, 0, held, 1, -1);
	char	   *data = palloc(6 * BLCKSZ);
	char		inbuf[BLCKSZ];
	int64		size;
	volatile bool failed = false;
	bool		ok;

	memset(data, 'b', 6 * BLCKSZ);
	BeginInternalSubTransaction(NULL);
	MemoryContextSwitchTo(oldcxt);
	PG_TRY();
	{
		/* The 32kB file may not grow to 64kB */
		(void) set_config_option("temp_file_limit", "40", PGC_SUSET,
								 PGC_S_SESSION, GUC_ACTION_LOCAL, true, 0,
								 false);
		BufFileSeekBlock(f, 2);
		BufFileWrite(f, data, 6 * BLCKSZ);
		ReleaseCurrentSubTransaction();
	}
	PG_CATCH();
	{
		ErrorData  *edata;

		MemoryContextSwitchTo(oldcxt);
		edata = CopyErrorData();
		FlushErrorState();
		RollbackAndReleaseCurrentSubTransaction();
		/* Only the failure this waits for is expected */
		if (edata->sqlerrcode != ERRCODE_CONFIGURATION_LIMIT_EXCEEDED)
			ReThrowError(edata);
		FreeErrorData(edata);
		failed = true;
	}
	PG_END_TRY();
	MemoryContextSwitchTo(oldcxt);
	CurrentResourceOwner = oldowner;

	/* Block 3 from its buffer, then from the file once written out */
	size = BufFileSize(f);
	BufFileSeekBlock(f, 3);
	BufFileReadExact(f, inbuf, BLCKSZ);
	BufFileLimitBuffers(f, 1);
	seek_to(f, 0);
	BufFileReadExact(f, data, 100);
	BufFileSeekBlock(f, 3);
	BufFileReadExact(f, data, BLCKSZ);
	ok = failed && memcmp(inbuf, data, BLCKSZ) == 0 && BufFileSize(f) == size;
	BufFileClose(f);
	pfree(data);
	return ok;
}

/*
 * Making read pointers active in turn, without fetching, reads and writes
 * nothing, and each then finds its next row in a buffer
 */
static bool
check_pointer_switch_is_free(void)
{
	TupstoreSpillBuf b;
	int64		r0;
	int64		w0;
	int64		reads = 0;
	bool		ok;

	tsb_begin(&b, EXEC_FLAG_REWIND, 4, 100);
	tsb_put(&b, 4000);
	for (int p = 3; p >= 0; p--)
		(void) tsb_read(&b, p, true, 900 * p + 5);
	r0 = pgBufferUsage.temp_blks_read;
	w0 = pgBufferUsage.temp_blks_written;
	for (int i = 0; i < 40; i++)
	{
		tuplestore_select_read_pointer(b.ts, (i * 3 + 1) % 4);
		b.active = (i * 3 + 1) % 4;
	}
	ok = pgBufferUsage.temp_blks_read == r0 &&
		pgBufferUsage.temp_blks_written == w0;
	for (int p = 0; p < 4; p++)
		reads += tsb_read_cost(&b, p, true, 1);
	return tsb_end(&b) && ok && reads == 0;
}

/*
 * A pointer that crossed a block boundary and came to rest finds the block
 * it left still in a buffer when it turns back, after another pointer has
 * read elsewhere
 */
static bool
check_resting_pointer_keeps_neighbor(void)
{
	TupstoreSpillBuf b;
	int64		per;
	int64		back;

	tsb_fill_with_extra(&b, EXEC_FLAG_BACKWARD | EXEC_FLAG_REWIND, 2, 2, true);
	per = tsb_row_in_block(&b, 21) - tsb_row_in_block(&b, 20);
	tsb_seek(&b, 0, tsb_row_in_block(&b, 20));
	(void) tsb_read(&b, 0, true, per);
	tsb_seek(&b, 1, tsb_row_in_block(&b, 5));
	(void) tsb_read(&b, 1, true, 1);
	back = tsb_read_cost(&b, 0, false, per);
	return tsb_end(&b) && back == 0;
}

/*
 * Fetches of rows scattered over twelve blocks read each block about once
 * with sixteen extra buffers, as a jump leaves its block in the cache.  With
 * one extra buffer most of them read.
 */
static bool
check_scattered_fetches_use_cache(void)
{
	int64		reads[2];
	bool		ok = true;

	for (int c = 0; c < 2; c++)
	{
		TupstoreSpillBuf b;
		uint32		r = 1;
		int64		before;

		tsb_fill_with_extra(&b, EXEC_FLAG_BACKWARD | EXEC_FLAG_REWIND, 2,
							c == 0 ? 16 : 1, true);
		(void) tsb_read(&b, 1, true, 10);
		before = pgBufferUsage.temp_blks_read;
		for (int i = 0; i < 500; i++)
		{
			r = r * 1103515245 + 12345;
			tsb_seek(&b, 0, tsb_row_in_block(&b, 10 + (r >> 8) % 12));
			(void) tsb_read(&b, 0, true, 1);
		}
		reads[c] = pgBufferUsage.temp_blks_read - before;
		ok = tsb_end(&b) && ok;
	}
	return ok && reads[0] <= 24 && reads[1] >= 200;
}

/*
 * A lone reader's pass over a store that walks on stones leaves the pool at
 * the buffers its positions use, whatever the extra buffers allowed; under
 * the least recently used rule the pass fills the pool
 */
static bool
check_pass_keeps_pool_small(void)
{
	int64		used[2];
	bool		ok = true;

	for (int stones = 0; stones < 2; stones++)
	{
		MemoryContext cxt = AllocSetContextCreate(CurrentMemoryContext,
												  "test_spill pass",
												  ALLOCSET_DEFAULT_SIZES);
		MemoryContext oldcxt = MemoryContextSwitchTo(cxt);
		TupstoreSpillBuf b;

		tsb_fill_with_extra(&b, EXEC_FLAG_REWIND, 1, 16, stones != 0);
		(void) tsb_read(&b, 0, true, 4000);
		used[stones] = context_used(cxt);
		ok = tsb_end(&b) && ok;
		MemoryContextSwitchTo(oldcxt);
		MemoryContextDelete(cxt);
	}
	return ok && used[0] - used[1] >= 10 * BLCKSZ;
}

PG_FUNCTION_INFO_V1(test_spill_tuplestore_buffers);
Datum
test_spill_tuplestore_buffers(PG_FUNCTION_ARGS)
{
	ReturnSetInfo *rsinfo = (ReturnSetInfo *) fcinfo->resultinfo;
	int			save_nestlevel = NewGUCNestLevel();

	/* The checks count reads under the default pool, whatever the config */
	(void) set_config_option("temp_file_extra_buffers", "1", PGC_USERSET,
							 PGC_S_SESSION, GUC_ACTION_SAVE, true, 0, false);
	InitMaterializedSRF(fcinfo, 0);
	put_check(rsinfo, "idle_pointer_keeps_block",
			  check_idle_pointer_keeps_block());
	put_check(rsinfo, "idle_pointers_keep_blocks",
			  check_idle_pointers_keep_blocks());
	put_check(rsinfo, "mark_restore_keeps_block",
			  check_mark_restore_keeps_block());
	put_check(rsinfo, "rescan_keeps_block", check_rescan_keeps_block());
	put_check(rsinfo, "lagging_reader_reads_once",
			  check_lagging_reader_reads_once());
	put_check(rsinfo, "mark_at_end_restore", check_mark_at_end_restore());
	put_check(rsinfo, "mark_at_frontier", check_mark_at_frontier());
	put_check(rsinfo, "turn_at_end_written_once",
			  check_turn_at_end_written_once());
	put_check(rsinfo, "seek_keeps_idle_blocks",
			  check_seek_keeps_idle_blocks());
	put_check(rsinfo, "write_end_written_once",
			  check_write_end_written_once());
	put_check(rsinfo, "backward_pointers_in_turn",
			  check_backward_pointers_in_turn());
	put_check(rsinfo, "wide_rows_in_turn", check_wide_rows_in_turn());
	put_check(rsinfo, "lone_reader_turns_read_nothing",
			  check_lone_reader_turns_read_nothing());
	put_check(rsinfo, "many_pointers_keep_blocks",
			  check_many_pointers_keep_blocks());
	put_check(rsinfo, "pool_follows_holds", check_pool_follows_holds());
	put_check(rsinfo, "limit_keeps_held", check_limit_keeps_held());
	put_check(rsinfo, "truncate_drops_holds", check_truncate_drops_holds());
	put_check(rsinfo, "lone_reader_leaves_blocks",
			  check_lone_reader_leaves_blocks());
	put_check(rsinfo, "walk_spares_buffers", check_walk_spares_buffers());
	put_check(rsinfo, "walk_passes_borrowed_block",
			  check_walk_passes_borrowed_block());
	put_check(rsinfo, "backward_walk_spares_buffers",
			  check_backward_walk_spares_buffers());
	put_check(rsinfo, "walk_steps_back", check_walk_steps_back());
	put_check(rsinfo, "jump_takes_remaining_stone",
			  check_jump_takes_remaining_stone());
	put_check(rsinfo, "jump_hit_is_borrowed", check_jump_hit_is_borrowed());
	put_check(rsinfo, "new_walk_starts_own", check_new_walk_starts_own());
	put_check(rsinfo, "new_walk_spares_stones",
			  check_new_walk_spares_stones());
	put_check(rsinfo, "direct_blocks_move_walk",
			  check_direct_blocks_move_walk());
	put_check(rsinfo, "walk_on_few_buffers", check_walk_on_few_buffers());
	put_check(rsinfo, "walk_among_held_blocks",
			  check_walk_among_held_blocks());
	put_check(rsinfo, "direct_write_onto_stone",
			  check_direct_write_onto_stone());
	put_check(rsinfo, "pool_follows_model", check_pool_follows_model());
	put_check(rsinfo, "wide_walk_spares_buffers",
			  check_wide_walk_spares_buffers());
	put_check(rsinfo, "store_walk_spares_blocks",
			  check_store_walk_spares_blocks());
	put_check(rsinfo, "store_restore_keeps_blocks",
			  check_store_restore_keeps_blocks());
	put_check(rsinfo, "store_pool_follows_pointers",
			  check_store_pool_follows_pointers());
	put_check(rsinfo, "freed_pointers_drop_holds",
			  check_freed_pointers_drop_holds());
	put_check(rsinfo, "freed_pointers_stay_freed",
			  check_freed_pointers_stay_freed());
	put_check(rsinfo, "pointer_switch_is_free",
			  check_pointer_switch_is_free());
	put_check(rsinfo, "resting_pointer_keeps_neighbor",
			  check_resting_pointer_keeps_neighbor());
	put_check(rsinfo, "scattered_fetches_use_cache",
			  check_scattered_fetches_use_cache());
	put_check(rsinfo, "pass_keeps_pool_small",
			  check_pass_keeps_pool_small());
	put_check(rsinfo, "write_over_buffered_block",
			  check_write_over_buffered_block());
	put_check(rsinfo, "unaligned_write_over_buffer",
			  check_unaligned_write_over_buffer());
	put_check(rsinfo, "failed_write_over_buffer",
			  check_failed_write_over_buffer());
	AtEOXact_GUC(true, save_nestlevel);
	return (Datum) 0;
}
