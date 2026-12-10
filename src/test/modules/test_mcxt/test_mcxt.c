/*--------------------------------------------------------------------------
 *
 * test_mcxt.c
 *		Test MemoryContext allocation edge cases and size validation
 *
 * Copyright (c) 2026, PostgreSQL Global Development Group
 *
 * IDENTIFICATION
 *		src/test/modules/test_mcxt/test_mcxt.c
 *
 *--------------------------------------------------------------------------
 */
#include "postgres.h"

#include "fmgr.h"
#include "utils/memutils.h"

PG_MODULE_MAGIC;

/*
 * Decode a test size specification:
 *	 offset >= 0: SIZE_MAX - offset
 *	 offset == -1: MaxAllocSize
 *	 offset == -2: MaxAllocHugeSize
 */
static Size
resolve_test_size(int32 offset)
{
	if (offset == -1)
		return MaxAllocSize;
	if (offset == -2)
		return MaxAllocHugeSize;
	if (offset < 0)
		elog(ERROR, "unsupported test size offset %d", offset);

	return SIZE_MAX - (Size) offset;
}

/*
 * Exercise palloc_aligned() with sizes near SIZE_MAX / MaxAllocSize /
 * MaxAllocHugeSize and verify clean rejection.
 *
 * Here and in the functions below, the test context is a child of
 * CurrentMemoryContext, so it is released by normal error cleanup when the
 * allocation raises an ERROR.
 */
PG_FUNCTION_INFO_V1(test_mcxt_alloc_aligned_size);
Datum
test_mcxt_alloc_aligned_size(PG_FUNCTION_ARGS)
{
	Size		size = resolve_test_size(PG_GETARG_INT32(0));
	Size		alignto = (Size) PG_GETARG_INT32(1);
	int			flags = PG_GETARG_INT32(2);
	MemoryContext ctx;
	MemoryContext oldcontext;
	void	   *p;

	ctx = AllocSetContextCreate(CurrentMemoryContext,
								"test_mcxt aligned",
								ALLOCSET_DEFAULT_SIZES);
	oldcontext = MemoryContextSwitchTo(ctx);

	p = palloc_aligned(size, alignto, flags);
	if (p != NULL)
		pfree(p);

	MemoryContextSwitchTo(oldcontext);
	MemoryContextDelete(ctx);

	PG_RETURN_VOID();
}

/*
 * Exercise AlignedAllocRealloc() via repalloc() on an aligned allocation with
 * a size near SIZE_MAX.
 */
PG_FUNCTION_INFO_V1(test_mcxt_aligned_realloc_size);
Datum
test_mcxt_aligned_realloc_size(PG_FUNCTION_ARGS)
{
	Size		size = resolve_test_size(PG_GETARG_INT32(0));
	Size		alignto = (Size) PG_GETARG_INT32(1);
	MemoryContext ctx;
	MemoryContext oldcontext;
	void	   *p;

	ctx = AllocSetContextCreate(CurrentMemoryContext,
								"test_mcxt aligned realloc",
								ALLOCSET_DEFAULT_SIZES);
	oldcontext = MemoryContextSwitchTo(ctx);

	p = palloc_aligned(64, alignto, 0);
	memset(p, 0x42, 64);
	p = repalloc(p, size);
	(void) p;

	MemoryContextSwitchTo(oldcontext);
	MemoryContextDelete(ctx);

	PG_RETURN_VOID();
}

/*
 * Exercise BumpAlloc() with sizes near SIZE_MAX through MemoryContextAlloc(),
 * MemoryContextAllocHuge(), and palloc_extended().
 */
PG_FUNCTION_INFO_V1(test_mcxt_bump_alloc_size);
Datum
test_mcxt_bump_alloc_size(PG_FUNCTION_ARGS)
{
	Size		size = resolve_test_size(PG_GETARG_INT32(0));
	int			flags = PG_GETARG_INT32(1);
	MemoryContext ctx;
	MemoryContext oldcontext;
	void	   *p;

	ctx = BumpContextCreate(CurrentMemoryContext,
							"test_mcxt bump",
							ALLOCSET_DEFAULT_SIZES);
	oldcontext = MemoryContextSwitchTo(ctx);

	if (flags == 0)
		p = MemoryContextAlloc(ctx, size);
	else if (flags == MCXT_ALLOC_HUGE)
		p = MemoryContextAllocHuge(ctx, size);
	else
		p = palloc_extended(size, flags);
	(void) p;

	MemoryContextSwitchTo(oldcontext);
	MemoryContextDelete(ctx);

	PG_RETURN_VOID();
}

