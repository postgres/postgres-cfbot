/*-------------------------------------------------------------------------
 *
 * relreclaim.c
 *	  Asynchronous background reclamation of unlinked relation segments.
 *
 * When defer_relation_unlink is enabled, mdunlinkfork() detaches eligible
 * segment files via rename(2) into flat files under each tablespace's
 * pgsql_tmp/ directory named:
 *
 *   pgsql_tmpdrop.<dbOid>.<relNumber>_<forkName>.<segno>.<startTs>.<pid>.<seq>
 *
 * Existing backup and verification tools skip pgsql_tmp/ automatically, and
 * same-filesystem rename(2) needs no foreground directory fsyncs (matching
 * mdunlinkfork() crash-durability semantics).  An auxiliary process
 * (B_REL_RECLAIMER) truncates each regular file to zero before unlinking
 * (bug #16663) and sleeps indefinitely when idle.  No lock is required:
 * truncate and unlink are idempotent and ENOENT is treated as success.
 *
 * Portions Copyright (c) 1996-2026, PostgreSQL Global Development Group
 * Portions Copyright (c) 1994, Regents of the University of California
 *
 * IDENTIFICATION
 *	  src/backend/storage/smgr/relreclaim.c
 *
 *-------------------------------------------------------------------------
 */
#include "postgres.h"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include "access/xlog_internal.h"
#include "catalog/pg_tablespace_d.h"
#include "common/file_utils.h"
#include "libpq/pqsignal.h"
#include "miscadmin.h"
#include "nodes/pg_list.h"
#include "pgstat.h"
#include "port/atomics.h"
#include "postmaster/auxprocess.h"
#include "postmaster/interrupt.h"
#include "postmaster/startup.h"
#include "storage/condition_variable.h"
#include "storage/fd.h"
#include "storage/ipc.h"
#include "storage/latch.h"
#include "storage/lwlock.h"
#include "storage/pmsignal.h"
#include "storage/proc.h"
#include "storage/procsignal.h"
#include "storage/relreclaim.h"
#include "storage/shmem.h"
#include "storage/spin.h"
#include "utils/injection_point.h"
#include "utils/memutils.h"
#include "utils/timestamp.h"
#include "utils/wait_event.h"

/* GUC */
bool		defer_relation_unlink = true;

#define RELRECLAIM_RETRY_INTERVAL_MS	60000L
#define RELRECLAIM_CHUNK_BYTES			((pgoff_t) 64 * 1024 * 1024)
#define RELRECLAIM_ENOSPC_MAX_ATTEMPTS	8
#define RELRECLAIM_RECENT_WINDOW_MS		5000

typedef struct RelReclaimCtlData
{
	slock_t		mutex;			/* protects worker_procno and work_pending */
	ProcNumber	worker_procno;
	bool		work_pending;
	pg_atomic_uint64 last_reclaim_ts;	/* last TimestampTz a file was freed */
} RelReclaimCtlData;

static RelReclaimCtlData *RelReclaimCtl = NULL;
static uint32 relreclaim_local_seq = 0;

static void RelReclaimShmemRequest(void *arg);
static void RelReclaimShmemInit(void *arg);

const ShmemCallbacks RelReclaimShmemCallbacks = {
	.request_fn = RelReclaimShmemRequest,
	.init_fn = RelReclaimShmemInit,
};

static void
RelReclaimShmemRequest(void *arg)
{
	ShmemRequestStruct(.name = "Relation Reclaimer Ctl",
					   .size = sizeof(RelReclaimCtlData),
					   .ptr = (void **) &RelReclaimCtl);
}

static void
RelReclaimShmemInit(void *arg)
{
	SpinLockInit(&RelReclaimCtl->mutex);
	RelReclaimCtl->worker_procno = INVALID_PROC_NUMBER;
	RelReclaimCtl->work_pending = false;
	pg_atomic_init_u64(&RelReclaimCtl->last_reclaim_ts, 0);
}

static inline bool
relreclaim_is_reclaim_filename(const char *name)
{
	return strncmp(name, PG_RELRECLAIM_FILE_PREFIX,
				   strlen(PG_RELRECLAIM_FILE_PREFIX)) == 0;
}

