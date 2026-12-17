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
#include "hash-object.h"
#include "index-pack.h"
#include "cat-file.h"
#include "checkout.h"
#include "clone.h"
#include "fetch.h"
#include "diff.h"
#include "merge.h"
#include "pull.h"
#include "ogit.h"
#include "init.h"

extern int remote_main();
extern int log_main();

static struct cmd cmds[] = {
	{"remote",		remote_main},
	{"init",		init_main},
#ifdef NOTYET
	{"hash-object",		hash_object_main},
#endif
	{"update-index",	update_index_main},
	{"cat-file",		cat_file_main},
	{"log",			log_main},
	{"clone",		clone_main},
	{"fetch",		fetch_main},
	{"index-pack",		index_pack_main},
	{"merge",		merge_main},
	{"pull",		pull_main},
	{"diff",		diff_main},
	{"checkout",		checkout_main}
};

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

static void
usage()
{
	printf("usage: ogit <command> [<args>]\n\n");
	printf("These are common OpenGit commands used in various situations:\n\n");
	printf("start a working area\n");
	printf("   clone         Clone a repository into a new directory\n");
	printf("   init          Create an empty Git repository or reinitialize an existing one\n");
	printf("\n");
	printf("work on the current change\n");
	printf("   checkout      Switch branches or restore working tree files\n");
	printf("\n");
	printf("Examine the history and state\n");
	printf("   diff          Show changes between commits, commit and working tree, etc\n");
	printf("\n");
	printf("Repository management\n");
	printf("   fetch         Download objects and refs from another repository\n");
	printf("   merge         Join two or more development histories together\n");
	printf("   pull          Fetch from and integrate with another repository or a local branch\n");
	printf("   remote        Manage set of tracked repositories\n");
	printf("\n");
	printf("plumming commands\n");
	printf("   cat-file      Check object existence or emit object contents\n");
	printf("   hash-object   Computes object ID and optionally create an object from a file\n");
	printf("   update-index  Register file contents in the working tree to the index\n");
	printf("\n");
	exit(1);
}

int
main(int argc, char *argv[])
{
	int ch;

	if (argc == 1)
		usage();

	for (ch = 0; ch < cmd_count; ch++) {
		if (strncmp(cmds[ch].c_arg, argv[1], strlen(cmds[ch].c_arg)) == 0 &&
		    strncmp(cmds[ch].c_arg, argv[1], strlen(argv[1])) == 0) {
			break;
		}
	}

	if (ch == cmd_count)
		usage();

	return (cmds[ch].c_func(argc, argv));
}
