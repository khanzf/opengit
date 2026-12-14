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
#include "lib/zlib-handler.h"
#include "clone.h"
#include "init.h"

/* The most ref advertisement a server may send, in bytes */
#define CLONE_MAX_ADVERTISEMENT	(256 * 1024 * 1024)

static struct clone_handler clone_handlers[] = {
	{
		.matcher = match_http,
		.run_service = http_run_service,
		.get_pack_stream = http_get_pack_stream,
#ifdef NDEBUG
		.name = "http",
#endif
	},
	{
		.matcher = match_ssh,
		.run_service = ssh_run_service,
		.get_pack_stream = ssh_get_pack_stream,
#ifdef NDEBUG
		.name = "ssh",
#endif
	},
};

/* XXX Assume ssh by default? */
static struct clone_handler *default_handler = NULL;

/* Set while a clone is in progress: removed if the clone fails */
static char *clone_cleanup_dir = NULL;
/* The directory existed before the clone: empty it, but keep it */
static bool clone_cleanup_keep_top = false;

/* Description: Removes a failed, partial clone, as git does (atexit(3)) */
static void
clone_cleanup(void)
{
	char *paths[2];
	FTS *fts;
	FTSENT *ent;

	if (clone_cleanup_dir == NULL)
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
	DIR *d;
	bool empty = true;

	d = opendir(dir);
	if (d == NULL)
		return (false);
	while (empty && (de = readdir(d)) != NULL)
		if (strcmp(de->d_name, ".") != 0 &&
		    strcmp(de->d_name, "..") != 0)
			empty = false;
	closedir(d);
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
	fprintf(fp, "usage: ogit clone [--] <repo> [<dir>]\n");
}

static struct option long_options[] =
{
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
	int x, end;

	x = strlen(path);
	if (x > 0 && path[x-1] == '/')
		x--;
	end = x;
	/* Check if the URL ends in .git or .git/ */
	if (x >= 4 && !strncmp(path+x-4, ".git", 4))
		end = x - 4;

	/* Find the last '/', or the ':' of an scp-style ssh path */
	for(;x != 0 && path[x-1] != '/' && path[x-1] != ':';x--);
	if (x == 0 || end <= x) {
		fprintf(stderr, "fatal: could not guess a directory name from "
		    "'%s'\n", path);
		exit(128);
	}

	reponame = strndup(path+x, end-x);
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

/* Description: Whether a tree entry's name is safe to check out */
static bool
clone_valid_tree_name(const char *name)
{
	if (name[0] == '\0' || strchr(name, '/') != NULL)
		return (false);
	if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0)
		return (false);
	if (strcasecmp(name, ".git") == 0)
		return (false);
	return (true);
}

/*
 * Description: Creates a work tree directory. An existing one must be a
 * real directory, not a symlink a crafted tree put there.
 */
static void
clone_mkdir(const char *path)
{
	struct stat sb;
	int error;

	if (mkdir(path, 0777) == 0)
		return;
	error = errno;
	if (error == EEXIST && lstat(path, &sb) == 0 && S_ISDIR(sb.st_mode))
		return;
	if (error == EEXIST) {
		fprintf(stderr, "fatal: refusing to check out into %s: "
		    "it exists and is not a directory\n",
		    common_quote_path(path));
		exit(128);
	}
	fprintf(stderr, "fatal: unable to create %s: %s\n",
	    common_quote_path(path), strerror(error));
	exit(128);
}

/*
 * Description: Used to loop through each tree object and iteratively
 * through each sub-tree object.
 * Handler for iterate_tree
 */
