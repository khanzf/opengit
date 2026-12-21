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

#include <sys/types.h>
#include <sys/stat.h>
#include <fts.h>
#include <assert.h>
#include <dirent.h>
#include <ctype.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <getopt.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include "lib/common.h"
#include "lib/pack.h"
#include "lib/index.h"
#include "lib/ini.h"
#include "lib/loose.h"
#include "lib/progress.h"
#include "lib/transport.h"
#include "lib/twoway.h"
#include "lib/zlib-handler.h"
#include "clone.h"
#include "init.h"

/* Set while a clone is in progress: removed if the clone fails */
static char *clone_cleanup_dir = NULL;
/* The directory existed before the clone: empty it, but keep it */
static bool clone_cleanup_keep_top = false;
/* The process that started the clone, the only one that may undo it */
static pid_t clone_cleanup_owner = -1;

/* Description: Removes a failed, partial clone, as git does (atexit(3)) */
static void
clone_cleanup(void)
{
	char *paths[2];
	FTS *fts;
	FTSENT *ent;

	if (clone_cleanup_dir == NULL || getpid() != clone_cleanup_owner)
		return;
	paths[0] = clone_cleanup_dir;
	paths[1] = NULL;
	clone_cleanup_dir = NULL;

	fts = fts_open(paths, FTS_PHYSICAL | FTS_NOCHDIR | FTS_XDEV, NULL);
	if (fts == NULL)
		return;
	while ((ent = fts_read(fts)) != NULL) {
		switch (ent->fts_info) {
		case FTS_DP:
			if (ent->fts_level > 0 || !clone_cleanup_keep_top)
				(void)rmdir(ent->fts_accpath);
			break;
		case FTS_F:
		case FTS_SL:
		case FTS_SLNONE:
		case FTS_DEFAULT:
			(void)unlink(ent->fts_accpath);
			break;
		default:
			break;
		}
	}
	fts_close(fts);
}

/* Whether dir holds anything but "." and ".." */
static bool
clone_dir_is_empty(const char *dir)
{
	struct dirent *de;
	DIR *dirp;
	bool empty = true;

	dirp = opendir(dir);
	if (dirp == NULL)
		return (false);
	while (empty && (de = readdir(dirp)) != NULL)
		if (strcmp(de->d_name, ".") != 0 &&
		    strcmp(de->d_name, "..") != 0)
			empty = false;
	closedir(dirp);
	return (empty);
}

/*
 * Description: Creates the clone's directory and its missing parents, as git
 * does. One that exists must be empty. Returns whether it existed.
 */
static bool
clone_prepare_dir(const char *dir)
{
	struct stat sb;
	char *p, *path;

	if (stat(dir, &sb) == 0) {
		if (!S_ISDIR(sb.st_mode) || !clone_dir_is_empty(dir)) {
			fprintf(stderr, "fatal: destination path '%s' already "
			    "exists and is not an empty directory.\n", dir);
			exit(128);
		}
		return (true);
	}

	path = strdup(dir);
	if (path == NULL) {
		fprintf(stderr, "Unable to allocate memory\n");
		exit(ENOMEM);
	}
	for (p = path + 1; *p != '\0'; p++) {
		if (*p != '/')
			continue;
		*p = '\0';
		if (mkdir(path, 0755) != 0 && errno != EEXIST) {
			fprintf(stderr, "fatal: could not create leading "
			    "directories of '%s': %s\n", dir, strerror(errno));
			exit(128);
		}
		*p = '/';
	}
	free(path);
	if (mkdir(dir, 0755) != 0) {
		fprintf(stderr, "fatal: could not create work tree dir '%s': "
		    "%s\n", dir, strerror(errno));
		exit(128);
	}
	return (false);
}

/* git's clone usage, without the options ogit does not support */
static void
clone_usage(FILE *fp)
{
	fprintf(fp, "usage: ogit clone [-q | --quiet] [--[no-]progress] [--] "
	    "<repo> [<dir>]\n");
}

enum {
	CLONE_OPT_PROGRESS = 256,
	CLONE_OPT_NO_PROGRESS
};

static struct option long_options[] =
{
	{"quiet",	no_argument,	NULL,	'q'},
	{"progress",	no_argument,	NULL,	CLONE_OPT_PROGRESS},
	{"no-progress",	no_argument,	NULL,	CLONE_OPT_NO_PROGRESS},
	{NULL, 0, NULL, 0}
};

/*
 * Gets the git directory name from the path
 * Will expand if the path is a bare repo, does not have a name, et al
 */
