/*-------------------------------------------------------------------------
 *
 * ipci.c
 *	  POSTGRES inter-process communication initialization code.
 *
 * Portions Copyright (c) 1996-2026, PostgreSQL Global Development Group
 * Portions Copyright (c) 1994, Regents of the University of California
 *
 *
 * IDENTIFICATION
 *	  src/backend/storage/ipc/ipci.c
 *
 *-------------------------------------------------------------------------
 */
#include "postgres.h"

#include <unistd.h>

#include "miscadmin.h"
#include "pgstat.h"
#include "storage/dsm.h"
#include "storage/ipc.h"
#include "storage/lock.h"
#include "storage/pg_shmem.h"
#include "storage/proc.h"
#include "storage/shmem_internal.h"
#include "storage/subsystems.h"
#include "utils/guc.h"

/* GUCs */
int			shared_memory_type = DEFAULT_SHARED_MEMORY_TYPE;

shmem_startup_hook_type shmem_startup_hook = NULL;

static Size total_addin_request = 0;

/*
 * RequestAddinShmemSpace
 *		Request that extra shmem space be allocated for use by
 *		a loadable module.
 *
 * This may only be called via the shmem_request_hook of a library that is
 * loaded into the postmaster via shared_preload_libraries.  Calls from
 * elsewhere will fail.
 */
void
RequestAddinShmemSpace(Size size)
{
	if (!process_shmem_requests_in_progress)
		elog(FATAL, "cannot request additional shared memory outside shmem_request_hook");
	total_addin_request = add_size(total_addin_request, size);
}

/*
 * PlanShmemLayout
 *		Plan shared memory layout.
 *
 * Expected to be called only once after collecting all shared memory requests
 * but before allocating the shared memory segment at the startup or server
 * restart.
 *
 * It uses ShmemPlanRequestedLayout() to arrange the shared memory requests into
 * subsegments and adds the final subsegment for any additional memory not
 * covered by the requests.
 *
 * We take some care to ensure that the total size request doesn't overflow
 * size_t.  If this gets through, we don't need to be so careful during the
 * actual allocation phase.
 *
 * The returned list may be freed after the requested structures have been
 * initialized.
 */
List *
PlanShmemLayout(void)
{
	List	   *subsegments = ShmemPlanRequestedLayout();
	PGShmemSubsegment *last = llast(subsegments);
	size_t		fixed_addins;

	/*
	 * Size of the Postgres shared-memory block is estimated via moderately-
	 * accurate estimates for the big hogs, plus 100K for the stuff that's too
	 * small to bother with estimating.
	 *
	 * Also include additional requested shmem from preload libraries.
	 *
	 * Create a new subsegment for the additional memory if the last
	 * subsegment is resizable; we need every resizable structure to end the
	 * subsegment that contains it.
	 */
	if (last->maximum_end != last->minimum_end)
	{
		Size		start = last->maximum_end;

		last = palloc0(sizeof(PGShmemSubsegment));
		last->start = start;
		last->minimum_end = last->initial_end = last->maximum_end = start;
		subsegments = lappend(subsegments, last);
	}

	fixed_addins = add_size(100000, total_addin_request);
	last->initial_end = add_size(last->initial_end, fixed_addins);
	last->minimum_end = add_size(last->minimum_end, fixed_addins);
	last->maximum_end = add_size(last->maximum_end, fixed_addins);
	return subsegments;
}

#ifdef EXEC_BACKEND
/*
 * AttachSharedMemoryStructs
 *		Initialize a postmaster child process's access to shared memory
 *      structures.
 *
 * In !EXEC_BACKEND mode, we inherit everything through the fork, and this
 * isn't needed.
 */
void
AttachSharedMemoryStructs(void)
{
	/* InitProcess must've been called already */
	Assert(MyProc != NULL);
	Assert(IsUnderPostmaster);

	/*
	 * In EXEC_BACKEND mode, backends don't inherit the number of fast-path
	 * groups we calculated before setting the shmem up, so recalculate it.
	 */
	InitializeFastPathLocks();

	/* Establish pointers to all shared memory areas in this backend */
	ShmemAttachRequested();

	/*
	 * Now give loadable modules a chance to set up their shmem allocations
	 */
	if (shmem_startup_hook)
		shmem_startup_hook();
}
#endif

/*
 * CreateSharedMemoryAndSemaphores
 *		Creates and initializes shared memory and semaphores.
 *
 * The shared memory is laid out in subsegments specified in the input list.
 */
