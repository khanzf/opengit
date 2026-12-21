/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Copyright (c) 2018 Farhan Khan. All rights reserved.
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

#define _WITH_DPRINTF
#include <sys/stat.h>
#include <errno.h>
#include <stdbool.h>
#include <stdio.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <getopt.h>
#include <stdint.h>
#include <unistd.h>
#include <fcntl.h>
#include "lib/common.h"
#include "lib/ini.h"
#include "remote.h"

static struct option long_options[] =
{
	{"verbose", no_argument, NULL, 'v'},
	{NULL, 0, NULL, 0}
};

static int
remote_usage(int type)
{
	if (type == REMOTE_USAGE_DEFAULT) {
		printf("Remote usage statement\n");
		return (0);
	}
	else if (type == REMOTE_USAGE_REMOVE) {
		printf("usage: ogit remote remove <name>\n");
		return (129);
	}

	return (0);
}

/* Lines of one [branch] section, held until it is known whether it tracks */
struct linebuf {
	char	**lines;
	int	  count;
};

static void
remote_buffer_line(struct linebuf *lb, const char *line)
{
	lb->lines = realloc(lb->lines, sizeof(char *) * (lb->count + 1));
	if (lb->lines == NULL || (lb->lines[lb->count] = strdup(line)) == NULL) {
		fprintf(stderr, "Unable to allocate memory\n");
		exit(ENOMEM);
	}
	lb->count++;
}

/* Returns the value of "key = value" in line, or NULL if key does not match */
static const char *
remote_line_value(const char *line, const char *key, size_t *vlen)
{
	const char *cursor = line + strspn(line, " \t");
	size_t klen = strlen(key);

	if (strncmp(cursor, key, klen) != 0)
		return (NULL);
	cursor += klen;
	cursor += strspn(cursor, " \t");
	if (*cursor != '=')
		return (NULL);
	cursor++;
	cursor += strspn(cursor, " \t");
	*vlen = strcspn(cursor, " \t\r\n");
	return (cursor);
}

/* Writes a buffered [branch] section, dropping the removed remote's settings */
static void
remote_flush_branch(FILE *out, struct linebuf *lb, const char *repopath)
{
	const char *value;
	size_t vlen;
	bool tracks = false;
	int i;

	for (i = 0; i < lb->count; i++) {
		value = remote_line_value(lb->lines[i], "remote", &vlen);
		if (value != NULL && vlen == strlen(repopath) &&
		    strncmp(value, repopath, vlen) == 0)
			tracks = true;
	}
	for (i = 0; i < lb->count; i++) {
		if (tracks && (remote_line_value(lb->lines[i], "remote", &vlen) ||
		    remote_line_value(lb->lines[i], "merge", &vlen)))
			;
		else
			fputs(lb->lines[i], out);
		free(lb->lines[i]);
	}
	free(lb->lines);
	lb->lines = NULL;
	lb->count = 0;
}

