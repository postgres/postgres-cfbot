/*-------------------------------------------------------------------------
 *
 * shell_archive.c
 *
 * This archiving function uses a user-specified shell command (the
 * archive_command GUC) to copy write-ahead log files.  It is used as the
 * default, but other modules may define their own custom archiving logic.
 *
 * Copyright (c) 2022-2026, PostgreSQL Global Development Group
 *
 * IDENTIFICATION
 *	  src/backend/archive/shell_archive.c
 *
 *-------------------------------------------------------------------------
 */
#include "postgres.h"

#include <fcntl.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

#include "access/xlog.h"
#include "access/xlog_internal.h"
#include "archive/archive_module.h"
#include "archive/shell_archive.h"
#include "common/percentrepl.h"
#include "libpq/pqsignal.h"
#include "miscadmin.h"
#include "pgstat.h"
#ifndef WIN32
#include "postmaster/fork_process.h"
#endif
#include "storage/ipc.h"
#include "storage/latch.h"
#include "utils/timestamp.h"
#include "utils/wait_event.h"

/* Must match archive_async_max GUC max. */
#define SHELL_OUTSTANDING_MAX	64

static bool shell_archive_configured(ArchiveModuleState *state);
static bool shell_archive_file(ArchiveModuleState *state,
							   const char *file,
							   const char *path);
static void shell_archive_shutdown(ArchiveModuleState *state);

#ifndef WIN32
static bool shell_archive_submit(ArchiveModuleState *state,
								 const char *file,
								 const char *path);
static bool shell_archive_poll(ArchiveModuleState *state,
							   const char **file,
							   ArchiveResultStatus *status,
							   long timeout_ms);
static void shell_archive_cancel(ArchiveModuleState *state);

static void shell_sigchld_handler(SIGNAL_ARGS);
static void shell_prepare_child(void);
static bool shell_command_has_file_placeholders(const char *cmd);
static void shell_reset_child(void);
static void shell_kill_child(void);
static bool shell_child_alive(void);
static bool shell_ensure_child(void);
static bool shell_spawn_child(void);
static int shell_write_line(const char *line);
static bool shell_read_line(char *buf, size_t buflen, long timeout_ms);
static bool shell_outstanding_add(const char *file);
static bool shell_outstanding_remove(const char *file);
static void shell_fail_outstanding(void);
static bool shell_take_retry(const char **file, ArchiveResultStatus *status);
static bool shell_parse_result(const char *line, char *file, size_t filelen,
							   ArchiveResultStatus *status);
#endif

static const ArchiveModuleCallbacks shell_archive_sync_callbacks = {
	.check_configured_cb = shell_archive_configured,
	.archive_file_cb = shell_archive_file,
	.shutdown_cb = shell_archive_shutdown
};

#ifndef WIN32
static const ArchiveModuleCallbacks shell_archive_async_callbacks = {
	.check_configured_cb = shell_archive_configured,
	.shutdown_cb = shell_archive_shutdown,
	.submit_cb = shell_archive_submit,
	.poll_cb = shell_archive_poll,
	.cancel_cb = shell_archive_cancel
};

static pid_t shell_child_pid = 0;
static int	shell_to_child = -1;
static int	shell_from_child = -1;
static bool shell_sigchld_armed = false;
static char shell_inbuf[MAXPGPATH];
static int	shell_inlen = 0;
static char shell_result_file[MAX_XFN_CHARS + 1];
static char shell_outstanding[SHELL_OUTSTANDING_MAX][MAX_XFN_CHARS + 1];
static int	shell_noutstanding = 0;
static bool shell_report_retry = false;
#endif

const ArchiveModuleCallbacks *
shell_archive_init(void)
{
#ifndef WIN32
	if (XLogArchiveCommandPersistent)
		return &shell_archive_async_callbacks;
#endif
	return &shell_archive_sync_callbacks;
}

static bool
shell_archive_configured(ArchiveModuleState *state)
{
	(void) state;

	if (XLogArchiveCommand[0] == '\0')
	{
		arch_module_check_errdetail("\"%s\" is not set.",
									"archive_command");
		return false;
	}

#ifndef WIN32
	if (XLogArchiveCommandPersistent &&
		shell_command_has_file_placeholders(XLogArchiveCommand))
	{
		arch_module_check_errdetail("\"archive_command\" must not contain %%f or %%p when \"archive_command_persistent\" is on.");
		return false;
	}
#endif
	return true;
}