/*
 * Parse a pg_tblspc/ directory entry as a non-default, non-global tablespace
 * OID.  Rejects non-numeric names and reserved OIDs (1663, 1664).
 */
static Oid
relreclaim_parse_tblspc_oid(const char *name)
{
	Oid			spcOid;

	if (name[0] == '\0' || strspn(name, "0123456789") != strlen(name))
		return InvalidOid;

	spcOid = atooid(name);
	if (!OidIsValid(spcOid) ||
		spcOid == DEFAULTTABLESPACE_OID ||
		spcOid == GLOBALTABLESPACE_OID)
		return InvalidOid;

	return spcOid;
}

static void
relreclaim_wakeup_worker(void)
{
	ProcNumber	procno;

	SpinLockAcquire(&RelReclaimCtl->mutex);
	RelReclaimCtl->work_pending = true;
	procno = RelReclaimCtl->worker_procno;
	SpinLockRelease(&RelReclaimCtl->mutex);

	if (procno != INVALID_PROC_NUMBER)
		SetLatch(&GetPGProcByNumber(procno)->procLatch);
	else
		SendPostmasterSignal(PMSIGNAL_START_REL_RECLAIMER);
}

bool
RelReclaimCanDefer(RelFileLocatorBackend rlocator)
{
	return defer_relation_unlink &&
		IsUnderPostmaster &&
		!IsBinaryUpgrade &&
		!RelFileLocatorBackendIsTemp(rlocator) &&
		OidIsValid(rlocator.locator.spcOid) &&
		rlocator.locator.spcOid != GLOBALTABLESPACE_OID;
}

bool
RelReclaimDetachSegment(RelFileLocatorBackend rlocator, ForkNumber forknum,
						BlockNumber segno, const char *src_path)
{
	char		tmpdir[MAXPGPATH];
	char		dst_path[MAXPGPATH * 2];

	Assert(OidIsValid(rlocator.locator.spcOid) &&
		   rlocator.locator.spcOid != GLOBALTABLESPACE_OID);

	TempTablespacePath(tmpdir, rlocator.locator.spcOid);

	snprintf(dst_path, sizeof(dst_path),
			 "%s/%s%u.%u_%s.%u.%lld.%d.%u",
			 tmpdir, PG_RELRECLAIM_FILE_PREFIX,
			 rlocator.locator.dbOid, rlocator.locator.relNumber,
			 forkNames[forknum], segno,
			 (long long) MyStartTimestamp, MyProcPid,
			 ++relreclaim_local_seq);

	if (rename(src_path, dst_path) < 0)
	{
		int			save_errno = errno;

		if (save_errno == ENOENT)
		{
			if ((MakePGDirectory(tmpdir) == 0 || errno == EEXIST) &&
				rename(src_path, dst_path) == 0)
				goto detached;
			save_errno = errno;
		}

		/*
		 * Fall back silently to synchronous unlink when the segment already
		 * disappeared, when pgsql_tmp lives on another filesystem (EXDEV), or
		 * when the filesystem is full (ENOSPC).
		 */
		if (save_errno != ENOENT && save_errno != EXDEV &&
			save_errno != ENOSPC)
		{
			int			elevel = WARNING;

#ifdef WIN32
			if (save_errno == EACCES || save_errno == EBUSY)
				elevel = DEBUG1;
#endif
			errno = save_errno;
			ereport(elevel,
					errcode_for_file_access(),
					errmsg("could not detach relation segment \"%s\": %m",
						   src_path));
		}
		return false;
	}

detached:
	relreclaim_wakeup_worker();
	return true;
}

/*
 * Truncate (regular files only) and unlink a single detached segment file.
 * Returns true if the file is gone (including ENOENT), false on error.
 */