static int
remote_remove(int argc, char *argv[], uint8_t flags)
{
	enum { KEEP, SKIP_SECTION, IN_BRANCH } state;
	struct linebuf branch = { NULL, 0 };
	char tmpconfig[PATH_MAX];
	char config[PATH_MAX];
	char header[PATH_MAX];
	char *line = NULL;
	size_t linecap = 0;
	char *repopath;
	struct section *cur_section = sections;
	FILE *in, *out;
	bool werr;
	int fd;
	int match = 0;

	if (argc != 2)
		return (remote_usage(REMOTE_USAGE_REMOVE));

	repopath = argv[1];

	while (cur_section) {
		if (cur_section->type == REMOTE && cur_section->repo_name &&
		    strcmp(cur_section->repo_name, repopath) == 0) {
			match = 1;
			break;
		}
		cur_section = cur_section->next;
	}

	if (match == 0) {
		fprintf(stderr, "fatal: No such remote: %s\n", repopath);
		return (128);
	}

	snprintf(config, sizeof(config), "%s/config", dotgitpath);
	in = fopen(config, "r");
	if (in == NULL) {
		fprintf(stderr, "Unable to open %s: %s\n", config, strerror(errno));
		return (128);
	}

	snprintf(tmpconfig, sizeof(tmpconfig), "%s/.config.XXXXXX", dotgitpath);
	fd = mkstemp(tmpconfig);
	if (fd == -1 || (out = fdopen(fd, "w")) == NULL) {
		fprintf(stderr, "Unable to open temporary file: %s\n", tmpconfig);
		if (fd != -1) {
			close(fd);
			unlink(tmpconfig);
		}
		fclose(in);
		return (128);
	}

	/*
	 * Rewrite the config as text, keeping sections this parser ignores,
	 * but dropping the remote's section and its branches' settings.
	 */
	snprintf(header, sizeof(header), "[remote \"%s\"]", repopath);
	state = KEEP;
	while (getline(&line, &linecap, in) != -1) {
		char *cursor = line + strspn(line, " \t");
		size_t len = strcspn(cursor, "\r\n");

		if (*cursor == '[') {
			/* A new section ends any buffered [branch] section */
			if (state == IN_BRANCH)
				remote_flush_branch(out, &branch, repopath);
			if (len == strlen(header) && !strncmp(cursor, header,
			    len))
				state = SKIP_SECTION;
			else if (!strncmp(cursor, "[branch ", 8))
				state = IN_BRANCH;
			else
				state = KEEP;
		}

		if (state == SKIP_SECTION)
			continue;
		if (state == IN_BRANCH)
			remote_buffer_line(&branch, line);
		else
			fputs(line, out);
	}
	if (state == IN_BRANCH)
		remote_flush_branch(out, &branch, repopath);
	fclose(in);
	free(line);

	/* Always close the stream, then check that everything was written */
	werr = (fflush(out) != 0 || fsync(fileno(out)) != 0);
	if (fclose(out) != 0)
		werr = true;
	if (werr) {
		fprintf(stderr, "Unable to write %s\n", tmpconfig);
		unlink(tmpconfig);
		return (128);
	}
	if (chmod(tmpconfig, 0644) != 0 || rename(tmpconfig, config) != 0) {
		fprintf(stderr, "Unable to replace %s: %s\n", config,
		    strerror(errno));
		unlink(tmpconfig);
		return (128);
	}

	return (0);
}

static int
remote_list(int argc, char *argv[], uint8_t flags)
{
	struct section *cur_section = sections;

	/* Usage if the default list command syntax is broken */
	if (argc > 1 && flags != OPT_VERBOSE)
	        remote_usage(REMOTE_USAGE_DEFAULT);

	while (cur_section) {
		if (cur_section->type == REMOTE) {
			if (!(flags & OPT_VERBOSE))
				printf("%s\n", cur_section->repo_name);
			else {
				printf("%s\t%s (fetch)\n",
				    cur_section->repo_name,
				    cur_section->url);
				printf("%s\t%s (push)\n",
				    cur_section->repo_name,
				    cur_section->url);
			}
		}
		cur_section = cur_section->next;
	}

	return (0);
}

int
remote_main(int argc, char *argv[])
{
	int ret = 0;
	int ch;

	uint8_t cmd = 0;
	uint8_t flags = 0;

	argc--; argv++;

	if (argc > 1) {
		if (strncmp(argv[1], "add", 3) == 0) {
			argc--;
			argv++;
			cmd = CMD_ADD;
		}
		else if (strncmp(argv[1], "remove", 6) == 0) {
			argc--;
			argv++;
			cmd = CMD_REMOVE;
		}
	}

	while ((ch = getopt_long(argc, argv, "v", long_options, NULL)) != -1)
		switch (ch) {
		case 'v':
			flags |= OPT_VERBOSE;
			continue;
		case '?':
		default:
			remote_usage(REMOTE_USAGE_DEFAULT);
		}


	if (git_repository_path() != 0) {
		fprintf(stderr, "fatal: not a git repository (or any of the parent directories): .git\n");
		exit(128);
	}

	config_parser();

	switch (cmd) {
		case CMD_ADD:
			fprintf(stderr, "ogit remote add: currently not implemented\n");
			ret = EXIT_INVALID_COMMAND;
			break;
		case CMD_REMOVE:
			ret = remote_remove(argc, argv, flags);
			break;
		case CMD_DEFAULT:
		default:
			ret = remote_list(argc, argv, flags);
			break;
	}
	

	return (ret);
}