static bool
shell_archive_file(ArchiveModuleState *state, const char *file,
				   const char *path)
{
	char	   *xlogarchcmd;
	char	   *nativePath = NULL;
	int			rc;

	if (path)
	{
		nativePath = pstrdup(path);
		make_native_path(nativePath);
	}

	xlogarchcmd = replace_percent_placeholders(XLogArchiveCommand,
											   "archive_command", "fp",
											   file, nativePath);

	ereport(DEBUG3,
			(errmsg_internal("executing archive command \"%s\"",
							 xlogarchcmd)));

	fflush(NULL);
	pgstat_report_wait_start(WAIT_EVENT_ARCHIVE_COMMAND);
	rc = system(xlogarchcmd);
	pgstat_report_wait_end();

	if (rc != 0)
	{
		/*
		 * If either the shell itself, or a called command, died on a signal,
		 * abort the archiver.  We do this because system() ignores SIGINT and
		 * SIGQUIT while waiting; so a signal is very likely something that
		 * should have interrupted us too.  Also die if the shell got a hard
		 * "command not found" type of error.  If we overreact it's no big
		 * deal, the postmaster will just start the archiver again.
		 */
		int			lev = wait_result_is_any_signal(rc, true) ? FATAL : LOG;

		if (WIFEXITED(rc))
		{
			ereport(lev,
					(errmsg("archive command failed with exit code %d",
							WEXITSTATUS(rc)),
					 errdetail("The failed archive command was: %s",
							   xlogarchcmd)));
		}
		else if (WIFSIGNALED(rc))
		{
#if defined(WIN32)
			ereport(lev,
					(errmsg("archive command was terminated by exception 0x%X",
							WTERMSIG(rc)),
					 errhint("See C include file \"ntstatus.h\" for a description of the hexadecimal value."),
					 errdetail("The failed archive command was: %s",
							   xlogarchcmd)));
#else
			ereport(lev,
					(errmsg("archive command was terminated by signal %d: %s",
							WTERMSIG(rc), pg_strsignal(WTERMSIG(rc))),
					 errdetail("The failed archive command was: %s",
							   xlogarchcmd)));
#endif
		}
		else
		{
			ereport(lev,
					(errmsg("archive command exited with unrecognized status %d",
							rc),
					 errdetail("The failed archive command was: %s",
							   xlogarchcmd)));
		}
		pfree(xlogarchcmd);

		return false;
	}
	pfree(xlogarchcmd);

	elog(DEBUG1, "archived write-ahead log file \"%s\"", file);
	return true;
}

#ifndef WIN32

static bool
shell_command_has_file_placeholders(const char *cmd)
{
	const char *p;

	for (p = cmd; *p != '\0'; p++)
	{
		if (p[0] != '%')
			continue;
		if (p[1] == '%')
		{
			p++;
			continue;
		}
		if (p[1] == 'f' || p[1] == 'p')
			return true;
		if (p[1] != '\0')
			p++;
	}
	return false;
}

static void
shell_sigchld_handler(SIGNAL_ARGS)
{
	int			save_errno = errno;

	SetLatch(MyLatch);
	errno = save_errno;
}

static void
shell_prepare_child(void)
{
	int			sigs[] = {
		SIGHUP, SIGINT, SIGTERM, SIGQUIT, SIGALRM,
		SIGPIPE, SIGUSR1, SIGUSR2, SIGCHLD
	};
	int			i;

	for (i = 0; i < lengthof(sigs); i++)
		pqsignal(sigs[i], PG_SIG_DFL);
	sigprocmask(SIG_SETMASK, &UnBlockSig, NULL);

	/*
	 * Become a process group leader so cancel/shutdown can signal the shell
	 * and any grandchildren it forked.  On Debian, /bin/sh is dash and does
	 * not exec a simple command, so kill(shell_pid) alone leaves the helper
	 * alive.  Match postmaster's treatment of children that called setsid().
	 */
#ifdef HAVE_SETSID
	if (setsid() < 0)
		_exit(126);
#endif
}

static void
shell_reset_child(void)
{
	if (shell_to_child >= 0)
	{
		close(shell_to_child);
		shell_to_child = -1;
	}
	if (shell_from_child >= 0)
	{
		close(shell_from_child);
		shell_from_child = -1;
	}
	shell_child_pid = 0;
	shell_inlen = 0;
}

