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
 * ogit merge: join another commit's history into the current branch, as
 * git does. pull fetches, then merges here with merge_run.
 */

#include <sys/stat.h>
#include <getopt.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "lib/common.h"
#include "lib/commit.h"
#include "lib/diffstat.h"
#include "lib/index.h"
#include "lib/ini.h"
#include "lib/progress.h"
#include "lib/ref.h"
#include "lib/twoway.h"
#include "merge.h"

/* Tags of tags are followed at most this deep */
#define MERGE_MAX_PEEL		32

enum {
	MERGE_OPT_FF_ONLY = 256,
	MERGE_OPT_STAT,
	MERGE_OPT_NO_STAT
};

static struct option long_options[] =
{
	{"quiet",	no_argument,	NULL,	'q'},
	{"ff-only",	no_argument,	NULL,	MERGE_OPT_FF_ONLY},
	{"stat",	no_argument,	NULL,	MERGE_OPT_STAT},
	{"no-stat",	no_argument,	NULL,	MERGE_OPT_NO_STAT},
	{NULL, 0, NULL, 0}
};

static void
merge_usage(FILE *fp)
{
	fprintf(fp, "usage: ogit merge [-q | --quiet] [--ff-only] "
	    "[-n | --[no-]stat] [<commit>]\n");
}

/* Follow tags in sha to what they point at. Return its type */
static int
merge_peel(char *sha)
{
	char target[HASH_SIZE + 1];

	for (int i = 0; i < MERGE_MAX_PEEL; i++) {
		if (!commit_peel_tag(sha, target))
			break;
		strlcpy(sha, target, HASH_SIZE + 1);
	}
	return (ref_object_exists(sha) ? ref_object_type(sha) : -1);
}

static void
merge_hint_diverged(enum merge_diverged diverged)
{
	if (diverged == MERGE_DIVERGED_ASK) {
		fprintf(stderr,
		    "hint: You have divergent branches and need to specify how to reconcile them.\n"
		    "hint: You can do so by running one of the following commands sometime before\n"
		    "hint: your next pull:\n"
		    "hint:\n"
		    "hint:   git config pull.rebase false  # merge\n"
		    "hint:   git config pull.rebase true   # rebase\n"
		    "hint:   git config pull.ff only       # fast-forward only\n"
		    "hint:\n"
		    "hint: You can replace \"git config\" with \"git config --global\" to set a default\n"
		    "hint: preference for all repositories. You can also pass --rebase, --no-rebase,\n"
		    "hint: or --ff-only on the command line to override the configured default per\n"
		    "hint: invocation.\n"
		    "fatal: Need to specify how to reconcile divergent branches.\n");
		return;
	}
	fprintf(stderr,
	    "hint: Diverging branches can't be fast-forwarded, you need to either:\n"
	    "hint:\n"
	    "hint: \tgit merge --no-ff\n"
	    "hint:\n"
	    "hint: or:\n"
	    "hint:\n"
	    "hint: \tgit rebase\n"
	    "hint:\n"
	    "hint: Disable this message with \"git config set advice.diverging false\"\n"
	    "fatal: Not possible to fast-forward, aborting.\n");
}

/* Point the branch HEAD names, or a detached HEAD, from head to sha */
static bool
merge_update_head(const char *head, const char *sha)
{
	char target[PATH_MAX], now[HASH_SIZE + 1];

	/* Nothing else may have moved HEAD meanwhile */
	if (!ref_read("HEAD", now) || strcmp(now, head) != 0) {
		fprintf(stderr, "fatal: HEAD changed during the merge\n");
		return (false);
	}
	if (!ref_write("ORIG_HEAD", head))
		return (false);
	if (ref_read_symref("HEAD", target, sizeof(target)))
		return (ref_write(target, sha));
	return (ref_write("HEAD", sha));
}

/* Move HEAD from head forward to sha, with the work tree and index */
static int
merge_fast_forward(const char *head, const char *sha,
    const struct merge_opts *opts)
{
	const struct twoway_words words = { "merge", "merge" };
	struct progress *meter;
	struct twoway tw;
	int lockfd;

	if (!opts->quiet)
		printf("Updating %.*s..%.*s\n", ref_abbrev(head), head,
		    ref_abbrev(sha), sha);
	/* Held from the checks until the new index is in place */
	lockfd = index_lock(false);
	if (lockfd == -1)
		return (1);
	if (!twoway_check(&tw, head, sha, &words)) {
		twoway_free(&tw);
		index_unlock(lockfd);
		return (1);
	}
	if (tw.sparse) {
		fprintf(stderr, "fatal: merging into a sparse checkout is not "
		    "supported yet\n");
		twoway_free(&tw);
		index_unlock(lockfd);
		return (128);
	}
	/* git shows how far it got on a terminal */
	meter = !opts->quiet && isatty(STDERR_FILENO) ?
	    progress_new("Updating files", 0) : NULL;
	twoway_apply(&tw, meter);
	progress_free(meter);
	index_commit(&tw.index, lockfd);
	twoway_free(&tw);

	if (!opts->quiet)
		printf("Fast-forward\n");
	if (!merge_update_head(head, sha))
		return (128);
	if (!opts->nostat && !opts->quiet)
		diffstat_commits(head, sha);
	return (0);
}

/*
 * Whether a merge can start: in a work tree, with no unmerged files and no
 * merge in progress. Print git's error and return its exit status if not,
 * worded for pull or merge.
 */
