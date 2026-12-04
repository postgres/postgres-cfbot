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
			p = (rnd(s, s->base, hi) / BLCKSZ) * BLCKSZ + rnd(s, -2, 2);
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

static void
op_peek(BufFileSpillStress *s)
{
	int64		skip = rnd(s, 0, 16);
	int64		size = rnd_len(s, s->pos - s->base - skip);
	size_t		got;
	int			fileno;
	pgoff_t		offset;

	/* At the start of the file a peek returns nothing, even with a skip */
	if (s->pos == 0)
	{
		snprintf(s->lastop, sizeof(s->lastop), "peek at the start");
		if (BufFilePeekBackward(s->f, s->rbuf, 1 + skip, skip) != 0)
			FAIL(s, "peek returned data");
		return;
	}
	if (size <= 0 || s->pos - skip > s->size)
		return;
	snprintf(s->lastop, sizeof(s->lastop), "peek " INT64_FORMAT " skip " INT64_FORMAT
			 " at " INT64_FORMAT, size, skip, s->pos);
	got = BufFilePeekBackward(s->f, s->rbuf, size, skip);
	if ((int64) got != size)
		FAIL(s, "peek returned %zu, expected " INT64_FORMAT, got, size);
	BufFileTell(s->f, &fileno, &offset);
	if ((int64) fileno * SEGSIZE + offset != s->pos)
		FAIL(s, "peek moved the position");
	for (int64 i = 0; i < size; i++)
	{
		int64		p = s->pos - skip - size + i;

		if (s->rbuf[i] != m_byte(s, p))
			FAIL(s, "peeked byte at " INT64_FORMAT " is %d, expected %d",
				 p, s->rbuf[i], m_byte(s, p));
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

/* The end of the segment the file ends in, as far as a seek may go */
static int64
seek_limit(BufFileSpillStress *s)
{
	return s->size > 0 ? ((s->size - 1) / SEGSIZE + 1) * SEGSIZE : SEGSIZE;
}

static void
op_seek(BufFileSpillStress *s)
{
	int64		target = rnd_pos(s);
	int			r;

	switch (rnd(s, 0, 5))
	{
		case 0:
			snprintf(s->lastop, sizeof(s->lastop), "seek cur to " INT64_FORMAT, target);
			r = BufFileSeek(s->f, 0, (pgoff_t) (target - s->pos), SEEK_CUR);
			break;
		case 2:
			target = (target / BLCKSZ) * BLCKSZ;
			if (target < s->base)
				return;
			snprintf(s->lastop, sizeof(s->lastop), "seek block to " INT64_FORMAT, target);
			r = BufFileSeekBlock(s->f, target / BLCKSZ);
			break;
		case 4:
			/* past the end, where a write leaves a hole */
			target = s->size + rnd(s, 1, 3 * BLCKSZ);
			/* a write at the end of a short segment would leave it short */
			target = Min(target, Min(s->base + WINDOW, seek_limit(s) - 1));
			if (target <= s->size)
				return;
			snprintf(s->lastop, sizeof(s->lastop), "seek past end to " INT64_FORMAT,
					 target);
			do_seek(s, target);
			return;
		case 5:
			/* beyond the end of the last segment, which must fail */
			target = seek_limit(s) + rnd(s, 1, BLCKSZ);
			snprintf(s->lastop, sizeof(s->lastop), "seek beyond limit to " INT64_FORMAT,
					 target);
			if (BufFileSeek(s->f, (int) (target / SEGSIZE),
							(pgoff_t) (target % SEGSIZE), SEEK_SET) != EOF)
				FAIL(s, "seek beyond the last segment succeeded");
			op_tell(s);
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
		s->readonly = rdonly;
		do_seek(s, save);
	}
}

/* Cut a temporary file back to a segment number and an offset in it */
static void
truncate_temp(BufFile *f, int fileno, pgoff_t offset)
{
	BufFileTruncate(f, fileno, offset);
}

/*
 * Cut a temporary file back, as undoing a failed write does.  A cut at the
 * end of a segment is named either way, as the start of the next or as an
 * offset of a full segment.
 */
static void
op_truncate_temp(BufFileSpillStress *s)
{
	int64		target = rnd_pos(s);
	int			fileno = (int) (target / SEGSIZE);
	pgoff_t		offset = (pgoff_t) (target % SEGSIZE);

	if (offset == 0 && fileno > 0 && rnd(s, 0, 1) == 0)
	{
		fileno--;
		offset = (pgoff_t) SEGSIZE;
	}
	snprintf(s->lastop, sizeof(s->lastop), "truncate temporary to (%d, " INT64_FORMAT ")",
			 fileno, (int64) offset);
	truncate_temp(s->f, fileno, offset);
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
		else if (c < 880)
			op_peek(s);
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
	}
	op_verify(s);
}

/*
 * test_spill_buffile_stress(seed, nops, kind, boundary)
 *
 * Runs nops random operations on a temporary file (kind 0) or a fileset file
 * (kind 1).  Without boundary they stay in the first WINDOW bytes; with it
 * the file first gets nearly a full segment and they stay around the end of
 * that segment.  Returns 'ok', or raises an error naming the failing step.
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

/* Bytes in use in a memory context and its children */
static int64
context_used(MemoryContext cxt)
{
	MemoryContextCounters c;

	MemoryContextMemConsumed(cxt, &c);
	return (int64) (c.totalspace - c.freespace);
}

/*
 * Whether records that span several blocks, written and then read one after
 * another, need no buffer memory beyond what the first one took.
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

	f = BufFileCreateTemp(false);
	BufFileWrite(f, rec, 20000);
	base = context_used(cxt);
	for (int i = 0; i < 40; i++)
		BufFileWrite(f, rec, 20000);
	*write_kept = context_used(cxt) - base < BLCKSZ;

	BufFileSeek(f, 0, 0, SEEK_SET);
	BufFileReadExact(f, rec, 20000);
	base = context_used(cxt);
	for (int i = 0; i < 40; i++)
		BufFileReadExact(f, rec, 20000);
	*read_kept = context_used(cxt) - base < BLCKSZ;

	BufFileClose(f);
	MemoryContextSwitchTo(oldcxt);
	MemoryContextDelete(cxt);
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
	truncate_temp(f, 0, (pgoff_t) (SEGSIZE - 2));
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

	truncate_temp(f, 0, 100);
	ok = tell_pos(f) == 100 && reads_as(f, 0, 100, "0123456789", 10, NULL, 0);
	BufFileWrite(f, "y", 1);
	ok = ok && reads_as(f, 0, 101, "0123456789", 10, "y", 1);
	truncate_temp(f, 0, 50);
	ok = ok && reads_as(f, 0, 50, "0123456789", 10, NULL, 0);
	truncate_temp(f, 0, 5);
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

	truncate_temp(f, 0, 3 * BLCKSZ);
	ok = tell_pos(f) == 3 * BLCKSZ &&
		reads_as(f, 0, 3 * BLCKSZ, "0123456789", 10, NULL, 0);
	BufFileClose(f);

	f = file_with_hole();
	BufFileWrite(f, "yz", 2);
	truncate_temp(f, 0, 3 * BLCKSZ + 1);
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
	truncate_temp(f, 0, 70);
	ok = reads_as(f, 0, 70, data, 70, NULL, 0);
	truncate_temp(f, 0, 20);
	ok = ok && reads_as(f, 0, 20, data, 20, NULL, 0);
	BufFileClose(f);

	f = BufFileCreateTemp(false);
	write_out(f, 0, 0, data, 100);
	seek_to(f, 100);
	BufFileWrite(f, data, 50);
	truncate_temp(f, 0, 80);
	ok = ok && reads_as(f, 0, 80, data, 80, NULL, 0);
	BufFileClose(f);
	return ok;
}

/*
 * Cuts at and past the end of a full segment, named as an offset in it or in
 * the next, and a cut into a buffer that spans the two
 */
static bool
check_truncate_temp_segment_end(void)
{
	BufFile    *f;
	bool		ok = true;

	/* At the end, given as the end of the first segment and as the next */
	for (int form = 0; form < 2; form++)
	{
		f = BufFileCreateTemp(false);
		write_out(f, 0, (pgoff_t) (SEGSIZE - 5), "0123456789", 10);
		BufFileSeek(f, 1, 0, SEEK_SET);
		if (form == 0)
			truncate_temp(f, 0, (pgoff_t) SEGSIZE);
		else
			truncate_temp(f, 1, 0);
		ok = ok && tell_pos(f) == SEGSIZE;
		BufFileWrite(f, "ab", 2);
		ok = ok && reads_as(f, SEGSIZE - 5, 7, "01234ab", 7, NULL, 0);
		BufFileClose(f);
	}

	/* Past it, given as an offset in the first segment */
	f = BufFileCreateTemp(false);
	write_out(f, 0, (pgoff_t) (SEGSIZE - 5), "0123456789", 10);
	truncate_temp(f, 0, (pgoff_t) (SEGSIZE + 3));
	ok = ok && reads_as(f, SEGSIZE - 5, 8, "01234567", 8, NULL, 0);
	BufFileClose(f);

	/* Into a buffer not written out yet that spans the end, then before it */
	f = BufFileCreateTemp(false);
	seek_to(f, SEGSIZE - 10);
	BufFileWrite(f, "0123456789abcdefghij", 20);
	truncate_temp(f, 1, 5);
	ok = ok && reads_as(f, SEGSIZE - 10, 15, "0123456789abcde", 15, NULL, 0);
	truncate_temp(f, 0, (pgoff_t) (SEGSIZE - 20));
	ok = ok && tell_pos(f) == SEGSIZE - 20 &&
		reads_as(f, SEGSIZE - 25, 5, NULL, 0, NULL, 0);
	BufFileClose(f);
	return ok;
}

/* Whether a backward peek raises an error, run in a subtransaction */
static bool
peek_errors(BufFile *f, size_t size, size_t skip)
{
	MemoryContext oldcxt = CurrentMemoryContext;
	ResourceOwner oldowner = CurrentResourceOwner;
	bool		errored = false;
	char		buf[16];

	BeginInternalSubTransaction(NULL);
	MemoryContextSwitchTo(oldcxt);
	PG_TRY();
	{
		(void) BufFilePeekBackward(f, buf, size, skip);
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

/*
 * A backward peek at the start of the file returns 0, and one that reaches
 * the start returns the bytes, neither moving the position
 */
static bool
check_peek_at_start(void)
{
	BufFile    *f = BufFileCreateTemp(false);
	char		buf[10];
	bool		ok;

	BufFileWrite(f, "0123456789", 10);
	BufFileSeek(f, 0, 0, SEEK_SET);
	ok = BufFilePeekBackward(f, buf, 4, 0) == 0 &&
		BufFilePeekBackward(f, buf, 4, 7) == 0 && tell_pos(f) == 0;
	BufFileSeek(f, 0, 5, SEEK_SET);
	ok = ok && BufFilePeekBackward(f, buf, 3, 2) == 3 &&
		memcmp(buf, "012", 3) == 0 && tell_pos(f) == 5;
	BufFileClose(f);
	return ok;
}

/*
 * A backward peek that begins before the start of the file raises an error,
 * and the file reads as before
 */
static bool
check_peek_outside_fails(void)
{
	BufFile    *f = BufFileCreateTemp(false);
	bool		ok;

	BufFileWrite(f, "0123456789", 10);
	BufFileSeek(f, 0, 3, SEEK_SET);
	ok = peek_errors(f, 4, 0) && peek_errors(f, 2, 2);
	ok = ok && reads_as(f, 0, 10, "0123456789", 10, NULL, 0);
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
 * Seeks in a spilled store whose position index has thinned out many times:
 * three read pointers in turn reach rows far apart, pointer 2 just past
 * pointer 1, and must read back the right keys.
 */
static bool
check_posindex_seeks(void)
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
	tuplestore_use_position_index(ts);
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
 * Checks that write near the end of a 1GB segment need that much disk where
 * files are not sparse, so they run only if 'segments' is true
 */
PG_FUNCTION_INFO_V1(test_spill_buffile_semantics);
Datum
test_spill_buffile_semantics(PG_FUNCTION_ARGS)
{
	ReturnSetInfo *rsinfo = (ReturnSetInfo *) fcinfo->resultinfo;
	bool		segments = PG_GETARG_BOOL(0);
	bool		write_kept,
				read_kept;

	InitMaterializedSRF(fcinfo, 0);

	put_check(rsinfo, "hole_in_segment_reads_zero", check_hole_in_segment());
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
	put_check(rsinfo, "peek_at_start_returns_zero", check_peek_at_start());
	put_check(rsinfo, "peek_outside_file_fails", check_peek_outside_fails());
	check_wide_memory(&write_kept, &read_kept);
	put_check(rsinfo, "wide_sequential_write_keeps_memory", write_kept);
	put_check(rsinfo, "wide_sequential_read_keeps_memory", read_kept);
	put_check(rsinfo, "tuplestore_seeks_with_thinned_index",
			  check_posindex_seeks());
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
 * cleared, so that the spilled one gets rows enough to thin its position
 * index.  tuplestore_trim() acts only on a store in memory, so seeds that
 * trim never move backward; the other seeds give their read pointers random
 * BACKWARD and REWIND flags and never trim.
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
		t.eflags[p] = t.trimming ? 0 :
			(ts_rnd(&t, 0, 1) ? EXEC_FLAG_BACKWARD : 0) |
			(ts_rnd(&t, 0, 1) ? EXEC_FLAG_REWIND : 0);

	t.desc = CreateTemplateTupleDesc(2);
	TupleDescInitEntry(t.desc, 1, "k", INT8OID, -1, 0);
	TupleDescInitEntry(t.desc, 2, "p", TEXTOID, -1, 0);
	TupleDescFinalize(t.desc);

	for (int i = 0; i < 2; i++)
	{
		t.ts[i] = tuplestore_begin_heap(false, false,
										i == 0 ? TS_MEM_KB : TS_SPILL_KB);
		tuplestore_set_eflags(t.ts[i], t.eflags[0]);
		/* Every other four seeds go without a position index */
		if ((seed / 4) % 2 == 0)
			tuplestore_use_position_index(t.ts[i]);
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

	for (int i = 0; i < 2; i++)
	{
		ExecDropSingleTupleTableSlot(t.slot[i]);
		tuplestore_end(t.ts[i]);
	}
	if (!spilled)
		ereport(ERROR,
				(errmsg_internal("the store meant to spill stayed in memory")));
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
 * back and has a trimmed row in memory when the dump is refused.  Errors out
 * on a failed check, else returns true.
 */
PG_FUNCTION_INFO_V1(test_spill_tuplestore_failed_put);
Datum
test_spill_tuplestore_failed_put(PG_FUNCTION_ARGS)
{
	bool		spilled = PG_GETARG_BOOL(0);
	bool		trimmed = PG_GETARG_BOOL(1);
	int			eflags = trimmed ? 0 : EXEC_FLAG_BACKWARD | EXEC_FLAG_REWIND;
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

	ts = tuplestore_begin_heap(!trimmed, false, 64);
	tuplestore_use_position_index(ts);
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
	if (!trimmed)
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
		(void) tuplestore_skiptuples(ts, 20000, false);
		ts_expect_row(ts, slot, false, 9999);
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