/*
 * Signal the persistent helper.  Like postmaster's signal_child(), send the
 * signal both to the direct child and to its process group so grandchildren
 * (e.g. dash forking instead of exec'ing the helper) are covered.
 */
static void
shell_signal_child(int signal)
{
	if (kill(shell_child_pid, signal) < 0 && errno != ESRCH)
		ereport(LOG,
				(errmsg("could not signal archive command: %m")));
#ifdef HAVE_SETSID
	if (kill(-shell_child_pid, signal) < 0 && errno != ESRCH)
		ereport(LOG,
				(errmsg("could not signal archive command process group: %m")));
#endif
}

static void
shell_kill_child(void)
{
	int			status;
	int			tries;

	if (shell_child_pid > 0)
	{
		/* Close stdin first so helpers that read until EOF can exit. */
		if (shell_to_child >= 0)
		{
			close(shell_to_child);
			shell_to_child = -1;
		}

		shell_signal_child(SIGTERM);

		for (tries = 0; tries < 10; tries++)
		{
			pid_t		done = waitpid(shell_child_pid, &status, WNOHANG);

			if (done == shell_child_pid || (done < 0 && errno != EINTR))
				break;
			if (done < 0 && errno == EINTR)
				continue;

			pg_usleep(10000L);
		}

		if (waitpid(shell_child_pid, &status, WNOHANG) == 0)
		{
			shell_signal_child(SIGKILL);
			while (waitpid(shell_child_pid, &status, WNOHANG) == 0)
				pg_usleep(10000L);
		}
	}
	shell_reset_child();
}

static bool
shell_child_alive(void)
{
	int			status;
	pid_t		done;

	if (shell_child_pid <= 0)
		return false;

	for (;;)
	{
		done = waitpid(shell_child_pid, &status, WNOHANG);
		if (!(done < 0 && errno == EINTR))
			break;
	}

	if (done == 0)
		return true;

	if (done == shell_child_pid)
	{
		if (status != 0)
			ereport(LOG,
					(errmsg("persistent archive command failed: %s",
							wait_result_to_str(status))));
	}
	else if (done < 0)
		ereport(LOG,
				(errmsg("could not wait for archive command: %m")));

	shell_reset_child();
	return false;
}

static bool
shell_outstanding_add(const char *file)
{
	int			i;

	if (shell_noutstanding >= XLogArchiveAsyncMax ||
		shell_noutstanding >= SHELL_OUTSTANDING_MAX)
		return false;

	for (i = 0; i < shell_noutstanding; i++)
	{
		if (strcmp(shell_outstanding[i], file) == 0)
			return false;
	}

	strlcpy(shell_outstanding[shell_noutstanding], file,
			sizeof(shell_outstanding[0]));
	shell_noutstanding++;
	return true;
}

static bool
shell_outstanding_remove(const char *file)
{
	int			i;

	for (i = 0; i < shell_noutstanding; i++)
	{
		if (strcmp(shell_outstanding[i], file) == 0)
		{
			if (i < --shell_noutstanding)
				strlcpy(shell_outstanding[i],
						shell_outstanding[shell_noutstanding],
						sizeof(shell_outstanding[0]));
			return true;
		}
	}
	return false;
}

static void
shell_fail_outstanding(void)
{
	if (shell_noutstanding > 0)
		shell_report_retry = true;
	shell_kill_child();
}

static bool
shell_take_retry(const char **file, ArchiveResultStatus *status)
{
	if (!shell_report_retry || shell_noutstanding <= 0)
		return false;

	shell_noutstanding--;
	strlcpy(shell_result_file, shell_outstanding[shell_noutstanding],
			sizeof(shell_result_file));
	if (shell_noutstanding == 0)
		shell_report_retry = false;
	*file = shell_result_file;
	*status = ARCHIVE_RESULT_RETRY;
	return true;
}

/*
 * Write one protocol line to the helper.
 * Returns 1 on success, 0 on backpressure (EAGAIN), -1 on hard error.
 */
static int
shell_write_line(const char *line)
{
	size_t		len = strlen(line);
	size_t		off = 0;

	while (off < len)
	{
		ssize_t		rc = write(shell_to_child, line + off, len - off);

		if (rc < 0)
		{
			if (errno == EINTR)
				continue;
			/*
			 * Backpressure is only safe before any bytes of this line were
			 * queued.  A partial line would desynchronize the protocol.
			 */
			if ((errno == EAGAIN || errno == EWOULDBLOCK) && off == 0)
				return 0;
			ereport(LOG,
					(errmsg("could not write to archive command: %m")));
			return -1;
		}
		off += (size_t) rc;
	}
	return 1;
}

