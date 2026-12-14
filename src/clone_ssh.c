/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Copyright (c) 2019 Farhan Khan. All rights reserved.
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

#include <sys/param.h>
#include <assert.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <getopt.h>
#include <unistd.h>
#include <fcntl.h>
#include <fetch.h>
#include <errno.h>
#include <regex.h>
#include "lib/pack.h"
#include "lib/protocol.h"
#include "clone.h"

/* Match the ssh scheme */
int
match_ssh(struct clone_handler *chandler, char *uri)
{
#define MAXGROUPS 5
	regex_t gitpath;
	regmatch_t m[MAXGROUPS];
	int r;

	/* scp-style: [user@]host:path, the path may hold any character */
	r = regcomp(&gitpath, "^(([^@/:]+)@)?([^@/:]+):(.+)$", REG_EXTENDED);
	assert(r == 0);

	r = regexec(&gitpath, uri, MAXGROUPS, m, 0);
	regfree(&gitpath);
	/* "scheme://..." is a URL, not an scp-style path */
	if (r == 0 && strncmp(uri + m[4].rm_so, "//", 2) == 0)
		r = REG_NOMATCH;
	if (r == 0) {
		struct conn_ssh *conn_ssh = calloc(1, sizeof(struct conn_ssh));
		if (conn_ssh == NULL) {
			fprintf(stderr, "Unable to allocate memory\n");
			exit(ENOMEM);
		}
		/* The user is optional: without it, ssh picks the user */
		if (m[2].rm_so != -1)
			conn_ssh->ssh_user = strndup(uri+m[2].rm_so, m[2].rm_eo - m[2].rm_so);
		else
			conn_ssh->ssh_user = NULL;
		conn_ssh->ssh_host = strndup(uri+m[3].rm_so, m[3].rm_eo - m[3].rm_so);
		conn_ssh->ssh_path = strndup(uri+m[4].rm_so, m[4].rm_eo - m[4].rm_so);
		/* Would be taken as an ssh option */
		if (conn_ssh->ssh_host[0] == '-' ||
		    (conn_ssh->ssh_user && conn_ssh->ssh_user[0] == '-')) {
			fprintf(stderr, "fatal: strange hostname '%s' blocked\n",
			    conn_ssh->ssh_host);
			exit(128);
		}
		conn_ssh->port = SSH_PORT;
		conn_ssh->bpos = 0;
		conn_ssh->bsize = 0;
		conn_ssh->buf = NULL;

		conn_ssh->path = &conn_ssh->ssh_path;
		chandler->conn_data = conn_ssh;
		chandler->path = &conn_ssh->ssh_path;
#ifdef NDEBUG
	fprintf(stderr, "debug: Matched as ssh\n");
#endif
		return 1;
	}
	return 0;
}

void
setup_connection(struct clone_handler *chandler)
{
	struct conn_ssh *conn_ssh = chandler->conn_data;
	int filedes1[2], filedes2[2];
	char *command, *p;
	const char *s;
	size_t len;
	pid_t pid;

	/* Quote the path for the remote shell, as git does */
	len = strlen("git-upload-pack ''") + 1;
	for (s = conn_ssh->ssh_path; *s; s++)
		len += (*s == '\'') ? 4 : 1;
	command = malloc(len);
	if (command == NULL)
		goto out;
	p = command + strlcpy(command, "git-upload-pack '", len);
	for (s = conn_ssh->ssh_path; *s; s++) {
		if (*s == '\'') {
			memcpy(p, "'\\''", 4);
			p += 4;
		} else
			*p++ = *s;
	}
	*p++ = '\'';
	*p = '\0';

	if (pipe(filedes1) == -1)
		goto out;
	if (pipe(filedes2) == -1)
		goto out;

	pid = fork();
	if (pid == -1)
		goto out;

	if (pid == 0) {
		/* Keep stderr, for ssh's prompts and errors */
		if (dup2(filedes1[0], STDIN_FILENO) == -1 ||
		    dup2(filedes2[1], STDOUT_FILENO) == -1)
			_exit(127);
		close(filedes1[0]);
		close(filedes1[1]);
		close(filedes2[0]);
		close(filedes2[1]);
#ifdef NDEBUG
		fprintf(stderr, "debug: Executing /usr/bin/ssh %s%s %s %s\n",
		    conn_ssh->ssh_user ? "-l " : "",
		    conn_ssh->ssh_user ? conn_ssh->ssh_user : "",
		    conn_ssh->ssh_host, command);
#endif
		if (conn_ssh->ssh_user != NULL)
			execl("/usr/bin/ssh", "ssh", "-l", conn_ssh->ssh_user,
			    "--", conn_ssh->ssh_host, command, (char *)NULL);
		else
			execl("/usr/bin/ssh", "ssh", "--", conn_ssh->ssh_host,
			    command, (char *)NULL);
		/* Only reached if execl(3) failed */
		fprintf(stderr, "fatal: unable to run /usr/bin/ssh: %s\n",
		    strerror(errno));
		_exit(127);
	}

	close(filedes1[0]);
	close(filedes2[1]);
	conn_ssh->out = filedes1[1];
	conn_ssh->in = filedes2[0];
	conn_ssh->err = -1;
	free(command);

	return;
out:
	fprintf(stderr, "fatal: unable to set up the ssh connection: %s\n",
	    strerror(errno));
	exit(128);
}

