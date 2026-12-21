/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Copyright (c) 2026 Farhan Khan. All rights reserved.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 * 1. Redistributions of source code must retain the above copyright
 *    notice, this list of conditions and the following disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in the
 *    documentation and/or other materials provided with the distribution.
 *
 * THIS SOFTWARE IS PROVIDED BY THE AUTHOR AND CONTRIBUTORS ``AS IS'' AND
 * ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
 * IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE
 * ARE DISCLAIMED.  IN NO EVENT SHALL THE AUTHOR OR CONTRIBUTORS BE LIABLE
 * FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL
 * DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS
 * OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION)
 * HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT
 * LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY
 * OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF
 * SUCH DAMAGE.
 */


/*
 * Send standard output through less, as git does when it pages
 */

#include <sys/param.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <errno.h>
#include <signal.h>
#include <spawn.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "pager.h"

#define PAGER_PROGRAM		"less"

extern char **environ;

static volatile pid_t	pager_pid = -1;
static pid_t		pager_owner = -1;	/* The process it writes for */
static volatile bool	pager_stderr;

/* Signals to wait for the pager on before dying of them */
static const int pager_signals[] = {
	SIGHUP, SIGINT, SIGQUIT, SIGPIPE, SIGTERM
};

/*
 * Close the pipe so the pager sees the end, then wait for it to quit.
 * Safe in a signal handler.
 */
static void
pager_wait(void)
{
	int saved = errno;
	pid_t pid = pager_pid;

	/* A forked child must not close the pager's pipe or wait for it */
	if (pid == -1 || getpid() != pager_owner)
		return;
	pager_pid = -1;
	close(STDOUT_FILENO);
	if (pager_stderr)
		close(STDERR_FILENO);
	while (waitpid(pid, NULL, 0) == -1 && errno == EINTR)
		;
	errno = saved;
}

static void
pager_atexit(void)
{
	fflush(stdout);
	fflush(stderr);
	pager_wait();
}

/* Let the pager finish, then die of the signal as we would have */
static void
pager_signal(int sig)
{
	pager_wait();
	signal(sig, SIG_DFL);
	raise(sig);
}

/* The environment for the pager: ours, with less told how to behave */
static char **
pager_environ(void)
{
	static char less[] = "LESS=FRX", lv[] = "LV=-c";
	char **env;
	size_t nenv = 0, slot = 0;

	while (environ[nenv] != NULL)
		nenv++;
	env = calloc(nenv + 3, sizeof(*env));
	if (env == NULL) {
		fprintf(stderr, "Unable to allocate memory\n");
		exit(ENOMEM);
	}
	for (size_t k = 0; k < nenv; k++)
		env[slot++] = environ[k];
	/* Keep what the user set, as git does */
	if (getenv("LESS") == NULL)
		env[slot++] = less;
	if (getenv("LV") == NULL)
		env[slot++] = lv;
	env[slot] = NULL;
	return (env);
}

/*
 * Start less and send standard output into it, and standard error too if
 * that is a terminal. At exit wait for less to quit.
 */
void
pager_start(void)
{
	posix_spawn_file_actions_t actions;
	struct sigaction sa;
	char *argv[] = { PAGER_PROGRAM, NULL }, **env;
	int fds[2], error;
	pid_t pid;

	if (pager_pid != -1)
		return;
	fflush(stdout);
	fflush(stderr);
	if (pipe(fds) == -1) {
		fprintf(stderr, "fatal: unable to create pipe for the pager: "
		    "%s\n", strerror(errno));
		exit(128);
	}

	posix_spawn_file_actions_init(&actions);
	posix_spawn_file_actions_adddup2(&actions, fds[0], STDIN_FILENO);
	if (fds[0] != STDIN_FILENO)
		posix_spawn_file_actions_addclose(&actions, fds[0]);
	posix_spawn_file_actions_addclose(&actions, fds[1]);
	env = pager_environ();
	error = posix_spawnp(&pid, PAGER_PROGRAM, &actions, NULL, argv, env);
	posix_spawn_file_actions_destroy(&actions);
	free(env);
	close(fds[0]);
	if (error != 0) {
		close(fds[1]);
		fprintf(stderr, "fatal: cannot exec '%s': %s\n", PAGER_PROGRAM,
		    strerror(error));
		fprintf(stderr, "fatal: unable to execute pager '%s'\n",
		    PAGER_PROGRAM);
		exit(128);
	}

	if (dup2(fds[1], STDOUT_FILENO) == -1) {
		fprintf(stderr, "fatal: unable to send output to the pager: "
		    "%s\n", strerror(errno));
		exit(128);
	}
	if (isatty(STDERR_FILENO) && dup2(fds[1], STDERR_FILENO) != -1)
		pager_stderr = true;
	if (fds[1] != STDOUT_FILENO && fds[1] != STDERR_FILENO)
		close(fds[1]);
	pager_pid = pid;
	pager_owner = getpid();

	atexit(pager_atexit);
	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = pager_signal;
	sigemptyset(&sa.sa_mask);
	for (size_t i = 0; i < nitems(pager_signals); i++)
		sigaction(pager_signals[i], &sa, NULL);
}