static bool
shell_read_line(char *buf, size_t buflen, long timeout_ms)
{
	TimestampTz deadline = 0;
	bool		have_deadline = false;

	if (timeout_ms > 0)
	{
		deadline = GetCurrentTimestamp() + timeout_ms * 1000;
		have_deadline = true;
	}

	if (!shell_sigchld_armed)
	{
		pqsignal(SIGCHLD, shell_sigchld_handler);
		shell_sigchld_armed = true;
	}

	for (;;)
	{
		char	   *nl;
		long		wait_ms;
		int			rc;
		ssize_t		nread;

		nl = memchr(shell_inbuf, '\n', shell_inlen);
		if (nl != NULL)
		{
			size_t		linelen = nl - shell_inbuf;

			if (linelen >= buflen)
			{
				ereport(LOG,
						(errmsg("archive command response line too long")));
				shell_fail_outstanding();
				return false;
			}
			memcpy(buf, shell_inbuf, linelen);
			buf[linelen] = '\0';
			if (linelen > 0 && buf[linelen - 1] == '\r')
				buf[linelen - 1] = '\0';
			linelen++;
			shell_inlen -= linelen;
			memmove(shell_inbuf, shell_inbuf + linelen, shell_inlen);
			return true;
		}

		if (shell_report_retry)
			return false;
		if (!shell_child_alive())
		{
			shell_fail_outstanding();
			return false;
		}

		if (have_deadline)
		{
			long		secs;
			int			usecs;

			if (TimestampDifferenceExceeds(deadline, GetCurrentTimestamp(), 0))
				return false;
			TimestampDifference(GetCurrentTimestamp(), deadline, &secs, &usecs);
			wait_ms = secs * 1000 + usecs / 1000;
			if (wait_ms <= 0)
				wait_ms = 1;
		}
		else
			wait_ms = 0;

		rc = WaitLatchOrSocket(MyLatch,
							  WL_LATCH_SET | WL_TIMEOUT |
							  WL_SOCKET_READABLE | WL_EXIT_ON_PM_DEATH,
							  shell_from_child,
							  wait_ms,
							  WAIT_EVENT_ARCHIVE_COMMAND);
		ResetLatch(MyLatch);

		if (!(rc & WL_SOCKET_READABLE))
		{
			if (!have_deadline)
				return false;
			continue;
		}

		if (shell_inlen >= (int) sizeof(shell_inbuf))
		{
			ereport(LOG,
					(errmsg("archive command response line too long")));
			shell_fail_outstanding();
			return false;
		}

		nread = read(shell_from_child, shell_inbuf + shell_inlen,
					 sizeof(shell_inbuf) - shell_inlen);
		if (nread < 0)
		{
			if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)
				continue;
			ereport(LOG,
					(errmsg("could not read from archive command: %m")));
			shell_fail_outstanding();
			return false;
		}
		if (nread == 0)
		{
			shell_fail_outstanding();
			return false;
		}
		shell_inlen += (int) nread;

		if (!have_deadline)
		{
			nl = memchr(shell_inbuf, '\n', shell_inlen);
			if (nl == NULL)
				return false;
		}
	}
}

static bool
shell_parse_result(const char *line, char *file, size_t filelen,
				   ArchiveResultStatus *status)
{
	const char *file_start;
	const char *file_end;
	const char *result;
	size_t		n;

	if (strncmp(line, "archived\t", 9) != 0)
		return false;

	file_start = line + 9;
	file_end = strchr(file_start, '\t');
	if (file_end == NULL || file_end == file_start)
		return false;

	n = file_end - file_start;
	if (n >= filelen)
		return false;
	memcpy(file, file_start, n);
	file[n] = '\0';

	result = file_end + 1;
	if (strcmp(result, "ok") == 0)
		*status = ARCHIVE_RESULT_SUCCESS;
	else if (strcmp(result, "retry") == 0)
		*status = ARCHIVE_RESULT_RETRY;
	else if (strcmp(result, "fail") == 0)
		*status = ARCHIVE_RESULT_FAIL;
	else
		return false;
	return true;
}