static char *
get_repo_dir(char *path)
{
	char *reponame;
	int len, end;

	len = strlen(path);
	if (len > 0 && path[len-1] == '/')
		len--;
	end = len;
	/* Check if the URL ends in .git or .git/ */
	if (len >= 4 && !strncmp(path+len-4, ".git", 4))
		end = len - 4;

	/* Find the last '/', or the ':' of an scp-style ssh path */
	for(;len != 0 && path[len-1] != '/' && path[len-1] != ':';len--);
	if (len == 0 || end <= len) {
		fprintf(stderr, "fatal: could not guess a directory name from "
		    "'%s'\n", path);
		exit(128);
	}

	reponame = strndup(path+len, end-len);
	return (reponame);
}

static bool clone_wanted_ref(const struct ref *ref);

static void
populate_packed_refs(char *repodir, struct smart_head *smart_head)
{
	char path[PATH_MAX];
	FILE *refs;

	snprintf(path, PATH_MAX, "%s/%s", repodir, ".git/packed-refs");
	refs = fopen(path, "w");
	if (refs == NULL) {
		fprintf(stderr, "Unable to open file for writing. %s.\n",
		    path);
		return;
	}

	for(int x=0;x<smart_head->refcount;x++) {
		/* Only refs whose objects were requested in the pack */
		if (!clone_wanted_ref(&smart_head->refs[x]))
			continue;
		fwrite(smart_head->refs[x].sha, HASH_SIZE, 1, refs);
		fprintf(refs, " %s\n", smart_head->refs[x].path);
	}

	fclose(refs);
}

static void
populate_symrefs(char *repodir, struct smart_head *smart_head)
{
	char path[PATH_MAX];
	struct symref *ref;
	FILE *symfile;

	/* Only HEAD is written: server names never become file names */
	STAILQ_FOREACH(ref, &smart_head->symrefs, link) {
		if (strcmp(ref->symbol, "HEAD") != 0 ||
		    strncmp(ref->path, "refs/heads/", 11) != 0 ||
		    !common_ref_name_valid(ref->path))
			continue;
		snprintf(path, sizeof(path), "%s/.git/HEAD", repodir);
		symfile = fopen(path, "w");
		if (symfile == NULL) {
			fprintf(stderr, "Unable to open file for writing. %s.\n",
			    path);
			continue;
		}

		fprintf(symfile, "ref: %s\n", ref->path);
		fclose(symfile);
	}
}

/* Description: The remote HEAD's branch, or "master" if none is valid */
static const char *
clone_head_branch_name(struct smart_head *smart_head)
{
	struct symref *ref;

	STAILQ_FOREACH(ref, &smart_head->symrefs, link) {
		if (strcmp(ref->symbol, "HEAD") == 0 &&
		    strncmp(ref->path, "refs/heads/", 11) == 0 &&
		    common_ref_name_valid(ref->path))
			return (ref->path + 11);
	}

	return ("master");
}

static void
clone_initial_config(char *uri, char *repodir, const char *branchname)
{
	struct section core;
	struct section remote;
	struct section branch;
	char path[PATH_MAX];
	char merge[PATH_MAX];
	int fd;

	/* Adds core, remote and branch */

	core.type = CORE;
	core.repositoryformatversion = 0;
	core.filemode = TRUE;
	core.bare = FALSE;
	core.logallrefupdates = TRUE;

	remote.type = REMOTE;
	remote.repo_name = "origin";
	remote.url = uri;
	remote.fetch = "+refs/heads/*:refs/remotes/origin/*";

	branch.type = BRANCH;
	snprintf(merge, sizeof(merge), "refs/heads/%s", branchname);
	branch.repo_name = (char *)branchname;
	branch.remote = "origin";
	branch.merge = merge;

	core.next = &remote;
	remote.next = &branch;
	branch.next = NULL;

	strlcpy(path, repodir, PATH_MAX);
	strlcat(path, "/.git/config", PATH_MAX);
	fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0660);
	if (fd == -1) {
		fprintf(stderr, "1 Unable to open file %s: %s\n", path, strerror(errno));
		exit(errno);
	}

	ini_write_config(fd, &core);
	close(fd);
}

/* Description: Whether a ref is cloned: branches and tags, not peeled */
static bool
clone_wanted_ref(const struct ref *ref)
{
	size_t len;

	if (strncmp(ref->path, "refs/heads/", 11) != 0 &&
	    strncmp(ref->path, "refs/tags/", 10) != 0)
		return (false);
	len = strlen(ref->path);
	if (len >= 3 && strcmp(ref->path + len - 3, "^{}") == 0)
		return (false);
	return (true);
}