static bool
relreclaim_reclaim_file(const char *path, int elevel)
{
	struct stat st;
	bool		is_reg = false;

	if (AmRelReclaimerProcess())
		INJECTION_POINT("relreclaim-before-file", NULL);

	if (lstat(path, &st) == 0)
		is_reg = S_ISREG(st.st_mode);
	else if (errno == ENOENT)
		return true;
	else
	{
		ereport(elevel,
				errcode_for_file_access(),
				errmsg("could not stat file \"%s\": %m", path));
		return false;
	}

	/*
	 * Truncate regular files before unlinking so disk space is released even
	 * if another backend still holds an open descriptor.  Skip truncation for
	 * non-regular entries (such as a stray symlink) so we never follow them,
	 * and always proceed to unlink() even if pg_truncate() fails (for example
	 * ENOSPC on a full copy-on-write filesystem).
	 *
	 * In B_REL_RECLAIMER, step down from the tail in RELRECLAIM_CHUNK_BYTES
	 * increments so shutdown requests and ProcSignalBarriers are absorbed
	 * promptly even on large fragmented files.  Because reclamation is
	 * lock-free, a concurrent inline drainer may truncate and unlink the same
	 * file between chunks; any transient sparse re-extension before unlink
	 * completes is benign and immediately removed.
	 */
	if (is_reg && st.st_size > 0)
	{
		pgoff_t		cur_size = (pgoff_t) st.st_size;

		while (cur_size > 0)
		{
			pgoff_t		target = (AmRelReclaimerProcess() &&
								  cur_size > RELRECLAIM_CHUNK_BYTES) ?
				(cur_size - RELRECLAIM_CHUNK_BYTES) : 0;
			int			ret;

			pgstat_report_wait_start(WAIT_EVENT_DATA_FILE_TRUNCATE);
			ret = pg_truncate(path, target);
			pgstat_report_wait_end();

			if (ret < 0)
			{
				if (errno == ENOENT)
					return true;
				ereport(elevel,
						errcode_for_file_access(),
						errmsg("could not truncate file \"%s\": %m", path));
				break;
			}

			cur_size = target;
			if (cur_size > 0)
				ProcessMainLoopInterrupts();
		}
	}

	if (unlink(path) < 0)
	{
		if (errno != ENOENT)
		{
			ereport(elevel,
					errcode_for_file_access(),
					errmsg("could not remove file \"%s\": %m", path));
			return false;
		}
	}
	else if (RelReclaimCtl != NULL)
		pg_atomic_write_u64(&RelReclaimCtl->last_reclaim_ts,
							(uint64) GetCurrentTimestamp());

	return true;
}

/*
 * Reclaim all detached segment files in one tablespace's pgsql_tmp directory.
 * Returns true if the directory is clean, false if any I/O error occurred.
 */
bool
RelReclaimDrainTablespace(Oid spcOid, int elevel)
{
	char		tmpdir[MAXPGPATH];
	DIR		   *dir;
	struct dirent *de;
	List	   *names = NIL;
	bool		ok = true;
	int			file_elevel = elevel;

	Assert(OidIsValid(spcOid) && spcOid != GLOBALTABLESPACE_OID);

	TempTablespacePath(tmpdir, spcOid);

	dir = AllocateDir(tmpdir);
	if (dir == NULL)
	{
		if (errno == ENOENT)
			return true;
		ereport(elevel,
				errcode_for_file_access(),
				errmsg("could not open directory \"%s\": %m", tmpdir));
		return false;
	}

	/*
	 * Snapshot matching filenames and close the directory handle before doing
	 * any truncate/unlink calls so DIR handles are never held across slow I/O
	 * (required on Windows for rmdir() and avoids readdir() skips).
	 */
	for (;;)
	{
		errno = 0;
		de = readdir(dir);
		if (de == NULL)
		{
			if (errno != 0)
			{
				ok = false;
				ereport(elevel,
						errcode_for_file_access(),
						errmsg("could not read directory \"%s\": %m", tmpdir));
			}
			break;
		}

		if (relreclaim_is_reclaim_filename(de->d_name))
			names = lappend(names, pstrdup(de->d_name));
	}

	FreeDir(dir);

	foreach_ptr(char, name, names)
	{
		char		path[MAXPGPATH * 2];

		if (AmRelReclaimerProcess())
			ProcessMainLoopInterrupts();
		else if (AmStartupProcess())
			ProcessStartupProcInterrupts();
		else
			CHECK_FOR_INTERRUPTS();

		snprintf(path, sizeof(path), "%s/%s", tmpdir, name);

		if (!relreclaim_reclaim_file(path, file_elevel))
		{
			ok = false;
			file_elevel = DEBUG1;
		}
	}

	list_free_deep(names);
	return ok;
}