int
merge_ready(bool pull)
{
	struct indextree index;
	char path[PATH_MAX];
	struct stat st;
	bool unmerged;

	for (struct section *s = sections; s != NULL; s = s->next)
		if (s->type == CORE && s->bare == TRUE) {
			fprintf(stderr, "fatal: this operation must be run in "
			    "a work tree\n");
			return (128);
		}
	index_load(&index);
	unmerged = index_has_unmerged(&index);
	index_free(&index);
	if (unmerged) {
		fprintf(stderr, "error: %s is not possible because you have "
		    "unmerged files.\n"
		    "hint: Fix them up in the work tree, and then use 'git "
		    "add/rm <file>'\n"
		    "hint: as appropriate to mark resolution and make a "
		    "commit.\n"
		    "fatal: Exiting because of an unresolved conflict.\n",
		    pull ? "Pulling" : "Merging");
		return (128);
	}
	snprintf(path, sizeof(path), "%s/MERGE_HEAD", dotgitpath);
	if (lstat(path, &st) == 0) {
		if (pull)
			fprintf(stderr, "error: You have not concluded your "
			    "merge (MERGE_HEAD exists).\n"
			    "hint: Please, commit your changes before "
			    "merging.\n"
			    "fatal: Exiting because of unfinished merge.\n");
		else
			fprintf(stderr, "fatal: You have not concluded your "
			    "merge (MERGE_HEAD exists).\n"
			    "Please, commit your changes before you merge.\n");
		return (128);
	}
	return (0);
}

/*
 * Merge the commit sha into HEAD, as git does
 * Call after git_repository_path and config_parser
 * Return git's exit status
 */
int
merge_run(const char *sha, const struct merge_opts *opts)
{
	char head[HASH_SIZE + 1], theirs[HASH_SIZE + 1];

	strlcpy(theirs, sha, sizeof(theirs));
	if (!common_sha_hex_valid(theirs) || merge_peel(theirs) != OBJ_COMMIT) {
		fprintf(stderr, "merge: %s - not something we can merge\n",
		    opts->label);
		return (1);
	}
	if (!ref_read("HEAD", head)) {
		fprintf(stderr, "fatal: merging into an unborn branch is not "
		    "supported yet\n");
		return (128);
	}

	if (commit_is_ancestor(theirs, head)) {
		if (!opts->quiet)
			printf("Already up to date.\n");
		return (0);
	}
	if (commit_is_ancestor(head, theirs))
		return (merge_fast_forward(head, theirs, opts));

	if (opts->diverged != MERGE_DIVERGED_MERGE) {
		merge_hint_diverged(opts->diverged);
		return (128);
	}
	/* TODO: find the merge base, merge the trees and commit */
	fprintf(stderr, "fatal: a true merge is not implemented yet\n");
	return (128);
}

int
merge_main(int argc, char *argv[])
{
	struct merge_opts opts = { MERGE_DIVERGED_MERGE, NULL, false, false };
	char sha[HASH_SIZE + 1];
	int ch, type, ret;

	argc--; argv++;

	opterr = 0;	/* Errors are reported below, worded as git does */
	while ((ch = getopt_long(argc, argv, "hnq", long_options, NULL)) != -1)
		switch (ch) {
		case 'h':
			merge_usage(stdout);
			return (0);
		case 'q':
			opts.quiet = true;
			break;
		case MERGE_OPT_FF_ONLY:
			opts.diverged = MERGE_DIVERGED_FAIL;
			break;
		case MERGE_OPT_STAT:
			opts.nostat = false;
			break;
		case 'n':
		case MERGE_OPT_NO_STAT:
			opts.nostat = true;
			break;
		default:
			if (optopt != 0)
				fprintf(stderr, "error: unknown switch `%c'\n",
				    optopt);
			else
				fprintf(stderr, "error: unknown option `%s'\n",
				    argv[optind - 1] + 2);
			merge_usage(stderr);
			return (129);
		}
	argc -= optind;
	argv += optind;

	if (git_repository_path() != 0) {
		fprintf(stderr, "fatal: not a git repository (or any of the "
		    "parent directories): .git\n");
		return (128);
	}
	if (config_parser() != 0)
		return (128);
	if ((ret = merge_ready(false)) != 0)
		return (ret);

	/* TODO: without a commit, merge the upstream */
	if (argc == 0) {
		fprintf(stderr, "fatal: No remote for the current branch.\n");
		return (128);
	}
	/* Each name must mean a commit, as git checks before merging */
	for (int i = 0; i < argc; i++) {
		if (!ref_resolve(argv[i], sha)) {
			fprintf(stderr, "merge: %s - not something we can "
			    "merge\n", argv[i]);
			return (1);
		}
		type = merge_peel(sha);
		if (type != OBJ_COMMIT) {
			if (type != -1)
				fprintf(stderr, "error: %s: expected commit "
				    "type, but the object dereferences to %s "
				    "type\n", argv[i],
				    common_object_type_name(type));
			fprintf(stderr, "merge: %s - not something we can "
			    "merge\n", argv[i]);
			return (1);
		}
	}
	if (argc > 1) {
		fprintf(stderr, "fatal: merging more than one commit is not "
		    "supported yet\n");
		return (128);
	}

	opts.label = argv[0];
	return (merge_run(sha, &opts));
}
