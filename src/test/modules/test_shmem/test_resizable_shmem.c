/*-------------------------------------------------------------------------
 *
 * test_resizable_shmem.c
 *		Helpers to test resizable shmem management routines
 *
 * Copyright (c) 2020-2026, PostgreSQL Global Development Group
 *
 * IDENTIFICATION
 *	  src/test/modules/test_shmem/test_resizable_shmem.c
 *
 *-------------------------------------------------------------------------
 */

#include "postgres.h"

#include <limits.h>

#include "fmgr.h"
#include "miscadmin.h"
#include "storage/fd.h"
#include "storage/pg_shmem.h"
#include "storage/shmem.h"
#include "test_resizable_shmem.h"
#include "utils/builtins.h"
#include "utils/guc.h"
#include "utils/injection_point.h"


/*
 * GUC variables controlling the size of the test structure and their defaults.
 * The defaults are intentionally low so that the tests other than resizing
 * tests use minimal shared memory.
 */
#define TEST_INITIAL_ENTRIES_DEFAULT		1
#define TEST_MAX_ENTRIES_DEFAULT			1024

static int	test_initial_entries = TEST_INITIAL_ENTRIES_DEFAULT;
static int	test_max_entries = TEST_MAX_ENTRIES_DEFAULT;


/*
 * Resizable test data structure stored in shared memory.
 *
 * The test performs resizing, reads or writes, only one at a time and never
 * concurrently. Hence, there is no need for locks in the test structure.
 */
#define TEST_ENTRY_SIZE			sizeof(int32)	/* Size of each entry */
typedef struct TestResizableShmemStruct
{
	/* Metadata */
	int32		num_entries;	/* Size of the data array */

	/* Data area - variable size */
	int32		data[FLEXIBLE_ARRAY_MEMBER];
} TestResizableShmemStruct;

static TestResizableShmemStruct *resizable_shmem = NULL;

/*
 * Request shared memory resources.
 */
static void
resizable_shmem_request(void *arg)
{
	Size		initial_size = add_size(offsetof(TestResizableShmemStruct, data),
										mul_size(test_initial_entries, TEST_ENTRY_SIZE));

/*
 * Create resizable structure on the platforms which support it. Otherwise create
 * as a fixed-size structure.
 */
#ifdef HAVE_RESIZABLE_SHMEM
	Size		max_size = add_size(offsetof(TestResizableShmemStruct, data),
									mul_size(test_max_entries, TEST_ENTRY_SIZE));
	Size		min_size = offsetof(TestResizableShmemStruct, data);
#else
	Size		max_size = 0;
	Size		min_size = 0;
#endif

	ShmemRequestStruct(.name = "resizable_shmem",
					   .size = initial_size,
					   .minimum_size = min_size,
					   .maximum_size = max_size,
					   .ptr = (void **) &resizable_shmem,
		);
}

/*
 * Initialize shared memory structure.
 */
static void
resizable_shmem_shmem_init(void *arg)
{
	Assert(resizable_shmem != NULL);

	resizable_shmem->num_entries = test_initial_entries;
	memset(resizable_shmem->data, 0, mul_size(test_initial_entries, TEST_ENTRY_SIZE));
}

/*
 * Attach to the already-allocated shared memory structure.
 */
static void
resizable_shmem_shmem_attach(void *arg)
{
	Assert(resizable_shmem != NULL);
}

static ShmemCallbacks resizable_shmem_callbacks = {
	.request_fn = resizable_shmem_request,
	.init_fn = resizable_shmem_shmem_init,
	.attach_fn = resizable_shmem_shmem_attach,
};

/*
 * Resize the shared memory structure to accommodate the specified number of
 * entries.
 *
 * Negative value for new_entries can be used to test resizing below the
 * minimum size.
 *
 * Returns true if the resize was successful, false if ShmemResizeStruct()
 * could not allocate the requested memory.  On platforms that do not support
 * resizable shared memory, ShmemResizeStruct() raises an error.
 */
PG_FUNCTION_INFO_V1(resizable_shmem_resize);
Datum
resizable_shmem_resize(PG_FUNCTION_ARGS)
{
	int32		new_entries = PG_GETARG_INT32(0);
	Size		new_size;

	if (!resizable_shmem)
		ereport(ERROR,
				errcode(ERRCODE_OBJECT_NOT_IN_PREREQUISITE_STATE),
				errmsg("resizable_shmem is not initialized"));

	if (new_entries < 0)
		new_size = 1;
	else
		new_size = add_size(offsetof(TestResizableShmemStruct, data),
							mul_size(new_entries, TEST_ENTRY_SIZE));
	if (!ShmemResizeStruct("resizable_shmem", new_size))
		PG_RETURN_BOOL(false);

	resizable_shmem->num_entries = new_entries;

	PG_RETURN_BOOL(true);
}