/* Want the remote HEAD and every branch and tag, so the refs are complete */
/* flags are TRANSPORT_*, saying what progress to show */
static void
clone_get_pack(struct transport_handler *chandler,
    struct smart_head *smart_head, int flags)
{
	const char **want;
	int nwant = 0;

	want = reallocarray(NULL, smart_head->refcount + 1, sizeof(*want));
	if (want == NULL) {
		fprintf(stderr, "Unable to allocate memory.\n");
		exit(ENOMEM);
	}
	want[nwant++] = smart_head->sha;
	for (int x = 0; x < smart_head->refcount; x++)
		if (clone_wanted_ref(&smart_head->refs[x]))
			want[nwant++] = smart_head->refs[x].sha;
	transport_receive_pack(chandler, want, nwant, NULL, 0, NULL, flags);
	free(want);
}

static void
write_refs_head_sha(struct smart_head *s_head, char *repodir,
    const char *branchname)
{
	char headrefpath[PATH_MAX];
	char *slash;
	size_t base;
	int fd;

	/* The name becomes a path: it must be a valid branch name */
	snprintf(headrefpath, PATH_MAX, "refs/heads/%s", branchname);
	if (!common_ref_name_valid(headrefpath) ||
	    !common_sha_hex_valid(s_head->sha)) {
		fprintf(stderr, "fatal: invalid branch name or object name "
		    "from remote\n");
		exit(128);
	}

	base = snprintf(headrefpath, PATH_MAX, "%s/.git/refs/heads/", repodir);
	if (base >= PATH_MAX ||
	    strlcat(headrefpath, branchname, PATH_MAX) >= PATH_MAX) {
		fprintf(stderr, "fatal: branch path too long\n");
		exit(128);
	}

	/* Branch names may contain '/', create any intermediate directories */
	for (slash = strchr(headrefpath + base, '/'); slash != NULL;
	    slash = strchr(slash + 1, '/')) {
		*slash = '\0';
		if (mkdir(headrefpath, 0755) != 0 && errno != EEXIST) {
			fprintf(stderr, "fatal: unable to create %s: %s\n",
			    headrefpath, strerror(errno));
			exit(128);
		}
		*slash = '/';
	}

	fd = open(headrefpath, O_CREAT|O_WRONLY|O_TRUNC|O_NOFOLLOW, 0666);
	if (fd == -1) {
		fprintf(stderr, "Unable to open %s: %s\n", headrefpath,
		    strerror(errno));
		exit(127);
	}

	if (write(fd, s_head->sha, HASH_SIZE) != HASH_SIZE) {
		fprintf(stderr, "Unable to write 40 bytes to %s, exiting.\n", headrefpath);
		exit(127);
	}
	if (write(fd, "\n", 1) != 1) {
		fprintf(stderr, "Unable to write 1 byte to %s, exiting.\n", headrefpath);
		exit(127);
	}
	close(fd);
}

/*
 * Check out commit sha in the new work tree and write its index, as a
 * checkout from no commit at all, counting the files on meter.
 * Inspired by GNU git, checkout() in builtin/clone.c:
 * https://github.com/git/git/blob/master/builtin/clone.c
 */
static void
clone_checkout(const char *sha, struct progress *meter)
{
	const struct twoway_words words = { "clone", "clone" };
	struct indexpath indexpath;
	struct twoway tw;
	uint8_t tree[HASH_BIN_SIZE];
	char treesha[HASH_SIZE + 1];
	int lockfd;

	/* The config just written says how files are written */
	if (config_parser() != 0)
		exit(128);
	lockfd = index_lock(true);
	if (lockfd == -1)
		exit(128);
	/* Nothing is there yet, so this fails only on what it cannot see */
	if (!twoway_check(&tw, NULL, sha, &words))
		exit(128);
	twoway_apply(&tw, meter);

	/* Fill in the cached trees, as git does after a clone */
	twoway_commit_tree(sha, tree);
	sha_bin_to_str(tree, treesha);
	treesha[HASH_SIZE] = '\0';
	tw.index.treeleaf = calloc(1, sizeof(*tw.index.treeleaf));
	if (tw.index.treeleaf == NULL) {
		fprintf(stderr, "Unable to allocate memory\n");
		exit(ENOMEM);
	}
	memcpy(tw.index.treeleaf->sha, tree, HASH_BIN_SIZE);
	memset(&indexpath, 0, sizeof(indexpath));
	indexpath.indextree = &tw.index;
	ITERATE_TREE(treesha, index_generate_treedata, &indexpath);

	index_commit(&tw.index, lockfd);
	twoway_free(&tw);
}