void
generate_tree_item(char *mode, uint8_t type, char *sha, char *filename, void *arg)
{
	char *prefix = arg;
	char *buildpath = prefix;
	char *fn = prefix + strlen(prefix);
	long lmode;
	int n;

	if (!clone_valid_tree_name(filename)) {
		fprintf(stderr, "fatal: refusing to check out invalid path %s\n",
		    common_quote_path(filename));
		exit(128);
	}
	/* fn points into prefix, a PATH_MAX buffer */
	n = snprintf(fn, PATH_MAX - (fn - prefix), "/%s", filename);
	if (n < 0 || n >= PATH_MAX - (fn - prefix)) {
		*fn = '\0';
		fprintf(stderr, "fatal: path too long: %s/%s\n",
		    common_quote_path(prefix), common_quote_path(filename));
		exit(128);
	}

	lmode = strtol(mode, NULL, 8);
	if (type == OBJ_TREE) {
		clone_mkdir(buildpath);
		ITERATE_TREE(sha, generate_tree_item, prefix);
	}
	else if (lmode == 0160000) {
		/* A submodule is checked out as an empty directory, as git does */
		clone_mkdir(buildpath);
	}
	else if (lmode == 0120000) {
		/* A symlink's blob holds the link target */
		struct decompressed_object target = { NULL, 0, 0 };
		unsigned char *nul;
		char *link;

		CONTENT_HANDLER(sha, buffer_cb, pack_buffer_cb, &target);
		link = (char *)target.data;
		/* A loose object still has its "blob <size>\0" header */
		if (target.data != NULL &&
		    (nul = memchr(target.data, '\0', target.size)) != NULL) {
			link = (char *)nul + 1;
			target.size -= (nul + 1) - target.data;
		}
		link = strndup(link ? link : "", target.size);
		if (link == NULL || symlink(link, buildpath) != 0) {
			const char *why = strerror(errno);

			fprintf(stderr, "fatal: unable to create symlink %s: %s\n",
			    common_quote_path(buildpath), why);
			exit(128);
		}
		free(link);
		free(target.data);
	}
	else {
		struct writer_args writer_args;
		int buildfd;

		/*
		 * O_EXCL
		 * O_NOFOLLOW: refuse duplicate entries and symlinks
		 */
		buildfd = open(buildpath, O_CREAT|O_WRONLY|O_EXCL|O_NOFOLLOW,
		    (lmode & 0111) ? 0755 : 0644);
		if (buildfd == -1) {
			const char *why = strerror(errno);

			fprintf(stderr, "fatal: unable to create %s: %s\n",
			    common_quote_path(buildpath), why);
			exit(128);
		}
		writer_args.fd = buildfd;
		writer_args.sent = 0;

		CONTENT_HANDLER(sha, write_cb, write_pack_cb, &writer_args);
		close(buildfd);
	}
	*fn = '\0';
}

/* Make room for need bytes, doubling the buffer so growing it stays linear */
static void
clone_grow(char **buf, size_t *cap, size_t need)
{
	size_t newcap;
	char *grown;

	if (need <= *cap)
		return;
	newcap = *cap > 0 ? *cap : 4096;
	while (newcap < need) {
		if (newcap > SIZE_MAX / 2) {
			fprintf(stderr, "Unable to allocate memory.\n");
			exit(ENOMEM);
		}
		newcap *= 2;
	}
	grown = realloc(*buf, newcap);
	if (grown == NULL) {
		fprintf(stderr, "Unable to allocate memory.\n");
		exit(ENOMEM);
	}
	*buf = grown;
	*cap = newcap;
}

static int
clone_generic_build_done(char **content, size_t *cap, int content_length)
{
	clone_grow(content, cap, content_length + 14);
	strlcpy(*content+content_length, "00000009done\n\0", 14);
	return (13); // Always the same length
}