/*
 * Exercise GenerationAlloc() with sizes near SIZE_MAX through
 * MemoryContextAlloc(), MemoryContextAllocHuge(), and palloc_extended().
 */
PG_FUNCTION_INFO_V1(test_mcxt_generation_alloc_size);
Datum
test_mcxt_generation_alloc_size(PG_FUNCTION_ARGS)
{
	Size		size = resolve_test_size(PG_GETARG_INT32(0));
	int			flags = PG_GETARG_INT32(1);
	MemoryContext ctx;
	MemoryContext oldcontext;
	void	   *p;

	ctx = GenerationContextCreate(CurrentMemoryContext,
								  "test_mcxt generation",
								  ALLOCSET_DEFAULT_SIZES);
	oldcontext = MemoryContextSwitchTo(ctx);

	if (flags == 0)
		p = MemoryContextAlloc(ctx, size);
	else if (flags == MCXT_ALLOC_HUGE)
		p = MemoryContextAllocHuge(ctx, size);
	else
		p = palloc_extended(size, flags);
	(void) p;

	MemoryContextSwitchTo(oldcontext);
	MemoryContextDelete(ctx);

	PG_RETURN_VOID();
}

/*
 * Exercise GenerationRealloc() via repalloc() with a size near SIZE_MAX.
 */
PG_FUNCTION_INFO_V1(test_mcxt_generation_realloc_size);
Datum
test_mcxt_generation_realloc_size(PG_FUNCTION_ARGS)
{
	Size		size = resolve_test_size(PG_GETARG_INT32(0));
	MemoryContext ctx;
	void	   *p;

	ctx = GenerationContextCreate(CurrentMemoryContext,
								  "test_mcxt generation realloc",
								  ALLOCSET_DEFAULT_SIZES);

	p = MemoryContextAlloc(ctx, 32);
	memset(p, 0x33, 32);
	p = repalloc(p, size);
	(void) p;

	MemoryContextDelete(ctx);

	PG_RETURN_VOID();
}

/*
 * Verify boundary allocations around allocChunkLimit (including
 * size == allocChunkLimit under MEMORY_CONTEXT_CHECKING and non-power-of-2
 * maxBlockSize) for Bump and Generation contexts.
 */
static void
check_chunk_limit_sweep(MemoryContext ctx, bool can_free)
{
	static const Size fixed_sizes[] = {0, 1, 7, 8, 1024};
	unsigned char *ptrs[64];
	Size		sizes[64];
	int			nptrs = 0;

	for (int i = 0; i < lengthof(fixed_sizes); i++)
	{
		Size		sz = fixed_sizes[i];
		unsigned char *p = MemoryContextAlloc(ctx, sz);

		if (sz > 0)
			memset(p, (unsigned char) (0x20 + i), sz);
		ptrs[nptrs] = p;
		sizes[nptrs] = sz;
		nptrs++;
	}

	/* Sweep every byte size across both 512 and 528..536 chunk-limit edges */
	for (Size sz = 504; sz <= 540; sz++)
	{
		unsigned char *p = MemoryContextAlloc(ctx, sz);

		memset(p, (unsigned char) (sz & 0xff), sz);
		ptrs[nptrs] = p;
		sizes[nptrs] = sz;
		nptrs++;
	}

	/* Verify no allocation overlapped or truncated another */
	for (int i = 0; i < nptrs; i++)
	{
		unsigned char expected = (i < lengthof(fixed_sizes)) ?
			(unsigned char) (0x20 + i) : (unsigned char) (sizes[i] & 0xff);

		for (Size j = 0; j < sizes[i]; j++)
		{
			if (ptrs[i][j] != expected)
				elog(ERROR, "corrupted byte at offset %zu of %zu-byte allocation",
					 j, sizes[i]);
		}
	}

#ifdef MEMORY_CONTEXT_CHECKING
	MemoryContextCheck(ctx);
#endif

	if (can_free)
	{
		for (int i = 0; i < nptrs; i++)
			pfree(ptrs[i]);
#ifdef MEMORY_CONTEXT_CHECKING
		MemoryContextCheck(ctx);
#endif
	}
}

