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
 * ogit commit: record the index as a new commit, as git does.
 */

#include <getopt.h>
#include <limits.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include "lib/common.h"
#include "lib/index.h"
#include "lib/ini.h"
#include "lib/worktree.h"
#include "commit.h"

static struct option long_options[] =
{
	{"message", required_argument, NULL, 'm'},
	{"help", no_argument, NULL, 'h'},
	{NULL, 0, NULL, 0}
};

static void
commit_usage(FILE *fp)
{
	fprintf(fp, "usage: ogit commit [-m <msg>]\n");
}

/*
 * Check if two files that are both marked as staged
 * occur at the same time. If so, we cannot commit yet.
 */
static bool
commit_unmerged(const struct indextree *index)
{
	const char *name, *last = NULL;

	for (int i = 0; i < index->entries; i++) {
		if (INDEX_STAGE(&index->dircleaf[i]) == 0)
			continue;
		name = index->dircleaf[i].name;
		/* A path's stages sit next to each other, so list it once */
		if (last == NULL || strncmp(last, name, PATH_MAX) != 0)
			printf("U\t%s\n", name);
		last = name;
	}
	if (last == NULL)
		return (false);

	fflush(stdout);
	fprintf(stderr, "error: Committing is not possible because you have "
	    "unmerged files.\n"
	    "hint: Fix them up in the work tree, and then use 'git add/rm "
	    "<file>'\n"
	    "hint: as appropriate to mark resolution and make a commit.\n"
	    "fatal: Exiting because of an unresolved conflict.\n");
	return (true);
}

int
commit_main(int argc, char *argv[])
{
	struct indextree index;
	char prefix[PATH_MAX];
	const char *message = NULL;
	int ch, lockfd;

	argc--; argv++;

	opterr = 0;
	while ((ch = getopt_long(argc, argv, "hm:", long_options, NULL)) != -1)
		switch (ch) {
		case 'h':
			commit_usage(stdout);
			return (0);
		case 'm':
			message = optarg;
			break;
		default:
			if (optopt != 0)
				fprintf(stderr, "error: unknown switch `%c'\n",
				    optopt);
			else
				fprintf(stderr, "error: unknown option `%s'\n",
				    argv[optind - 1] + 2);
			commit_usage(stderr);
			return (129);
		}

	(void)message;

	if (git_repository_path() != 0) {
		fprintf(stderr, "fatal: not a git repository (or any of the "
		    "parent directories): .git\n");
		return (128);
	}
	if (config_parser() != 0)
		return (128);
	if (!worktree_require())
		return (128);
	/* Inside .git there is no work tree to commit */
	if (!worktree_prefix(prefix, sizeof(prefix))) {
		fprintf(stderr, "fatal: this operation must be run in a work "
		    "tree\n");
		return (128);
	}

	/* Take the lock first, as git does, so the index cannot change */
	lockfd = index_lock(true);
	if (lockfd == -1)
		return (128);
	index_load(&index);
	if (commit_unmerged(&index)) {
		index_free(&index);
		index_unlock(lockfd);
		return (128);
	}

	/* Nothing is written yet, so leave the index as it was */
	index_free(&index);
	index_unlock(lockfd);
	fprintf(stderr, "ogit commit: currently not implemented\n");
	return (EXIT_INVALID_COMMAND);
}