void
CreateSharedMemoryAndSemaphores(List *subsegments)
{
	PGShmemHeader *shim;
	PGShmemHeader *seghdr;
	int			subsegment_no = 0;

	Assert(!IsUnderPostmaster);

	foreach_ptr(PGShmemSubsegment, segment, subsegments)
	{
		elog(DEBUG3, "shared memory subsegment %d: initial size=%zu, minimum size=%zu, maximum size=%zu",
			 subsegment_no, segment->initial_end - segment->start,
			 segment->minimum_end - segment->start,
			 segment->maximum_end - segment->start);
		subsegment_no++;
	}

	/*
	 * Create the shmem segment.
	 *
	 * Reserve enough shared address space to accommodate every requested
	 * structure grown to its maximum size.
	 */
	seghdr = PGSharedMemoryCreate(subsegments, &shim);

	/*
	 * Make sure that huge pages are never reported as "unknown" while the
	 * server is running.
	 */
	Assert(strcmp("unknown",
				  GetConfigOption("huge_pages_status", false, false)) != 0);

	/*
	 * Set up shared memory allocation mechanism
	 */
	InitShmemAllocator(seghdr);

	/* Initialize all shmem areas */
	ShmemInitRequested();

	/* Initialize dynamic shared memory facilities. */
	dsm_postmaster_startup(shim);

	/*
	 * Now give loadable modules a chance to set up their shmem allocations
	 */
	if (shmem_startup_hook)
		shmem_startup_hook();

	/*
	 * Make the resizable shared memory structures inaccessible in the
	 * postmaster. Do this after initializing shared memory. See
	 * ShmemProtectResizableStructsInPM() for details.
	 */
	if (IsPostmasterEnvironment)
		ShmemProtectResizableStructsInPM();
}

/*
 * Early initialization of various subsystems, giving them a chance to
 * register their shared memory needs before the shared memory segment is
 * allocated.
 */
void
RegisterBuiltinShmemCallbacks(void)
{
	/*
	 * Call RegisterShmemCallbacks(...) on each subsystem listed in
	 * subsystemlist.h
	 */
#define PG_SHMEM_SUBSYSTEM(subsystem_callbacks) \
	RegisterShmemCallbacks(&(subsystem_callbacks));

#include "storage/subsystemlist.h"

#undef PG_SHMEM_SUBSYSTEM
}

/*
 * InitializeShmemGUCs
 *
 * This function initializes runtime-computed GUCs related to the amount of
 * shared memory required for the current configuration. The shared memory is
 * planned to be laid out per given subsegments list and the layout is expected
 * to be computed based on the current configuration.
 */
void
InitializeShmemGUCs(List *subsegments)
{
	char		buf[64];
	size_t		initial_b;
	size_t		min_b;
	size_t		max_b;
	size_t		hp_size;
	size_t		size_mb;
	Size		page_size;
#ifdef WIN32
	SYSTEM_INFO sysinfo;
#else
	long		os_page_size;
#endif

	max_b = ((PGShmemSubsegment *) llast(subsegments))->maximum_end;

	/*
	 * Compute the initial and minimum shared memory allocation requirements
	 * using default page size.
	 */
#ifdef WIN32
	GetSystemInfo(&sysinfo);
	page_size = sysinfo.dwPageSize;
#else
	os_page_size = sysconf(_SC_PAGESIZE);
	if (os_page_size <= 0)
		ereport(ERROR,
				(errcode(ERRCODE_SYSTEM_ERROR),
				 errmsg("could not determine system page size")));
	page_size = os_page_size;
#endif
	PGSharedMemoryProcessLayout(subsegments, page_size, NULL, &initial_b, &min_b);

	/* Round each size up to the nearest megabyte. */
	size_mb = add_size(initial_b, (1024 * 1024) - 1) / (1024 * 1024);
	sprintf(buf, "%zu", size_mb);
	SetConfigOption("shared_memory_initial_size", buf,
					PGC_INTERNAL, PGC_S_DYNAMIC_DEFAULT);

	size_mb = add_size(min_b, (1024 * 1024) - 1) / (1024 * 1024);
	sprintf(buf, "%zu", size_mb);
	SetConfigOption("shared_memory_minimum_size", buf,
					PGC_INTERNAL, PGC_S_DYNAMIC_DEFAULT);

	size_mb = add_size(max_b, (1024 * 1024) - 1) / (1024 * 1024);
	sprintf(buf, "%zu", size_mb);
	SetConfigOption("shared_memory_maximum_size", buf,
					PGC_INTERNAL, PGC_S_DYNAMIC_DEFAULT);

	/*
	 * Compute the initial and minimum shared memory allocation requirements
	 * using huge page size.
	 */
	GetHugePageSize(&hp_size, NULL);
	if (hp_size != 0)
	{
		size_t		hp_required;

		PGSharedMemoryProcessLayout(subsegments, hp_size, NULL,
									&initial_b, &min_b);

		hp_required = initial_b / hp_size + (initial_b % hp_size != 0);
		sprintf(buf, "%zu", hp_required);
		SetConfigOption("shared_memory_initial_size_in_huge_pages", buf,
						PGC_INTERNAL, PGC_S_DYNAMIC_DEFAULT);

		hp_required = min_b / hp_size + (min_b % hp_size != 0);
		sprintf(buf, "%zu", hp_required);
		SetConfigOption("shared_memory_minimum_size_in_huge_pages", buf,
						PGC_INTERNAL, PGC_S_DYNAMIC_DEFAULT);

		hp_required = max_b / hp_size + (max_b % hp_size != 0);
		sprintf(buf, "%zu", hp_required);
		SetConfigOption("shared_memory_maximum_size_in_huge_pages", buf,
						PGC_INTERNAL, PGC_S_DYNAMIC_DEFAULT);
	}

	sprintf(buf, "%d", ProcGlobalSemas());
	SetConfigOption("num_os_semaphores", buf, PGC_INTERNAL, PGC_S_DYNAMIC_DEFAULT);
}