/*
 * Scan base/pgsql_tmp and every tablespace's pgsql_tmp directory.
 */
static bool
relreclaim_drain_all(int elevel)
{
	bool		ok;
	DIR		   *dir;
	struct dirent *de;
	List	   *spc_oids = NIL;

	ok = RelReclaimDrainTablespace(DEFAULTTABLESPACE_OID, elevel);

	dir = AllocateDir(PG_TBLSPC_DIR);
	if (dir == NULL)
	{
		if (errno == ENOENT)
			return ok;
		ereport(elevel,
				errcode_for_file_access(),
				errmsg("could not open directory \"%s\": %m", PG_TBLSPC_DIR));
		return false;
	}

	for (;;)
	{
		Oid			spcOid;

		errno = 0;
		de = readdir(dir);
		if (de == NULL)
		{
			if (errno != 0)
			{
				ok = false;
				ereport(elevel,
						errcode_for_file_access(),
						errmsg("could not read directory \"%s\": %m",
							   PG_TBLSPC_DIR));
			}
			break;
		}

		spcOid = relreclaim_parse_tblspc_oid(de->d_name);
		if (OidIsValid(spcOid))
			spc_oids = lappend_oid(spc_oids, spcOid);
	}

	FreeDir(dir);

	foreach_oid(spcOid, spc_oids)
	{
		if (!RelReclaimDrainTablespace(spcOid, elevel))
			ok = false;
	}

	list_free(spc_oids);
	return ok;
}

/*
 * Lock-free, allocation-free helper for RelReclaimTryFreeSpace().
 *
 * Uses raw POSIX opendir/readdir/closedir (and raw open/ftruncate/close on
 * Windows rather than pg_truncate(), which goes through OpenTransientFile())
 * with no palloc, no LWLocks, no ereport, and no CHECK_FOR_INTERRUPTS so it
 * is safe inside critical sections (XLogWrite, XLogFileInitInternal) and
 * while relation segment pointers or buffer locks are held in md.c.
 */
static void
relreclaim_free_space_in_dir(const char *tmpdir, int64 needed_bytes,
							 int64 *freed_bytes, int *removed_files,
							 bool *saw_enoent)
{
	int			removed;

	do
	{
		DIR		   *dir;
		struct dirent *de;

		removed = 0;
		dir = opendir(tmpdir);
		if (dir == NULL)
			return;

		while (*freed_bytes < needed_bytes && (de = readdir(dir)) != NULL)
		{
			char		path[MAXPGPATH * 2];
			struct stat st;
			int64		size = 0;
			bool		truncated = false;

			if (!relreclaim_is_reclaim_filename(de->d_name))
				continue;

			snprintf(path, sizeof(path), "%s/%s", tmpdir, de->d_name);

			if (lstat(path, &st) != 0)
			{
				if (errno == ENOENT)
					*saw_enoent = true;
				continue;
			}

			if (S_ISREG(st.st_mode) && st.st_size > 0)
			{
				size = (int64) st.st_size;
				pgstat_report_wait_start(WAIT_EVENT_DATA_FILE_TRUNCATE);
#ifdef WIN32
				{
					int			fd = open(path, O_RDWR | PG_BINARY, 0);

					if (fd >= 0)
					{
						if (ftruncate(fd, 0) == 0)
							truncated = true;
						close(fd);
					}
					else if (errno == ENOENT)
						*saw_enoent = true;
				}
#else
				if (pg_truncate(path, 0) == 0)
					truncated = true;
				else if (errno == ENOENT)
					*saw_enoent = true;
#endif
				pgstat_report_wait_end();
			}

			/*
			 * Always unlink even if truncate failed (e.g. COW ENOSPC).  Count
			 * bytes toward needed_bytes only when truncate succeeded, because
			 * unlink alone cannot free space if another backend still holds
			 * the file open.
			 */
			if (unlink(path) == 0)
				removed++;
			else if (errno == ENOENT)
				*saw_enoent = true;

			if (truncated)
				*freed_bytes += size;
		}

		closedir(dir);
		*removed_files += removed;
	} while (*freed_bytes < needed_bytes && removed > 0);
}