int
clone_main(int argc, char *argv[])
{
	struct smart_head smart_head;
	char *repodir;
	char *uri;
	struct transport_handler *chandler;
	struct progress *meter;
	int ret = 0;
	int ch;
	int asked = -1;		/* --progress or --no-progress */
	int flags = 0;
	bool quiet = false;

	argc--; argv++;

	opterr = 0;	/* Errors are reported below, worded as git does */
	while ((ch = getopt_long(argc, argv, "hq", long_options, NULL)) != -1)
		switch (ch) {
		case 'h':
			clone_usage(stdout);
			return (0);
		case 'q':
			quiet = true;
			break;
		case CLONE_OPT_PROGRESS:
			asked = 1;
			break;
		case CLONE_OPT_NO_PROGRESS:
			asked = 0;
			break;
		default:
			if (optopt != 0)
				fprintf(stderr, "error: unknown switch `%c'\n",
				    optopt);
			else
				fprintf(stderr, "error: unknown option `%s'\n",
				    argv[optind - 1] + 2);
			clone_usage(stderr);
			return (129);
		}
	/* Skip the options and a "--", keeping argv[0] as the command name */
	argc -= optind - 1;
	argv += optind - 1;

	if (argc > 3 || argc < 2) {
		fprintf(stderr, "fatal: %s\n\n", argc > 3 ?
		    "Too many arguments." :
		    "You must specify a repository to clone.");
		clone_usage(stderr);
		return (129);
	}

	uri = argv[1];
	if (argc == 3) {
		repodir = strdup(argv[2]);
		if (repodir == NULL) {
			fprintf(stderr, "Unable to allocate memory\n");
			exit(ENOMEM);
		}
	} else
		repodir = get_repo_dir(argv[1]);
	/* Leave room in PATH_MAX for the paths built under it */
	if (repodir[0] == '\0' || strlen(repodir) > PATH_MAX / 2) {
		fprintf(stderr, "fatal: invalid destination path '%s'\n",
		    repodir);
		exit(128);
	}

	/* Set dotgitpath */
	strlcpy(dotgitpath, repodir, PATH_MAX);
	strlcat(dotgitpath, "/.git/", PATH_MAX);

	chandler = transport_find_handler(uri);
	/* Check before anything is created on disk */
	if (chandler == NULL) {
		fprintf(stderr, "fatal: URI scheme not recognized for '%s'\n", uri);
		exit(128);
	}

	/* Make directories */
	clone_cleanup_keep_top = clone_prepare_dir(repodir);
	/* From here on, a failed clone removes what it created */
	clone_cleanup_dir = repodir;
	clone_cleanup_owner = getpid();
	atexit(clone_cleanup);
	if (mkdir(dotgitpath, 0755)) {
		fprintf(stderr, "fatal: unable to create %s: %s\n", dotgitpath,
		    strerror(errno));
		exit(128);
	}

	/* Make initial directories */
	init_dirinit(0);

	/* cap is OR'd into by proto_parse_response, so it must start at 0 */
	memset(&smart_head, 0, sizeof(smart_head));
	smart_head.refs = NULL;
	STAILQ_INIT(&smart_head.symrefs);
	ret = transport_read_refs(chandler, &smart_head);
	if (ret == -1) {
		fprintf(stderr, "Unable to clone repository.\n");
		ret = 128;
	}
	if (ret != 0)
		goto out;
	/* The remote's progress, and unless quiet our own */
	if (progress_wanted(asked, quiet))
		flags = TRANSPORT_PROGRESS | (quiet ? 0 : TRANSPORT_METERS);
	clone_get_pack(chandler, &smart_head, flags | TRANSPORT_CLONE);

	/* Populate .git/pack-refs */
	populate_packed_refs(repodir, &smart_head);

	if (!STAILQ_EMPTY(&smart_head.symrefs))
		populate_symrefs(repodir, &smart_head);
	/* Write the initial config file */
	clone_initial_config(uri, repodir, clone_head_branch_name(&smart_head));

	/* Write the sha of the remote HEAD's branch */
	write_refs_head_sha(&smart_head, repodir,
	    clone_head_branch_name(&smart_head));

	/* git counts the files unless quiet, into a pipe only when done */
	meter = quiet ? NULL : progress_new("Updating files",
	    isatty(STDERR_FILENO) ? 0 : PROGRESS_LAST);
	clone_checkout(smart_head.sha, meter);
	progress_free(meter);

out:
	/* The clone is complete: keep it */
	if (ret == 0)
		clone_cleanup_dir = NULL;
	else
		clone_cleanup();
	free(repodir);

	return (ret);
}