/*
 * Adjust memory address protection of the resizable shared memory structure
 * according to its current size in this backend.
 *
 * Usually an extension would perform this step after resizing the structure
 * across all backend in a synchronous fashion. But we provide a separate
 * function for tests to apply protection in each backend individually in each
 * backend and avoid the complexity of synchronization.
 */
PG_FUNCTION_INFO_V1(resizable_shmem_protect);
Datum
resizable_shmem_protect(PG_FUNCTION_ARGS)
{
	if (!resizable_shmem)
		ereport(ERROR,
				errcode(ERRCODE_OBJECT_NOT_IN_PREREQUISITE_STATE),
				errmsg("resizable_shmem is not initialized"));

	ShmemProtectStruct("resizable_shmem");
	PG_RETURN_VOID();
}

/*
 * Write the given integer value to all entries in the data array.
 */
PG_FUNCTION_INFO_V1(resizable_shmem_write);
Datum
resizable_shmem_write(PG_FUNCTION_ARGS)
{
	int32		entry_value = PG_GETARG_INT32(0);
	int32		i;

	if (!resizable_shmem)
		ereport(ERROR,
				errcode(ERRCODE_OBJECT_NOT_IN_PREREQUISITE_STATE),
				errmsg("resizable_shmem is not initialized"));

	for (i = 0; i < resizable_shmem->num_entries; i++)
		resizable_shmem->data[i] = entry_value;

	PG_RETURN_VOID();
}

/*
 * Check whether the first 'entry_count' entries all have the expected 'entry_value'.
 * Returns true if all match, false otherwise.
 */
PG_FUNCTION_INFO_V1(resizable_shmem_read);
Datum
resizable_shmem_read(PG_FUNCTION_ARGS)
{
	int32		entry_count = PG_GETARG_INT32(0);
	int32		entry_value = PG_GETARG_INT32(1);
	int32		i;

	if (resizable_shmem == NULL)
		ereport(ERROR,
				errcode(ERRCODE_OBJECT_NOT_IN_PREREQUISITE_STATE),
				errmsg("resizable_shmem is not initialized"));

	if (entry_count < 0 || entry_count > resizable_shmem->num_entries)
		ereport(ERROR,
				errcode(ERRCODE_INVALID_PARAMETER_VALUE),
				errmsg("entry_count %d is out of range (0..%d)", entry_count, resizable_shmem->num_entries));

	for (i = 0; i < entry_count; i++)
	{
		if (resizable_shmem->data[i] != entry_value)
			PG_RETURN_BOOL(false);
	}

	PG_RETURN_BOOL(true);
}

/*
 * Return the memory mapped against the main shared memory segment in this
 * backend.
 *
 * The VMA containing our resizable_shmem pointer identifies the start of the
 * main shared-memory segment.  mprotect() can split that mapping into adjacent
 * VMAs, so include adjacent VMAs that share the same shared/private flag,
 * inode, and pathname as the target VMA.
 */
PG_FUNCTION_INFO_V1(test_shmem_usage);
Datum
test_shmem_usage(PG_FUNCTION_ARGS)
{
	FILE	   *f;
	char		line[256];
	uintptr_t	target = (uintptr_t) resizable_shmem;
	bool		in_target_vma = false;
	bool		target_is_shared = false;
	unsigned long target_inode = 0;
	char		target_path[256] = "";
	bool		use_hugetlb = (huge_pages_status == HUGE_PAGES_ON);
	unsigned long prev_end = 0;
	long		total_rss_kb = 0;
	long		total_swap_kb = 0;
	long		total_shared_hugetlb_kb = 0;
	long		val;
	size_t		result;

	f = AllocateFile("/proc/self/smaps", "r");
	if (f == NULL)
		ereport(ERROR,
				errcode_for_file_access(),
				errmsg("could not open /proc/self/smaps: %m"));

	while (fgets(line, sizeof(line), f) != NULL)
	{
		unsigned long start;
		unsigned long end;
		unsigned long offset;
		unsigned long inode;
		char		perms[8];
		char		dev[16];
		char		path[256] = "";

		if (sscanf(line, "%lx-%lx %7s %lx %15s %lu %255[^\n]",
				   &start, &end, perms, &offset, dev, &inode, path) >= 6)
		{
			if (in_target_vma)
			{
				if (start != prev_end
					|| (perms[3] == 's') != target_is_shared
					|| inode != target_inode
					|| strcmp(path, target_path) != 0)
					break;

				elog(DEBUG1, "test_shmem smaps includes contiguous VMA: %.*s",
					 (int) strcspn(line, "\n"), line);
			}
			else if (target >= start && target < end)
			{
				in_target_vma = true;
				target_is_shared = (perms[3] == 's');
				target_inode = inode;
				strlcpy(target_path, path, sizeof(target_path));

				elog(DEBUG1, "test_shmem smaps includes target VMA: %.*s",
					 (int) strcspn(line, "\n"), line);
			}

			prev_end = end;
		}
		else if (in_target_vma)
		{
			if (use_hugetlb)
			{
				if (sscanf(line, "Shared_Hugetlb: %ld kB", &val) == 1)
					total_shared_hugetlb_kb += val;
			}
			else
			{
				if (sscanf(line, "Rss: %ld kB", &val) == 1)
					total_rss_kb += val;
				else if (sscanf(line, "Swap: %ld kB", &val) == 1)
					total_swap_kb += val;
			}
		}
	}

	FreeFile(f);

	if (use_hugetlb)
		result = mul_size(total_shared_hugetlb_kb, 1024);
	else
	{
		result = mul_size(total_rss_kb, 1024);
		result = add_size(result, mul_size(total_swap_kb, 1024));
	}

	PG_RETURN_INT64(result);
}

