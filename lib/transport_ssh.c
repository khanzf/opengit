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
#include <sys/wait.h>
#include <assert.h>
#include <ctype.h>
#include <signal.h>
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
#include <stdbool.h>
#include "pack.h"
#include "protocol.h"
#include "transport.h"

/* Holds ssh connection data */
struct conn_ssh {
	int		  fdout;
	int		  fdin;
	int		  fderr;

	char		 *ssh_user;
	char		 *ssh_host;
	char		 *ssh_port;	// NULL: ssh picks the port
	char		 *ssh_path;
	int		  in;
	int		  out;
	int		  err;

	char		**path;

	int		  bsize;
	char		 *buf;
	int		  bpos;
};

/* The ssh child, ended at exit so it never outlives ogit */
static pid_t ssh_pid = -1;
static pid_t ssh_owner = -1;	/* The process that started ssh */
static bool ssh_kill_registered = false;

/* atexit(3): ends ssh if it is still running, then reaps it */
static void
ssh_kill(void)
{
	/* Only the process that started ssh ends it, not a forked child */
	if (ssh_pid == -1 || getpid() != ssh_owner)
		return;
	if (waitpid(ssh_pid, NULL, WNOHANG) == 0) {
		(void)kill(ssh_pid, SIGKILL);
		(void)waitpid(ssh_pid, NULL, 0);
	}
	ssh_pid = -1;
}

/* A copy of len bytes of src, with its %XX escapes decoded as git does */
static char *
ssh_url_decode(const char *src, size_t len)
{
	char hex[3], *out, *dst;
	size_t i;

	out = dst = malloc(len + 1);
	if (out == NULL) {
		fprintf(stderr, "Unable to allocate memory\n");
		exit(ENOMEM);
	}
	for (i = 0; i < len; i++) {
		if (src[i] == '%' && i + 2 < len &&
		    isxdigit((unsigned char)src[i + 1]) &&
		    isxdigit((unsigned char)src[i + 2])) {
			hex[0] = src[i + 1];
			hex[1] = src[i + 2];
			hex[2] = '\0';
			*dst = (char)strtol(hex, NULL, 16);
			if (*dst == '\0') {
				fprintf(stderr, "fatal: URL holds an encoded "
				    "NUL byte\n");
				exit(128);
			}
			dst++;
			i += 2;
		} else
			*dst++ = src[i];
	}
	*dst = '\0';
	return (out);
}

/*
 * Parses ssh://[user@]host[:port]/path (or git+ssh://, ssh+git://).
 * Returns false if uri is not such a URL.
 */
static bool
ssh_parse_url(struct conn_ssh *conn_ssh, const char *uri)
{
	static const char *schemes[] = { "ssh://", "git+ssh://", "ssh+git://" };
	const char *auth, *host, *hostend, *after, *path, *s;
	size_t i, schemelen = 0;

	for (i = 0; i < nitems(schemes); i++) {
		schemelen = strlen(schemes[i]);
		if (strncmp(uri, schemes[i], schemelen) == 0)
			break;
	}
	if (i == nitems(schemes))
		return (false);

	auth = uri + schemelen;
	path = strchr(auth, '/');
	if (path == NULL) {
		fprintf(stderr, "fatal: no path specified; see 'git help pull' "
		    "for valid url syntax\n");
		exit(128);
	}

	/* The user ends at the last '@', as ssh splits it */
	host = auth;
	for (s = auth; s < path; s++)
		if (*s == '@')
			host = s + 1;
	if (host - auth > 1)
		conn_ssh->ssh_user = ssh_url_decode(auth, host - auth - 1);

	/* An IPv6 address is in brackets, as it holds ':' */
	if (*host == '[') {
		hostend = memchr(host, ']', path - host);
		if (hostend == NULL)
			goto bad;
		conn_ssh->ssh_host = ssh_url_decode(host + 1,
		    hostend - host - 1);
		after = hostend + 1;
	} else {
		hostend = memchr(host, ':', path - host);
		if (hostend == NULL)
			hostend = path;
		conn_ssh->ssh_host = ssh_url_decode(host, hostend - host);
		after = hostend;
	}
	if (conn_ssh->ssh_host[0] == '\0')
		goto bad;

	/* An empty port, as in "host:/path", leaves the choice to ssh */
	if (after < path) {
		if (*after != ':')
			goto bad;
		after++;
		if (after < path) {
			conn_ssh->ssh_port = strndup(after, path - after);
			if (conn_ssh->ssh_port == NULL) {
				fprintf(stderr, "Unable to allocate memory\n");
				exit(ENOMEM);
			}
			for (s = conn_ssh->ssh_port; isdigit((unsigned char)*s);
			    s++)
				;
			if (*s != '\0' || s - conn_ssh->ssh_port > 5 ||
			    atoi(conn_ssh->ssh_port) < 1 ||
			    atoi(conn_ssh->ssh_port) > 65535) {
				fprintf(stderr, "fatal: strange port '%s' "
				    "blocked\n", conn_ssh->ssh_port);
				exit(128);
			}
		}
	}

	/* "/~user/repo" is relative to a home directory, as in git */
	if (path[1] == '~')
		path++;
	conn_ssh->ssh_path = ssh_url_decode(path, strlen(path));
	return (true);
bad:
	fprintf(stderr, "fatal: invalid ssh URL '%s'\n", uri);
	exit(128);
}