#ifndef WIN32
static bool
relreclaim_same_device(const char *path, dev_t target_dev)
{
	struct stat st;

	return (stat(path, &st) == 0 && st.st_dev == target_dev);
}
#endif

/*
 * Synchronously reclaim up to at least needed_bytes of deferred relation
 * segments on the same filesystem after an ENOSPC error.  Tries spcOid first
 * (when valid), then falls back to base/pgsql_tmp and other tablespaces on
 * the same device (including pg_wal or temp_tablespaces via target_path).
 *
 * Returns true if the caller should retry the failing operation.  On POSIX
 * where st_dev confirms same-filesystem progress, retries continue while
 * files are actually freed (avoiding false ENOSPC under heavy writer
 * contention).  When 0 bytes are freed on the first attempt, grants one retry
 * only if an ENOENT race was observed or another process reclaimed a deferred
 * file within RELRECLAIM_RECENT_WINDOW_MS.  Preserves errno.
 */
bool
RelReclaimTryFreeSpace(Oid spcOid, const char *target_path,
					   int64 needed_bytes, int *attempts)
{
	int			save_errno = errno;
	char		tmpdir[MAXPGPATH];
	int64		freed = 0;
	int			removed_files = 0;
	bool		saw_enoent = false;
	bool		have_dev = false;
	bool		should_retry = false;
	DIR		   *tblspc_dir;
	struct dirent *de;
#ifndef WIN32
	dev_t		target_dev = 0;
	struct stat tst;
#endif

	if (*attempts < 0)
		return false;

	if (needed_bytes <= 0)
		needed_bytes = BLCKSZ;

#ifndef WIN32
	if (target_path != NULL)
	{
		if (stat(target_path, &tst) == 0)
		{
			target_dev = tst.st_dev;
			have_dev = true;
		}
	}
	else if (OidIsValid(spcOid) && spcOid != GLOBALTABLESPACE_OID)
	{
		char		spc_dir[MAXPGPATH];

		if (spcOid == DEFAULTTABLESPACE_OID)
			strlcpy(spc_dir, "base", sizeof(spc_dir));
		else
			snprintf(spc_dir, sizeof(spc_dir), "%s/%u/%s",
					 PG_TBLSPC_DIR, spcOid, TABLESPACE_VERSION_DIRECTORY);

		if (stat(spc_dir, &tst) == 0)
		{
			target_dev = tst.st_dev;
			have_dev = true;
		}
	}
#endif

	if (OidIsValid(spcOid) && spcOid != GLOBALTABLESPACE_OID)
	{
		TempTablespacePath(tmpdir, spcOid);
#ifndef WIN32
		if (!have_dev || relreclaim_same_device(tmpdir, target_dev))
#endif
			relreclaim_free_space_in_dir(tmpdir, needed_bytes, &freed,
										 &removed_files, &saw_enoent);
	}

	if (freed < needed_bytes && spcOid != DEFAULTTABLESPACE_OID)
	{
		TempTablespacePath(tmpdir, DEFAULTTABLESPACE_OID);
#ifndef WIN32
		if (!have_dev || relreclaim_same_device(tmpdir, target_dev))
#endif
			relreclaim_free_space_in_dir(tmpdir, needed_bytes, &freed,
										 &removed_files, &saw_enoent);
	}

	if (freed < needed_bytes)
	{
		tblspc_dir = opendir(PG_TBLSPC_DIR);
		if (tblspc_dir != NULL)
		{
			while (freed < needed_bytes && (de = readdir(tblspc_dir)) != NULL)
			{
				Oid			other_spc = relreclaim_parse_tblspc_oid(de->d_name);

				if (!OidIsValid(other_spc) || other_spc == spcOid)
					continue;

				TempTablespacePath(tmpdir, other_spc);
#ifndef WIN32
				if (have_dev && !relreclaim_same_device(tmpdir, target_dev))
					continue;
#endif
				relreclaim_free_space_in_dir(tmpdir, needed_bytes, &freed,
											 &removed_files, &saw_enoent);
			}
			closedir(tblspc_dir);
		}
	}

#ifndef WIN32

	/*
	 * Separate volumes in a shared storage pool (ZFS datasets, btrfs
	 * subvolumes, APFS volumes) share free space but differ in st_dev.  WAL
	 * ENOSPC causes a PANIC, so before giving up there, try pending files on
	 * other devices once.
	 */
	if (have_dev && freed == 0 && removed_files == 0 && *attempts == 0 &&
		target_path != NULL && strcmp(target_path, XLOGDIR) == 0)
	{
		TempTablespacePath(tmpdir, DEFAULTTABLESPACE_OID);
		relreclaim_free_space_in_dir(tmpdir, needed_bytes, &freed,
									 &removed_files, &saw_enoent);
		if (freed < needed_bytes &&
			(tblspc_dir = opendir(PG_TBLSPC_DIR)) != NULL)
		{
			while (freed < needed_bytes && (de = readdir(tblspc_dir)) != NULL)
			{
				Oid			other_spc = relreclaim_parse_tblspc_oid(de->d_name);

				if (!OidIsValid(other_spc))
					continue;

				TempTablespacePath(tmpdir, other_spc);
				relreclaim_free_space_in_dir(tmpdir, needed_bytes, &freed,
											 &removed_files, &saw_enoent);
			}
			closedir(tblspc_dir);
		}
		if (freed > 0 || removed_files > 0)
		{
			if (RelReclaimCtl != NULL)
				pg_atomic_write_u64(&RelReclaimCtl->last_reclaim_ts,
									(uint64) GetCurrentTimestamp());
			*attempts = -1;
			errno = save_errno;
			return true;
		}
	}
#endif

	if (freed > 0 || removed_files > 0)
	{
		if (RelReclaimCtl != NULL)
			pg_atomic_write_u64(&RelReclaimCtl->last_reclaim_ts,
								(uint64) GetCurrentTimestamp());
		if (have_dev || *attempts < RELRECLAIM_ENOSPC_MAX_ATTEMPTS)
		{
			(*attempts)++;
			should_retry = true;
		}
	}
	else
	{
		bool		recent = false;

		if (RelReclaimCtl != NULL)
		{
			uint64		last_ts = pg_atomic_read_u64(&RelReclaimCtl->last_reclaim_ts);

			if (last_ts != 0 &&
				!TimestampDifferenceExceeds((TimestampTz) last_ts,
											GetCurrentTimestamp(),
											RELRECLAIM_RECENT_WINDOW_MS))
				recent = true;
		}

		if (saw_enoent || recent)
		{
			*attempts = -1;
			should_retry = true;
		}
	}

	errno = save_errno;
	return should_retry;
}