/*
 * Return the shared memory page size.
 */
PG_FUNCTION_INFO_V1(test_shmem_pagesize);
Datum
test_shmem_pagesize(PG_FUNCTION_ARGS)
{
	PG_RETURN_INT32(pg_get_shmem_pagesize());
}

/*
 * Access the first byte of the first whole page beyond the current size, which
 * should trigger a fault, if there's a hole at the place. Raise an error if such
 * a hole does not exist since we expect this function to be called to test the
 * fault.
 */
PG_FUNCTION_INFO_V1(resizable_shmem_access_beyond_size);
Datum
resizable_shmem_access_beyond_size(PG_FUNCTION_ARGS)
{
	text	   *mode_txt = PG_GETARG_TEXT_PP(0);
	const char *mode = text_to_cstring(mode_txt);
	bool		do_write;
	int32		sink = 0;
	Size		page_size = pg_get_shmem_pagesize();
	unsigned char *reserved_end;
	unsigned char *protected_start;

	if (!resizable_shmem)
		ereport(ERROR,
				errcode(ERRCODE_OBJECT_NOT_IN_PREREQUISITE_STATE),
				errmsg("resizable_shmem is not initialized"));

	if (strcmp(mode, "read") == 0)
		do_write = false;
	else if (strcmp(mode, "write") == 0)
		do_write = true;
	else
		ereport(ERROR,
				errcode(ERRCODE_INVALID_PARAMETER_VALUE),
				errmsg("mode must be \"read\" or \"write\""));

	/*
	 * Estimate the start of the memory hole after the current size based on
	 * the page size alignment and structure layout.
	 */
	protected_start = (unsigned char *) TYPEALIGN(page_size,
												  resizable_shmem->data + resizable_shmem->num_entries);
	reserved_end = (unsigned char *) TYPEALIGN_DOWN(page_size,
													resizable_shmem->data + test_max_entries);
	if (protected_start >= reserved_end)
		ereport(ERROR,
				(errcode(ERRCODE_OBJECT_NOT_IN_PREREQUISITE_STATE),
				 errmsg("resizable shared memory structure has no protected whole page")));

	if (do_write)
		*protected_start = 0xad;
	else
		sink = *protected_start;

	/*
	 * Return the read value so that the compiler doesn't optimize away the
	 * assignment to sink.
	 */
	PG_RETURN_INT32(sink);
}

/*
 * Register GUCs and shmem callbacks for the resizable shared memory
 * structure.  Called from _PG_init() in test_shmem.c.
 */
void
ResizableShmemInit(void)
{
	/* Resizable shared memory structures are not supported after startup. */
	if (!process_shared_preload_libraries_in_progress)
		return;

	DefineCustomIntVariable("resizable_shmem.initial_entries",
							"Initial number of entries in the test structure.",
							NULL,
							&test_initial_entries,
							TEST_INITIAL_ENTRIES_DEFAULT,
							1,
							INT_MAX,
							PGC_POSTMASTER,
							0,
							NULL, NULL, NULL);

	DefineCustomIntVariable("resizable_shmem.max_entries",
							"Maximum number of entries in the test structure.",
							NULL,
							&test_max_entries,
							TEST_MAX_ENTRIES_DEFAULT,
							1,
							INT_MAX,
							PGC_POSTMASTER,
							0,
							NULL, NULL, NULL);

	RegisterShmemCallbacks(&resizable_shmem_callbacks);
}

/* Injection point callback for simulating shared memory allocation failure. */
#ifdef USE_INJECTION_POINTS
extern PGDLLEXPORT void test_shmem_allocate_fail(const char *name,
												 const void *private_data,
												 void *arg);

void
test_shmem_allocate_fail(const char *name, const void *private_data, void *arg)
{
	bool	   *simulate_failure = (bool *) arg;

	*simulate_failure = true;
}
#endif