/* Only the capabilities argument is optional: they go on the first want */
static int
clone_generic_build_want(char **content, size_t *cap, int content_length,
    const char *capabilities, const char *sha)
{
	char line[3000]; // XXX Bad approach
	int len;

	if (capabilities != NULL) {
		/* size + want + space + SHA(40) + space + capabilities + newline */
		len = PKTSIZELEN + 4 + 1 + HASH_SIZE + 1 + strlen(capabilities) + 1;
		snprintf(line, sizeof(line), "%04xwant %s %s\n", len, sha,
		    capabilities);
	} else {
		/* size + want + space + SHA(40) + newline */
		len = PKTSIZELEN + 4 + 1 + HASH_SIZE + 1;
		snprintf(line, sizeof(line), "%04xwant %s\n", len, sha);
	}
	clone_grow(content, cap, content_length + len + 1);
	strlcpy(*content+content_length, line, len+1);

	return (len);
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

static int
clone_sha_cmp(const void *a, const void *b)
{
	return (strcmp(*(const char * const *)a, *(const char * const *)b));
}

static int
clone_build_post_content(struct smart_head *smart_head, char **content)
{
	int content_length;
	int x, nwant = 0;
	const char **want;
	size_t cap = 0;
	char *capabilities = "multi_ack_detailed no-done side-band-64k ofs-delta deepen-since deepen-not agent=opengit/0.0.1-pre";

	content_length = 0;

	content_length += clone_generic_build_want(content, &cap,
	    content_length, capabilities, smart_head->sha);

	/* Want every branch and tag, so that the refs written are complete */
	want = reallocarray(NULL, smart_head->refcount > 0 ?
	    smart_head->refcount : 1, sizeof(*want));
	if (want == NULL) {
		fprintf(stderr, "Unable to allocate memory.\n");
		exit(ENOMEM);
	}
	for (x = 0; x < smart_head->refcount; x++)
		if (clone_wanted_ref(&smart_head->refs[x]) &&
		    strcmp(smart_head->refs[x].sha, smart_head->sha) != 0)
			want[nwant++] = smart_head->refs[x].sha;

	/* Sort them so each SHA is sent once, as a duplicate is next to it */
	qsort(want, nwant, sizeof(*want), clone_sha_cmp);
	for (x = 0; x < nwant; x++) {
		if (x > 0 && strcmp(want[x], want[x - 1]) == 0)
			continue;
		content_length += clone_generic_build_want(content, &cap,
		    content_length, NULL, want[x]);
	}
	free(want);

	content_length += clone_generic_build_done(content, &cap,
	    content_length);

	return (content_length);
}

static void
clone_generic_get_pack(struct clone_handler *chandler, int packfd, struct smart_head *smart_head)
{
	char *content = NULL;
	FILE *stream;

	clone_build_post_content(smart_head, &content);
	stream = chandler->get_pack_stream(chandler, content);

	proto_process_pack(packfd, stream);

	fclose(stream);
	free(content);
}

int
clone_generic(struct clone_handler *chandler, char *repodir,
	struct smart_head *smart_head)
{
	int packfd;
	struct packfileinfo packfileinfo;
	struct index_entry *index_entry;
	char path[PATH_MAX], packtmp[PATH_MAX];
	char packpath[PATH_MAX], idxpath[PATH_MAX], revpath[PATH_MAX];
	int len, ret;
	FILE *stream;
	char *response;
	char *newpath;
	SHA1_CTX packctx;
	SHA1_CTX idxctx;

	/* Downloaded under a temporary name, as git does, then named */
	snprintf(path, PATH_MAX, "%sobjects/pack/", dotgitpath);
	packfd = pack_mkstemp(path, "tmp_pack_XXXXXX", packtmp,
	    sizeof(packtmp), true);
again:
	response = NULL;
	stream = chandler->run_service(chandler, "git-upload-pack");
	if (stream == NULL) {
		/* Retry once with ".git" added, unless the path already ends in it */
		size_t plen = strlen(*chandler->path);

		if (plen < 4 ||
		    strcmp(*chandler->path + plen - 4, ".git") != 0) {
			/* We'll try again with .git (+ null terminator) */
			if (asprintf(&newpath, "%s.git", *chandler->path) == -1) {
				fprintf(stderr, "Unable to allocate memory.\n");
				exit(ENOMEM);
			}
			free(*chandler->path);
			*chandler->path = newpath;
			goto again;
		}

		fprintf(stderr, "Unable to clone repository.\n");
		ret = 128;
		goto out;
	}

	int pktsize;
	char out[MAXPKTSIZE + PKTSIZELEN + 1];
	char *endptr;
	int r;
	bool inservice = false;
	size_t added = 0, cap = 0;

	/* Read the ref advertisement up to its flush, with a size cap */
	do {
		/* Read the packet size: 4 hexadecimal digits */
		r = fread(out, 1, PKTSIZELEN, stream);
		if (r != PKTSIZELEN) {
			fprintf(stderr, "fatal: could not read from remote repository\n");
			exit(128);
		}
		out[PKTSIZELEN] = '\0';
		pktsize = (int)strtol(out, &endptr, 16);
		if (*endptr != '\0' || out[0] == '-' || out[0] == '+' ||
		    out[0] == ' ') {
			fprintf(stderr, "fatal: protocol error: bad line length "
			    "character: %.4s\n", isprint((unsigned char)out[0]) ?
			    out : "????");
			exit(128);
		}

		if (inservice == false) {
			/* Break if the packet was 0. */
			if (pktsize == 0)
				break;
			if (pktsize < PKTSIZELEN ||
			    pktsize > MAXPKTSIZE + PKTSIZELEN) {
				fprintf(stderr, "Invalid packet length %d, exiting.\n",
				    pktsize);
				exit(128);
			}
			r += fread(out + PKTSIZELEN, 1, pktsize - PKTSIZELEN,
			    stream);
			if (r != pktsize) {
				fprintf(stderr, "fatal: the remote end hung up unexpectedly (expected %d bytes, read %d)\n", pktsize, r);
				exit(128);
			}
			if (strncmp(out+PKTSIZELEN, "# service=", 10) == 0)
				inservice = true;
		} else {
			/* The service line is followed by a flush packet */
			if (pktsize != 0) {
				fprintf(stderr, "fatal: protocol error: expected "
				    "flush after service line\n");
				exit(128);
			}
			inservice = false;
		}

		if (added + r > CLONE_MAX_ADVERTISEMENT) {
			fprintf(stderr, "fatal: protocol error: ref advertisement "
			    "larger than %d MiB\n", CLONE_MAX_ADVERTISEMENT >> 20);
			exit(128);
		}
		/* Append read bytes to the end */
		clone_grow(&response, &cap, added + r);
		memcpy(response + added, out, r);
		added += r;
	} while (r >= PKTSIZELEN);

	clone_grow(&response, &cap, added + PKTSIZELEN);
	memcpy(response + added, PKTFLUSH, PKTSIZELEN);
	added += PKTSIZELEN;

	fclose(stream);

	ret = proto_parse_response(response, added, smart_head);
	free(response);
	if (ret)
		goto out;
	clone_generic_get_pack(chandler, packfd, smart_head);

	/* Jump to the beginning of the file */
	lseek(packfd, 0, SEEK_SET);

	SHA1_Init(&packctx);
	SHA1_Init(&idxctx);

	/* Index every object, checking the pack against its checksum */
	index_entry = pack_index_objects(packfd, &packfileinfo, &packctx,
	    &idxctx);
	if (fsync(packfd) == -1 || close(packfd) == -1) {
		fprintf(stderr, "fatal: unable to write %s: %s\n", packtmp,
		    strerror(errno));
		exit(128);
	}

	/* Sort the index entry */
	qsort(index_entry, packfileinfo.nobjects, sizeof(struct index_entry),
	    sortindexentry);

	/* pack-<checksum>.pack, .rev and .idx, named and ordered as git does */
	len = snprintf(path, PATH_MAX, "%sobjects/pack/pack-", dotgitpath);
	for (int x = 0; x < 20 && len < PATH_MAX; x++)
		len += snprintf(path + len, PATH_MAX - len, "%02x",
		    packfileinfo.sha[x]);
	if (len + 5 >= PATH_MAX) {
		fprintf(stderr, "fatal: path too long: %s\n", path);
		exit(128);
	}
	snprintf(packpath, PATH_MAX, "%s.pack", path);
	snprintf(idxpath, PATH_MAX, "%s.idx", path);
	snprintf(revpath, PATH_MAX, "%s.rev", path);
	pack_rename(packtmp, packpath);
	pack_write_index_files(&packfileinfo, index_entry, &idxctx, idxpath,
	    revpath, true);
	free(index_entry);
	ret = 0;
out:
	return (ret);
}

void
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

int
clone_main(int argc, char *argv[])
{
	struct smart_head smart_head;
	char *repodir;
	char *uri;
	char inodepath[PATH_MAX];
	struct clone_handler *chandler;
	struct indextree indextree;
	struct indexpath indexpath;
	struct treeleaf treeleaf;
	struct decompressed_object decompressed_object;
	struct commitcontent commitcontent;
	int nch, ret = 0;
	int packfd;
	int ch;
	int e;
	bool found;

	argc--; argv++;

	opterr = 0;	/* Errors are reported below, worded as git does */
	while ((ch = getopt_long(argc, argv, "h", long_options, NULL)) != -1)
		switch (ch) {
		case 'h':
			clone_usage(stdout);
			return (0);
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

	found = false;
	chandler = NULL;
	for (nch = 0; nch < nitems(clone_handlers); ++nch) {
		chandler = &clone_handlers[nch];
		assert(chandler->matcher != NULL);

		if (chandler->matcher(chandler, uri)) {
#ifdef NDEBUG
			fprintf(stderr, "Debug: Handler identified: %s\n",
				chandler->name);
#endif
			found = true;
			break;
		}
	}

	/* Use the default handler, if there is one, for an unmatched URI */
	if (!found)
		chandler = default_handler;
	/* Check before anything is created on disk */
	if (chandler == NULL) {
		fprintf(stderr, "fatal: URI scheme not recognized for '%s'\n", uri);
		exit(128);
	}

	/* Make directories */
	clone_cleanup_keep_top = clone_prepare_dir(repodir);
	/* From here on, a failed clone removes what it created */
	clone_cleanup_dir = repodir;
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
	ret = clone_generic(chandler, repodir, &smart_head);
	if (ret != 0)
		goto out;

	/* Populate .git/pack-refs */
	populate_packed_refs(repodir, &smart_head);

	if (!STAILQ_EMPTY(&smart_head.symrefs))
		populate_symrefs(repodir, &smart_head);
	/* Write the initial config file */
	clone_initial_config(uri, repodir, clone_head_branch_name(&smart_head));

	/* Write the sha of the remote HEAD's branch */
	write_refs_head_sha(&smart_head, repodir,
	    clone_head_branch_name(&smart_head));

	/* Retrieve the commit header and parse it out */
	decompressed_object.data = NULL;
	decompressed_object.size = 0;
	decompressed_object.deflated_size = 0;
	CONTENT_HANDLER(smart_head.sha, buffer_cb, pack_buffer_cb,
		&decompressed_object);
	parse_commitcontent(&commitcontent, (char *)decompressed_object.data,
		decompressed_object.size);

	strlcpy(inodepath, repodir, PATH_MAX);
	ITERATE_TREE(commitcontent.treesha, generate_tree_item, inodepath);

	indextree.version = INDEX_VERSION_2;
	indextree.entries = 0;
	indexpath.indextree = &indextree;
	e = snprintf(inodepath, PATH_MAX, "%s/", repodir);
	indexpath.fullpath = inodepath;
	indexpath.path = (char *)inodepath + e;

	indextree.dircleaf = NULL;
	indextree.treeleaf = &treeleaf;

	/* Terminate the string */
	indexpath.path[0] = '\0';

	ITERATE_TREE(commitcontent.treesha, index_generate_indextree, &indexpath);

	treeleaf.entry_count = 0;
	treeleaf.local_tree_count = 0;
	treeleaf.total_tree_count = 0;
	treeleaf.subtree = NULL;
	/* The cache-tree extension stores the sha as-is, in network order */
	sha_str_to_bin_network(commitcontent.treesha, treeleaf.sha);

	indexpath.current_position = 0;

	ITERATE_TREE(commitcontent.treesha, index_generate_treedata, &indexpath);


	strlcpy(inodepath, dotgitpath, PATH_MAX);
	strlcat(inodepath, "/index", PATH_MAX);
	packfd = open(inodepath, O_CREAT|O_RDWR, 0666);
	if (packfd == -1) {
		fprintf(stderr, "fatal: unable to create %s: %s\n", inodepath, strerror(errno));
		exit(128);
	}
	index_write(&indextree, packfd);

out:
	/* The clone is complete: keep it */
	if (ret == 0)
		clone_cleanup_dir = NULL;
	else
		clone_cleanup();
	free(repodir);
//	free(treeleaf.subtree); /* Allocated by index_generate_treedata */

	return (ret);
}
