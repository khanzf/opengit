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
 * ogit pull: fetch the current branch's upstream, then merge it, as git
 * does. Only a fast-forward is possible for now.
 */

#include <errno.h>
#include <getopt.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "lib/common.h"
#include "lib/ini.h"
#include "lib/progress.h"
#include "lib/ref.h"
#include "fetch.h"
#include "merge.h"
#include "pull.h"

/* A FETCH_HEAD line: sha, tab, a "not-for-merge" mark, tab, description */
#define PULL_LINE_MAX		(PATH_MAX * 2)

enum {
	PULL_OPT_FF_ONLY = 256,
	PULL_OPT_PROGRESS,
	PULL_OPT_NO_PROGRESS
};

static struct option long_options[] =
{
	{"quiet",	no_argument,	NULL,	'q'},
	{"progress",	no_argument,	NULL,	PULL_OPT_PROGRESS},
	{"no-progress",	no_argument,	NULL,	PULL_OPT_NO_PROGRESS},
	{"ff-only",	no_argument,	NULL,	PULL_OPT_FF_ONLY},
	{NULL, 0, NULL, 0}
};

static void
pull_usage(FILE *fp)
{
	fprintf(fp, "usage: ogit pull [-q | --quiet] [--[no-]progress] "
	    "[--ff-only]\n");
}

/*
 * Read the commit to merge from FETCH_HEAD, the line not marked
 * not-for-merge, and its description. Return how many such lines there are,
 * or -1 if the file is not as fetch writes it.
 */
static int
pull_read_fetch_head(char *sha, char *desc, size_t descsize)
{
	char path[PATH_MAX], line[PULL_LINE_MAX];
	const char *mark;
	size_t len;
	FILE *fp;
	int nheads = 0;

	snprintf(path, sizeof(path), "%s/FETCH_HEAD", dotgitpath);
	fp = fopen(path, "r");
	if (fp == NULL)
		return (-1);
	while (fgets(line, sizeof(line), fp) != NULL) {
		len = strlen(line);
		if (len == 0 || line[len - 1] != '\n') {
			nheads = -1;
			break;
		}
		line[--len] = '\0';
		if (len < HASH_SIZE + 2 || line[HASH_SIZE] != '\t') {
			nheads = -1;
			break;
		}
		line[HASH_SIZE] = '\0';
		if (!common_sha_hex_valid(line)) {
			nheads = -1;
			break;
		}
		mark = line + HASH_SIZE + 1;
		if (strncmp(mark, "not-for-merge\t", 14) == 0)
			continue;
		if (mark[0] != '\t') {
			nheads = -1;
			break;
		}
		if (nheads++ == 0) {
			strlcpy(sha, line, HASH_SIZE + 1);
			strlcpy(desc, mark + 1, descsize);
		}
	}
	if (ferror(fp))
		nheads = -1;
	fclose(fp);
	return (nheads);
}

/* The only remote's name, else "<remote>", as git suggests one */
static const char *
pull_only_remote(void)
{
	const char *name = NULL;

	for (struct section *s = sections; s != NULL; s = s->next) {
		if (s->type != REMOTE || s->repo_name == NULL)
			continue;
		if (name != NULL)
			return ("<remote>");
		name = s->repo_name;
	}
	return (name != NULL ? name : "<remote>");
}

/* Say why nothing was fetched to merge, as git does */
static int
pull_no_candidates(void)
{
	char target[PATH_MAX];
	const char *branch, *merge = NULL;

	if (!ref_read_symref("HEAD", target, sizeof(target)) ||
	    strncmp(target, "refs/heads/", 11) != 0) {
		fprintf(stderr, "You are not currently on a branch.\n"
		    "Please specify which branch you want to merge with.\n"
		    "See git-pull(1) for details.\n\n"
		    "    git pull <remote> <branch>\n\n");
		return (1);
	}
	branch = target + 11;
	for (struct section *s = sections; s != NULL; s = s->next)
		if (s->type == BRANCH && s->repo_name != NULL &&
		    strcmp(s->repo_name, branch) == 0 && s->merge != NULL)
			merge = s->merge;
	if (merge != NULL) {
		fprintf(stderr, "Your configuration specifies to merge with "
		    "the ref '%s'\nfrom the remote, but no such ref was "
		    "fetched.\n", merge);
		return (1);
	}
	fprintf(stderr, "There is no tracking information for the current "
	    "branch.\nPlease specify which branch you want to merge with.\n"
	    "See git-pull(1) for details.\n\n"
	    "    git pull <remote> <branch>\n\n"
	    "If you wish to set tracking information for this branch you can "
	    "do so with:\n\n"
	    "    git branch --set-upstream-to=%s/<branch> %s\n\n",
	    pull_only_remote(), branch);
	return (1);
}

int
pull_main(int argc, char *argv[])
{
	struct merge_opts opts = { MERGE_DIVERGED_ASK, NULL, false, false };
	struct fetch_opts fetch = { false, false };
	char sha[HASH_SIZE + 1], desc[PULL_LINE_MAX];
	int ch, nheads, ret, asked = -1;

	argc--; argv++;

	opterr = 0;	/* Errors are reported below, worded as git does */
	while ((ch = getopt_long(argc, argv, "hq", long_options, NULL)) != -1)
		switch (ch) {
		case 'h':
			pull_usage(stdout);
			return (0);
		case 'q':
			opts.quiet = true;
			fetch.quiet = true;
			break;
		case PULL_OPT_PROGRESS:
			asked = 1;
			break;
		case PULL_OPT_NO_PROGRESS:
			asked = 0;
			break;
		case PULL_OPT_FF_ONLY:
			opts.diverged = MERGE_DIVERGED_FAIL;
			break;
		default:
			if (optopt != 0)
				fprintf(stderr, "error: unknown switch `%c'\n",
				    optopt);
			else
				fprintf(stderr, "error: unknown option `%s'\n",
				    argv[optind - 1] + 2);
			pull_usage(stderr);
			return (129);
		}
	argc -= optind;
	argv += optind;
	if (argc > 0) {
		fprintf(stderr, "fatal: a repository or refspec on the command "
		    "line is not supported yet\n");
		return (128);
	}

	if (git_repository_path() != 0) {
		fprintf(stderr, "fatal: not a git repository (or any of the "
		    "parent directories): .git\n");
		return (128);
	}
	if (config_parser() != 0)
		return (128);
	/* Before the fetch, as git checks */
	if ((ret = merge_ready(true)) != 0)
		return (ret);

	/* git pull exits 1 when the fetch fails */
	fetch.progress = progress_wanted(asked, fetch.quiet);
	if (fetch_run(NULL, &fetch) != 0)
		return (1);

	nheads = pull_read_fetch_head(sha, desc, sizeof(desc));
	if (nheads == -1) {
		fprintf(stderr, "fatal: unable to read FETCH_HEAD\n");
		return (128);
	}
	if (nheads == 0)
		return (pull_no_candidates());
	if (nheads > 1) {
		fprintf(stderr, "fatal: merging more than one commit is not "
		    "supported yet\n");
		return (128);
	}

	opts.label = desc;
	return (merge_run(sha, &opts));
}