/* funopen(3) read function, refilling conn_ssh->buf from the pipe */
static int
ssh_readfn(void *v, char *buf, int len)
{
	struct conn_ssh *conn_ssh = v;
	int b, rlen;

	if (len <= 0)
		return (0);

	if (conn_ssh->buf == NULL || conn_ssh->bpos >= conn_ssh->bsize) {
		struct pollfd pfd;

		conn_ssh->buf = realloc(conn_ssh->buf, len);
		if (conn_ssh->buf == NULL)
			return (-1);
		/* A server that sends nothing for this long is given up on */
		pfd.fd = conn_ssh->in;
		pfd.events = POLLIN;
		if (poll(&pfd, 1, CLONE_STALL_TIMEOUT * 1000) == 0) {
			fprintf(stderr, "fatal: the remote end sent nothing for %d "
			    "seconds\n", CLONE_STALL_TIMEOUT);
			exit(128);
		}
		b = read(conn_ssh->in, conn_ssh->buf, len);
		if (b <= 0) {
			/* EOF (0) or error (-1) */
			conn_ssh->bsize = 0;
			conn_ssh->bpos = 0;
			return (b);
		}
		conn_ssh->bsize = b;
		conn_ssh->bpos = 0;
	}

	rlen = conn_ssh->bsize - conn_ssh->bpos;
	if (len < rlen)
		rlen = len;

	memcpy(buf, conn_ssh->buf + conn_ssh->bpos, rlen);
	conn_ssh->bpos += rlen;

	return (rlen);
}

static int
ssh_writefn(void *v, const char *buf, int len)
{
	fprintf(stderr, "Writing currently unimplemented, exiting\n");
	exit(128);
	return (0);
}

FILE *
ssh_run_service(struct clone_handler *chandler, char *service)
{
	FILE *stream;

	setup_connection(chandler);
	stream = funopen(chandler->conn_data, ssh_readfn, ssh_writefn, NULL, NULL);

	if (stream == NULL) {
		fprintf(stderr, "Failed to open stream, exiting.\n");
		exit(-1);
	}

	return stream;
}

FILE *
ssh_get_pack_stream(struct clone_handler *chandler, char *content)
{
	struct conn_ssh *conn_ssh = chandler->conn_data;
	size_t len = strlen(content), done = 0;
	ssize_t w;
	FILE *stream;

	while (done < len) {
		w = write(conn_ssh->out, content + done, len - done);
		if (w <= 0) {
			fprintf(stderr, "fatal: unable to write to remote: %s\n",
			    strerror(errno));
			exit(128);
		}
		done += w;
	}
	/* Read through ssh_readfn, for its timeout and any data it holds */
	stream = funopen(conn_ssh, ssh_readfn, ssh_writefn, NULL, NULL);
	if (stream == NULL) {
		fprintf(stderr, "Failed to open stream, exiting.\n");
		exit(128);
	}
	return (stream);
}