static void
relreclaim_worker_onexit(int code, Datum arg)
{
	bool		need_restart = false;

	if (RelReclaimCtl == NULL)
		return;

	SpinLockAcquire(&RelReclaimCtl->mutex);
	if (RelReclaimCtl->worker_procno == MyProcNumber)
	{
		RelReclaimCtl->worker_procno = INVALID_PROC_NUMBER;
		need_restart = RelReclaimCtl->work_pending;
	}
	SpinLockRelease(&RelReclaimCtl->mutex);

	if (need_restart && !ShutdownRequestPending)
		SendPostmasterSignal(PMSIGNAL_START_REL_RECLAIMER);
}

void
RelReclaimMain(const void *startup_data, size_t startup_data_len)
{
	sigjmp_buf	local_sigjmp_buf;
	MemoryContext reclaimer_context;
	volatile bool had_error = false;
	volatile bool need_error_sleep = false;
	volatile TimestampTz last_warn_time = 0;

	Assert(startup_data_len == 0);

	AuxiliaryProcessMainCommon();

	pqsignal(SIGHUP, SignalHandlerForConfigReload);
	pqsignal(SIGINT, PG_SIG_IGN);
	pqsignal(SIGTERM, SignalHandlerForShutdownRequest);
	pqsignal(SIGALRM, PG_SIG_IGN);
	pqsignal(SIGPIPE, PG_SIG_IGN);
	pqsignal(SIGUSR1, procsignal_sigusr1_handler);
	pqsignal(SIGUSR2, PG_SIG_IGN);

	reclaimer_context = AllocSetContextCreate(TopMemoryContext,
											  "Relation Reclaimer",
											  ALLOCSET_DEFAULT_SIZES);
	MemoryContextSwitchTo(reclaimer_context);

	before_shmem_exit(relreclaim_worker_onexit, 0);

	if (sigsetjmp(local_sigjmp_buf, 1) != 0)
	{
		error_context_stack = NULL;
		HOLD_INTERRUPTS();
		EmitErrorReport();
		LWLockReleaseAll();
		ConditionVariableCancelSleep();
		pgstat_report_wait_end();
		ReleaseAuxProcessResources(false);
		AtEOXact_Files(false);
		AtEOXact_HashTables(false);
		MemoryContextSwitchTo(reclaimer_context);
		FlushErrorState();
		MemoryContextReset(reclaimer_context);
		RESUME_INTERRUPTS();

		had_error = true;
		need_error_sleep = true;
		last_warn_time = GetCurrentTimestamp();
	}

	PG_exception_stack = &local_sigjmp_buf;
	sigprocmask(SIG_SETMASK, &UnBlockSig, NULL);

	if (need_error_sleep)
	{
		need_error_sleep = false;
		ResetLatch(MyLatch);
		ProcessMainLoopInterrupts();
		(void) WaitLatch(MyLatch,
						 WL_LATCH_SET | WL_TIMEOUT | WL_EXIT_ON_PM_DEATH,
						 RELRECLAIM_RETRY_INTERVAL_MS,
						 WAIT_EVENT_REL_RECLAIMER_MAIN);
	}

	SpinLockAcquire(&RelReclaimCtl->mutex);
	RelReclaimCtl->worker_procno = MyProcNumber;
	SpinLockRelease(&RelReclaimCtl->mutex);

	for (;;)
	{
		bool		ok;
		bool		should_exit = false;
		int			pass_elevel;

		ResetLatch(MyLatch);
		ProcessMainLoopInterrupts();

		/* Clear work_pending before scanning so new renames re-arm it */
		SpinLockAcquire(&RelReclaimCtl->mutex);
		RelReclaimCtl->work_pending = false;
		SpinLockRelease(&RelReclaimCtl->mutex);

		if (had_error &&
			!TimestampDifferenceExceeds(last_warn_time,
										GetCurrentTimestamp(),
										RELRECLAIM_RETRY_INTERVAL_MS))
			pass_elevel = DEBUG1;
		else
			pass_elevel = WARNING;

		ok = relreclaim_drain_all(pass_elevel);

		MemoryContextReset(reclaimer_context);
		ProcessMainLoopInterrupts();

		if (!ok)
		{
			if (pass_elevel == WARNING)
				last_warn_time = GetCurrentTimestamp();
			had_error = true;
		}
		else
			had_error = false;

		/*
		 * Check whether more work arrived during our scan, and when disabled
		 * and clean, clear worker_procno atomically before exiting so a
		 * concurrent producer cannot lose a wakeup.
		 */
		SpinLockAcquire(&RelReclaimCtl->mutex);
		if (RelReclaimCtl->work_pending)
		{
			SpinLockRelease(&RelReclaimCtl->mutex);
			continue;
		}
		if (!defer_relation_unlink && ok)
		{
			RelReclaimCtl->worker_procno = INVALID_PROC_NUMBER;
			should_exit = true;
		}
		SpinLockRelease(&RelReclaimCtl->mutex);

		if (should_exit)
			proc_exit(0);

		/*
		 * Sleep until a producer detaches a segment, a signal arrives, or
		 * (after an I/O error) the retry interval elapses.  New producer
		 * wakeups always interrupt error backoff immediately so healthy
		 * tablespaces are not delayed by a single unremovable file.
		 */
		(void) WaitLatch(MyLatch,
						 WL_LATCH_SET | WL_EXIT_ON_PM_DEATH |
						 (had_error ? WL_TIMEOUT : 0),
						 RELRECLAIM_RETRY_INTERVAL_MS,
						 WAIT_EVENT_REL_RECLAIMER_MAIN);
	}
}