static bool
shell_spawn_child(void)
{
	int			inpipe[2];
	int			outpipe[2];
	pid_t		pid;

	if (pipe(inpipe) < 0)
	{
		ereport(LOG,
				(errcode_for_socket_access(),
				 errmsg("could not create pipe for archive command: %m")));
		return false;
	}
	if (pipe(outpipe) < 0)
	{
		ereport(LOG,
				(errcode_for_socket_access(),
				 errmsg("could not create pipe for archive command: %m")));
		close(inpipe[0]);
		close(inpipe[1]);
		return false;
	}

	fflush(NULL);
	pid = fork_process();
	if (pid == 0)
	{
		shell_prepare_child();
		close(inpipe[1]);
		close(outpipe[0]);
		if (dup2(inpipe[0], STDIN_FILENO) < 0 ||
			dup2(outpipe[1], STDOUT_FILENO) < 0)
			_exit(126);
		close(inpipe[0]);
		close(outpipe[1]);
		execl("/bin/sh", "sh", "-c", XLogArchiveCommand, (char *) NULL);
		_exit(127);
	}

	close(inpipe[0]);
	close(outpipe[1]);
	if (pid < 0)
	{
		ereport(LOG,
				(errmsg("could not fork archive command: %m")));
		close(inpipe[1]);
		close(outpipe[0]);
		return false;
	}

	shell_child_pid = pid;
	shell_to_child = inpipe[1];
	shell_from_child = outpipe[0];
	shell_inlen = 0;
	if (!pg_set_noblock(shell_to_child) ||
		!pg_set_noblock(shell_from_child))
	{
		ereport(LOG,
				(errmsg("could not set nonblocking mode for archive command pipe: %m")));
		shell_kill_child();
		return false;
	}

	ereport(DEBUG1,
			(errmsg_internal("started persistent archive command \"%s\"",
							 XLogArchiveCommand)));
	return true;
}

static bool
shell_ensure_child(void)
{
	if (shell_child_pid > 0)
	{
		if (shell_child_alive())
			return true;

		shell_fail_outstanding();
		if (shell_report_retry)
			return false;
	}
	return shell_spawn_child();
}

static bool
shell_archive_submit(ArchiveModuleState *state,
					 const char *file,
					 const char *path)
{
	char		line[MAXPGPATH + MAX_XFN_CHARS + 32];
	char		nativePath[MAXPGPATH];

	(void) state;

	if (shell_report_retry)
		return false;
	if (shell_noutstanding >= XLogArchiveAsyncMax)
		return false;
	if (!shell_ensure_child())
		return false;

	strlcpy(nativePath, path, sizeof(nativePath));
	make_native_path(nativePath);

	if (!shell_outstanding_add(file))
		return false;

	snprintf(line, sizeof(line), "archive\t%s\t%s\n", file, nativePath);
	switch (shell_write_line(line))
	{
		case 1:
			return true;
		case 0:
			/* Pipe full: leave helper alone and ask caller to back off. */
			shell_outstanding_remove(file);
			return false;
		default:
			shell_outstanding_remove(file);
			shell_fail_outstanding();
			return false;
	}
}

static bool
shell_archive_poll(ArchiveModuleState *state, const char **file,
				   ArchiveResultStatus *status, long timeout_ms)
{
	char		line[MAXPGPATH];

	(void) state;

	if (shell_take_retry(file, status))
		return true;

	if (shell_child_pid <= 0)
	{
		if (shell_noutstanding > 0)
		{
			shell_fail_outstanding();
			return shell_take_retry(file, status);
		}
		return false;
	}

	if (!shell_read_line(line, sizeof(line), timeout_ms))
		return shell_take_retry(file, status);

	if (!shell_parse_result(line, shell_result_file, sizeof(shell_result_file),
						   status) ||
		!shell_outstanding_remove(shell_result_file))
	{
		ereport(LOG,
				(errmsg("archive command sent bad response \"%s\"", line)));
		shell_fail_outstanding();
		return shell_take_retry(file, status);
	}

	*file = shell_result_file;
	if (*status == ARCHIVE_RESULT_SUCCESS)
		elog(DEBUG1, "archived write-ahead log file \"%s\"", shell_result_file);
	return true;
}

static void
shell_archive_cancel(ArchiveModuleState *state)
{
	(void) state;
	shell_noutstanding = 0;
	shell_report_retry = false;
	shell_kill_child();
}

#endif										/* !WIN32 */

static void
shell_archive_shutdown(ArchiveModuleState *state)
{
	(void) state;
#ifndef WIN32
	shell_archive_cancel(state);
#endif
	elog(DEBUG1, "archiver process shutting down");
}
