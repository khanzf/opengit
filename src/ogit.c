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

#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <getopt.h>
#include <string.h>

#include "lib/common.h"
#include "update-index.h"
#include "branch.h"
#include "hash-object.h"
#include "index-pack.h"
#include "cat-file.h"
#include "checkout.h"
#include "clone.h"
#include "fetch.h"
#include "diff.h"
#include "merge.h"
#include "pull.h"
#include "upload-pack.h"
#include "ogit.h"
#include "init.h"

extern int remote_main();
extern int log_main();

static struct cmd cmds[] = {
	{"remote",		remote_main,		CMD_COLLABORATE,
	    "List or remove the remote repositories"},
	{"init",		init_main,		CMD_START,
	    "Create an empty repository, or set up an existing one again"},
#ifdef NOTYET
	{"hash-object",		hash_object_main,	CMD_LOW_LEVEL,
	    "Compute an object's ID, and write the object"},
#endif
	/* It only reads the index for now */
	{"update-index",	update_index_main,	CMD_UNLISTED,	NULL},
	{"cat-file",		cat_file_main,		CMD_LOW_LEVEL,
	    "Show an object's type, size or contents"},
	{"log",			log_main,		CMD_EXAMINE,
	    "Show the commit history"},
	{"clone",		clone_main,		CMD_START,
	    "Copy a repository into a new directory"},
	{"fetch",		fetch_main,		CMD_COLLABORATE,
	    "Download commits and branches from a remote repository"},
	{"index-pack",		index_pack_main,	CMD_LOW_LEVEL,
	    "Build the index file for a pack file"},
	{"merge",		merge_main,		CMD_GROW,
	    "Fast-forward the current branch to another commit"},
	{"pull",		pull_main,		CMD_COLLABORATE,
	    "Fetch, then fast-forward the current branch"},
	{"diff",		diff_main,		CMD_EXAMINE,
	    "Show changes in the work tree, or since a commit"},
	{"checkout",		checkout_main,		CMD_CHANGE,
	    "Switch branches, or restore files"},
	/* Listed once it does more than say so */
	{"branch",		branch_main,		CMD_UNLISTED,	NULL}
};

/* Each group's heading, by enum cmd_group */
static const char *cmd_groups[] = {
	"start a working area",
	"work on the current change",
	"examine the history and state",
	"grow the history",
	"collaborate",
	"low-level commands"
};

static const char ogit_usage_line[] =
    "usage: ogit [-h | --help] <command> [<args>]\n";

bool color = true;

static int cmd_count = nitems(cmds);

void
parse_color_opt(const char *optarg)
{

	const char *term;

	if (optarg == NULL || strcasecmp(optarg, "always") == 0)
		color = true;
	else if (strcasecmp(optarg, "never") == 0)
		color = false;
	else if (strcasecmp(optarg, "auto") == 0) {
		/* As git: only on a terminal, and not on a dumb one */
		term = getenv("TERM");
		color = isatty(STDOUT_FILENO) &&
		    !(term != NULL && strcmp(term, "dumb") == 0);
	} else {
		fprintf(stderr, "error: option `color' expects \"always\", "
		    "\"auto\", or \"never\"\n");
		exit(EXIT_INVALID_COMMAND);
	}
}

static int
ogit_cmd_cmp(const void *first, const void *second)
{
	return (strcmp((*(const struct cmd * const *)first)->c_arg,
	    (*(const struct cmd * const *)second)->c_arg));
}

/* Print the usage line, then the listed commands by group, sorted */
static void
ogit_usage(void)
{
	const struct cmd *ingroup[nitems(cmds)];
	size_t nfound;
	int width = 0;

	for (int i = 0; i < cmd_count; i++)
		if (cmds[i].c_group != CMD_UNLISTED &&
		    (int)strlen(cmds[i].c_arg) > width)
			width = strlen(cmds[i].c_arg);
	printf("%s\nThese are the ogit commands, by what they are used for:\n",
	    ogit_usage_line);
	for (size_t group = 0; group < nitems(cmd_groups); group++) {
		nfound = 0;
		for (int i = 0; i < cmd_count; i++)
			if (cmds[i].c_group == (enum cmd_group)group)
				ingroup[nfound++] = &cmds[i];
		if (nfound == 0)
			continue;
		qsort(ingroup, nfound, sizeof(ingroup[0]), ogit_cmd_cmp);
		printf("\n%s\n", cmd_groups[group]);
		for (size_t i = 0; i < nfound; i++)
			printf("   %-*s   %s\n", width, ingroup[i]->c_arg,
			    ingroup[i]->c_help);
	}
}

int
main(int argc, char *argv[])
{
	int ch;

	/* Started as ogit-upload-pack, serve a repository */
	if (strcmp(getprogname(), "ogit-upload-pack") == 0)
		return (upload_pack_main(argc, argv));

	if (argc == 1) {
		ogit_usage();
		return (1);
	}
	if (strcmp(argv[1], "help") == 0 || strcmp(argv[1], "--help") == 0 ||
	    strcmp(argv[1], "-h") == 0) {
		ogit_usage();
		return (0);
	}
	/* As git: an option it does not know, then the usage line alone */
	if (argv[1][0] == '-') {
		fprintf(stderr, "unknown option: %s\n%s", argv[1],
		    ogit_usage_line);
		return (129);
	}

	for (ch = 0; ch < cmd_count; ch++)
		if (strcmp(cmds[ch].c_arg, argv[1]) == 0)
			break;
	if (ch == cmd_count) {
		fprintf(stderr, "ogit: '%s' is not an ogit command. "
		    "See 'ogit --help'.\n", argv[1]);
		return (1);
	}

	return (cmds[ch].c_func(argc, argv));
}