PG_FUNCTION_INFO_V1(test_mcxt_chunk_limit_boundary);
Datum
test_mcxt_chunk_limit_boundary(PG_FUNCTION_ARGS)
{
	/* Both power-of-2 (8192) and non-power-of-2 MAXALIGNed (8544) blocks */
	static const Size max_block_sizes[] = {8192, 8544};
	static const Size grow_sizes[] = {500, 511, 512, 513, 527, 528, 529, 534, 1024};

	for (int i = 0; i < lengthof(max_block_sizes); i++)
	{
		Size		maxblk = max_block_sizes[i];
		MemoryContext bump_ctx;
		MemoryContext gen_ctx;
		unsigned char *p;

		bump_ctx = BumpContextCreate(CurrentMemoryContext,
									 "test_mcxt bump boundary",
									 0, 1024, maxblk);
		check_chunk_limit_sweep(bump_ctx, false);
		MemoryContextReset(bump_ctx);
		check_chunk_limit_sweep(bump_ctx, false);
		MemoryContextDelete(bump_ctx);

		gen_ctx = GenerationContextCreate(CurrentMemoryContext,
										  "test_mcxt generation boundary",
										  0, 1024, maxblk);
		check_chunk_limit_sweep(gen_ctx, true);

		/* Grow a single Generation chunk across allocChunkLimit */
		p = MemoryContextAlloc(gen_ctx, grow_sizes[0]);
		memset(p, 0x5A, grow_sizes[0]);
		for (int j = 1; j < lengthof(grow_sizes); j++)
		{
			Size		prev = grow_sizes[j - 1];
			Size		next = grow_sizes[j];

			p = repalloc(p, next);
			for (Size k = 0; k < prev; k++)
			{
				if (p[k] != 0x5A)
					elog(ERROR, "repalloc corrupted byte at offset %zu", k);
			}
			memset(p + prev, 0x5A, next - prev);
		}
#ifdef MEMORY_CONTEXT_CHECKING
		MemoryContextCheck(gen_ctx);
#endif
		pfree(p);
		MemoryContextDelete(gen_ctx);
	}

	PG_RETURN_VOID();
}

/*
 * Verify valid aligned allocations, zeroing, realloc, and pfree.
 */
PG_FUNCTION_INFO_V1(test_mcxt_aligned_valid);
Datum
test_mcxt_aligned_valid(PG_FUNCTION_ARGS)
{
	MemoryContext ctx;
	MemoryContext oldcontext;
	unsigned char *p;
	void	   *q;

	ctx = AllocSetContextCreate(CurrentMemoryContext,
								"test_mcxt aligned valid",
								ALLOCSET_DEFAULT_SIZES);
	oldcontext = MemoryContextSwitchTo(ctx);

	p = palloc_aligned(128, 64, MCXT_ALLOC_ZERO | MCXT_ALLOC_NO_OOM);
	if (p == NULL)
		elog(ERROR, "palloc_aligned unexpectedly returned NULL");
	if (((uintptr_t) p % 64) != 0)
		elog(ERROR, "palloc_aligned pointer %p not 64-byte aligned", p);
	if (!pg_memory_is_all_zeros(p, 128))
		elog(ERROR, "palloc_aligned MCXT_ALLOC_ZERO buffer not zeroed");

	memset(p, 0xA5, 128);
	p = repalloc(p, 256);
	if (((uintptr_t) p % 64) != 0)
		elog(ERROR, "repalloc of aligned pointer %p lost alignment", p);
	for (Size k = 0; k < 128; k++)
	{
		if (p[k] != 0xA5)
			elog(ERROR, "aligned repalloc corrupted byte at %zu", k);
	}
	memset(p + 128, 0xA5, 128);
	pfree(p);

	q = palloc_aligned(256, PG_IO_ALIGN_SIZE, 0);
	if (((uintptr_t) q % PG_IO_ALIGN_SIZE) != 0)
		elog(ERROR, "palloc_aligned pointer %p not IO-aligned", q);
	memset(q, 0x77, 256);
	pfree(q);

	/* Alignment <= MAXIMUM_ALIGNOF delegates directly */
	q = MemoryContextAllocAligned(ctx, 64, MAXIMUM_ALIGNOF, MCXT_ALLOC_ZERO);
	if (!pg_memory_is_all_zeros(q, 64))
		elog(ERROR, "small-alignment MCXT_ALLOC_ZERO buffer not zeroed");
	pfree(q);

	MemoryContextSwitchTo(oldcontext);
	MemoryContextDelete(ctx);

	PG_RETURN_VOID();
}