/* Match the ssh scheme: an ssh:// URL, or scp-style [user@]host:path */
int
ssh_match(struct transport_handler *chandler, char *uri)
{
#define MAXGROUPS 5
	struct conn_ssh *conn_ssh;
	regex_t gitpath;
	regmatch_t groups[MAXGROUPS];
	int ret;

	conn_ssh = calloc(1, sizeof(struct conn_ssh));
	if (conn_ssh == NULL) {
		fprintf(stderr, "Unable to allocate memory\n");
		exit(ENOMEM);
	}

	if (!ssh_parse_url(conn_ssh, uri)) {
		/* scp-style: [user@]host:path, any characters in the path */
		ret = regcomp(&gitpath, "^(([^@/:]+)@)?([^@/:]+):(.+)$",
		    REG_EXTENDED);
		assert(ret == 0);

		ret = regexec(&gitpath, uri, MAXGROUPS, groups, 0);
		regfree(&gitpath);
		/* "scheme://..." is a URL, not an scp-style path */
		if (ret == 0 && strncmp(uri + groups[4].rm_so, "//", 2) == 0)
			ret = REG_NOMATCH;
		if (ret != 0) {
			free(conn_ssh);
			return (0);
		}
		/* The user is optional: without it, ssh picks the user */
		if (groups[2].rm_so != -1)
			conn_ssh->ssh_user = strndup(uri + groups[2].rm_so,
			    groups[2].rm_eo - groups[2].rm_so);
		conn_ssh->ssh_host = strndup(uri + groups[3].rm_so,
		    groups[3].rm_eo - groups[3].rm_so);
		conn_ssh->ssh_path = strndup(uri + groups[4].rm_so,
		    groups[4].rm_eo - groups[4].rm_so);
		if (conn_ssh->ssh_host == NULL || conn_ssh->ssh_path == NULL ||
		    (groups[2].rm_so != -1 && conn_ssh->ssh_user == NULL)) {
			fprintf(stderr, "Unable to allocate memory\n");
			exit(ENOMEM);
		}
	}

	/* Would be taken as an ssh option */
	if (conn_ssh->ssh_host[0] == '-' ||
	    (conn_ssh->ssh_user && conn_ssh->ssh_user[0] == '-')) {
		fprintf(stderr, "fatal: strange hostname '%s' blocked\n",
		    conn_ssh->ssh_host);
		exit(128);
	}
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

static void
ssh_setup_connection(struct transport_handler *chandler)
{
	struct conn_ssh *conn_ssh = chandler->conn_data;
	int filedes1[2], filedes2[2];
	char *command, *cursor;
	const char *s;
	char *args[10];
	size_t len;
	pid_t pid;
	int nargs;

	/* Quote the path for the remote shell, as git does */
	len = strlen("git-upload-pack ''") + 1;
	for (s = conn_ssh->ssh_path; *s; s++)
		len += (*s == '\'') ? 4 : 1;
	command = malloc(len);
	if (command == NULL)
		goto out;
	cursor = command + strlcpy(command, "git-upload-pack '", len);
	for (s = conn_ssh->ssh_path; *s; s++) {
		if (*s == '\'') {
			memcpy(cursor, "'\\''", 4);
			cursor += 4;
		} else
			*cursor++ = *s;
	}
	*cursor++ = '\'';
	*cursor = '\0';

	if (pipe(filedes1) == -1)
		goto out;
	if (pipe(filedes2) == -1)
		goto out;

	/* A retry (with ".git" added) replaces the earlier ssh */
	ssh_kill();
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
		nargs = 0;
		args[nargs++] = "ssh";
		if (conn_ssh->ssh_port != NULL) {
			args[nargs++] = "-p";
			args[nargs++] = conn_ssh->ssh_port;
		}
		if (conn_ssh->ssh_user != NULL) {
			args[nargs++] = "-l";
			args[nargs++] = conn_ssh->ssh_user;
		}
		args[nargs++] = "--";
		args[nargs++] = conn_ssh->ssh_host;
		args[nargs++] = command;
		args[nargs] = NULL;
#ifdef NDEBUG
		fprintf(stderr, "debug: Executing /usr/bin/ssh");
		for (n = 1; args[n] != NULL; n++)
			fprintf(stderr, " %s", args[n]);
		fprintf(stderr, "\n");
#endif
		execv("/usr/bin/ssh", args);
		/* Only reached if execv(3) failed */
		fprintf(stderr, "fatal: unable to run /usr/bin/ssh: %s\n",
		    strerror(errno));
		_exit(127);
	}

	/* A stalled or failed clone must not leave ssh running */
	if (!ssh_kill_registered) {
		atexit(ssh_kill);
		ssh_kill_registered = true;
	}
	ssh_pid = pid;
	ssh_owner = getpid();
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
ssh_readfn(void *cookie, char *buf, int len)
{
	struct conn_ssh *conn_ssh = cookie;
	int nread, rlen;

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
		if (poll(&pfd, 1, TRANSPORT_STALL_TIMEOUT * 1000) == 0) {
			fprintf(stderr, "fatal: the remote end sent nothing for %d "
			    "seconds\n", TRANSPORT_STALL_TIMEOUT);
			exit(128);
		}
		nread = read(conn_ssh->in, conn_ssh->buf, len);
		if (nread <= 0) {
			/* EOF (0) or error (-1) */
			conn_ssh->bsize = 0;
			conn_ssh->bpos = 0;
			return (nread);
		}
		conn_ssh->bsize = nread;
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
ssh_writefn(void *cookie, const char *buf, int len)
{
	fprintf(stderr, "Writing currently unimplemented, exiting\n");
	exit(128);
	return (0);
}

FILE *
ssh_run_service(struct transport_handler *chandler, char *service)
{
	FILE *stream;

	ssh_setup_connection(chandler);
	stream = funopen(chandler->conn_data, ssh_readfn, ssh_writefn, NULL, NULL);

	if (stream == NULL) {
		fprintf(stderr, "Failed to open stream, exiting.\n");
		exit(-1);
	}

	return stream;
}

FILE *
ssh_get_pack_stream(struct transport_handler *chandler, char *content)
{
	struct conn_ssh *conn_ssh = chandler->conn_data;
	size_t len = strlen(content), done = 0;
	ssize_t nwritten;
	FILE *stream;

	while (done < len) {
		nwritten = write(conn_ssh->out, content + done, len - done);
		if (nwritten <= 0) {
			fprintf(stderr, "fatal: unable to write to remote: %s\n",
			    strerror(errno));
			exit(128);
		}
		done += nwritten;
	}
	/* Read through ssh_readfn, for its timeout and any data it holds */
	stream = funopen(conn_ssh, ssh_readfn, ssh_writefn, NULL, NULL);
	if (stream == NULL) {
		fprintf(stderr, "Failed to open stream, exiting.\n");
		exit(128);
	}
	return (stream);
}
