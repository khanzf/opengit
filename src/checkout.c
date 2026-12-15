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
 * ogit checkout: restore files in the work tree, or switch branches, as git
 * does. Only the structure is in place for now.
 */

#include <getopt.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include "lib/common.h"
#include "lib/commit.h"
#include "lib/ini.h"
#include "lib/ref.h"
#include "checkout.h"

#define CHECKOUT_MAX_PEEL	32

/* What the arguments ask for */
struct checkout_args {
	bool	  has_rev;		/* Else paths come from the index */
	char	  rev[HASH_SIZE + 1];	/* A commit, or a tree for paths */
	const char *name;		/* The revision as given */
	char	**paths;
	int	  npaths;
};

static struct option long_options[] =
{
	{NULL, 0, NULL, 0}
};

static void
checkout_usage(FILE *fp)
{
	fprintf(fp, "usage: ogit checkout [<options>] <branch>\n"
	    "   or: ogit checkout [<options>] [<branch>] -- <file>...\n");
}

/* Follow tags in sha to what they point at. Return its type, -1 if none */
static int
checkout_peel(char *sha)
{
	char target[HASH_SIZE + 1];

	for (int i = 0; i < CHECKOUT_MAX_PEEL; i++) {
		if (!commit_peel_tag(sha, target))
			break;
		strlcpy(sha, target, HASH_SIZE + 1);
	}
	return (ref_object_exists(sha) ? ref_object_type(sha) : -1);
}

/* Resolve name to a commit or tree in sha. Return false if it is neither */
static bool
checkout_resolve(const char *name, char *sha)
{
	int type;

	if (!ref_resolve(name, sha))
		return (false);
	type = checkout_peel(sha);
	return (type == OBJ_COMMIT || type == OBJ_TREE);
}

/*
 * Copy the paths from the index, or from a revision into the index too,
 * to the work tree
 */
static int
checkout_paths(const struct checkout_args *args)
{
	/* TODO: match the paths, write what changed, refresh the index */
	(void)args;
	fprintf(stderr, "fatal: checking out paths is not implemented yet\n");
	return (128);
}

/* Switch the work tree, index and HEAD to the branch or commit */
static int
checkout_switch(const struct checkout_args *args)
{
	/* TODO: two-way switch as merge does, then point HEAD */
	(void)args;
	fprintf(stderr, "fatal: switching branches is not implemented yet\n");
	return (128);
}

/*
 * Sort the arguments into a revision and paths, as git does. Before "--"
 * there may be one revision, and after it only paths. Without "--", a first
 * argument that is a revision is one, and the rest are paths.
 */
static int
checkout_parse(char **before, int nbefore, char **after, int nafter,
    bool dashdash, struct checkout_args *args)
{
	memset(args, 0, sizeof(*args));
	if (dashdash) {
		if (nbefore > 1) {
			fprintf(stderr, "fatal: only one reference expected, "
			    "%d given.\n", nbefore);
			return (128);
		}
		if (nbefore == 1) {
			if (!checkout_resolve(before[0], args->rev)) {
				fprintf(stderr, "fatal: invalid reference: "
				    "%s\n", before[0]);
				return (128);
			}
			args->has_rev = true;
			args->name = before[0];
		}
		args->paths = after;
		args->npaths = nafter;
		return (0);
	}
	if (nbefore > 0 && checkout_resolve(before[0], args->rev)) {
		args->has_rev = true;
		args->name = before[0];
		before++;
		nbefore--;
	}
	args->paths = before;
	args->npaths = nbefore;
	return (0);
}

int
checkout_main(int argc, char *argv[])
{
	struct checkout_args args;
	char **after;
	int ch, dashdash, nafter, ret;

	argc--; argv++;

	/* Options come only before "--" */
	for (dashdash = 1; dashdash < argc; dashdash++)
		if (strcmp(argv[dashdash], "--") == 0)
			break;
	after = argv + dashdash + 1;
	nafter = dashdash < argc ? argc - dashdash - 1 : 0;

	opterr = 0;	/* Errors are reported below, worded as git does */
	while ((ch = getopt_long(dashdash, argv, "h", long_options,
	    NULL)) != -1)
		switch (ch) {
		case 'h':
			checkout_usage(stdout);
			return (0);
		default:
			if (optopt != 0)
				fprintf(stderr, "error: unknown switch `%c'\n",
				    optopt);
			else
				fprintf(stderr, "error: unknown option `%s'\n",
				    argv[optind - 1] + 2);
			checkout_usage(stderr);
			return (129);
		}

	if (git_repository_path() != 0) {
		fprintf(stderr, "fatal: not a git repository (or any of the "
		    "parent directories): .git\n");
		return (128);
	}
	if (config_parser() != 0)
		return (128);

	ret = checkout_parse(argv + optind, dashdash - optind, after, nafter,
	    dashdash < argc, &args);
	if (ret != 0)
		return (ret);

	if (args.npaths > 0)
		return (checkout_paths(&args));
	if (args.has_rev)
		return (checkout_switch(&args));
	/* TODO: git reports how the branch compares with its upstream */
	return (0);
}
