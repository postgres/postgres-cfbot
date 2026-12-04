CREATE EXTENSION test_mcxt;

CREATE FUNCTION expect_invalid_alloc_size(stmt text) RETURNS boolean
LANGUAGE plpgsql AS $$
BEGIN
	EXECUTE stmt;
	RAISE EXCEPTION 'expected invalid memory alloc request size error for: %', stmt;
EXCEPTION
	WHEN internal_error THEN
		IF SQLERRM LIKE 'invalid memory alloc request size %' THEN
			RETURN true;
		END IF;
		RAISE;
END;
$$;

-- MemoryContextAllocAligned / palloc_aligned wraparound near SIZE_MAX
-- (flags: 0 = default, 1 = HUGE, 2 = NO_OOM, 3 = HUGE|NO_OOM)
SELECT expect_invalid_alloc_size('SELECT test_mcxt_alloc_aligned_size(16, 64, 0)');
SELECT expect_invalid_alloc_size('SELECT test_mcxt_alloc_aligned_size(16, 64, 1)');
SELECT expect_invalid_alloc_size('SELECT test_mcxt_alloc_aligned_size(16, 64, 2)');
SELECT expect_invalid_alloc_size('SELECT test_mcxt_alloc_aligned_size(16, 64, 3)');
SELECT expect_invalid_alloc_size('SELECT test_mcxt_alloc_aligned_size(64, 64, 0)');
SELECT expect_invalid_alloc_size('SELECT test_mcxt_alloc_aligned_size(0, 64, 0)');
-- MaxAllocSize (-1) and MaxAllocHugeSize (-2) plus alignment overhead
SELECT expect_invalid_alloc_size('SELECT test_mcxt_alloc_aligned_size(-1, 64, 0)');
SELECT expect_invalid_alloc_size('SELECT test_mcxt_alloc_aligned_size(-2, 64, 1)');
-- AlignedAllocRealloc wraparound
SELECT expect_invalid_alloc_size('SELECT test_mcxt_aligned_realloc_size(16, 64)');

-- BumpAlloc wraparound near SIZE_MAX (SIZE_MAX, SIZE_MAX - 1, -6, -7, -8)
SELECT expect_invalid_alloc_size('SELECT test_mcxt_bump_alloc_size(0, 0)');
SELECT expect_invalid_alloc_size('SELECT test_mcxt_bump_alloc_size(1, 0)');
SELECT expect_invalid_alloc_size('SELECT test_mcxt_bump_alloc_size(6, 0)');
SELECT expect_invalid_alloc_size('SELECT test_mcxt_bump_alloc_size(7, 0)');
SELECT expect_invalid_alloc_size('SELECT test_mcxt_bump_alloc_size(8, 0)');
SELECT expect_invalid_alloc_size('SELECT test_mcxt_bump_alloc_size(0, 1)');
SELECT expect_invalid_alloc_size('SELECT test_mcxt_bump_alloc_size(8, 1)');
SELECT expect_invalid_alloc_size('SELECT test_mcxt_bump_alloc_size(0, 3)');
SELECT expect_invalid_alloc_size('SELECT test_mcxt_bump_alloc_size(8, 3)');

-- GenerationAlloc wraparound near SIZE_MAX (SIZE_MAX, SIZE_MAX - 1, -6, -7, -8)
SELECT expect_invalid_alloc_size('SELECT test_mcxt_generation_alloc_size(0, 0)');
SELECT expect_invalid_alloc_size('SELECT test_mcxt_generation_alloc_size(1, 0)');
SELECT expect_invalid_alloc_size('SELECT test_mcxt_generation_alloc_size(6, 0)');
SELECT expect_invalid_alloc_size('SELECT test_mcxt_generation_alloc_size(7, 0)');
SELECT expect_invalid_alloc_size('SELECT test_mcxt_generation_alloc_size(8, 0)');
SELECT expect_invalid_alloc_size('SELECT test_mcxt_generation_alloc_size(0, 1)');
SELECT expect_invalid_alloc_size('SELECT test_mcxt_generation_alloc_size(8, 1)');
SELECT expect_invalid_alloc_size('SELECT test_mcxt_generation_alloc_size(0, 3)');
SELECT expect_invalid_alloc_size('SELECT test_mcxt_generation_alloc_size(8, 3)');

-- GenerationRealloc wraparound near SIZE_MAX
SELECT expect_invalid_alloc_size('SELECT test_mcxt_generation_realloc_size(0)');
SELECT expect_invalid_alloc_size('SELECT test_mcxt_generation_realloc_size(6)');
SELECT expect_invalid_alloc_size('SELECT test_mcxt_generation_realloc_size(7)');
SELECT expect_invalid_alloc_size('SELECT test_mcxt_generation_realloc_size(8)');

-- Boundary tests around allocChunkLimit (power-of-2 & non-power-of-2 blocks)
SELECT test_mcxt_chunk_limit_boundary();

-- Valid aligned allocations / reallocations
SELECT test_mcxt_aligned_valid();

DROP FUNCTION expect_invalid_alloc_size(text);
DROP EXTENSION test_mcxt;
