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
 * ogit fetch: get a remote's new commits and update its remote-tracking
 * refs, as git does. Never touches the work tree, the index or a branch.
 */

#include <sys/types.h>
#include <sys/ioctl.h>
#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "lib/common.h"
#include "lib/commit.h"
#include "lib/ini.h"
#include "lib/progress.h"
#include "lib/ref.h"
#include "lib/transport.h"
#include "fetch.h"

/* At most this many commits are sent as have lines */
#define FETCH_MAX_HAVES		256

/* A ref the remote has, and where it is stored here */
struct fetch_ref {
	const char	*remote;		/* the remote's name for it */
	char		 sha[HASH_SIZE + 1];
	char		*local;			/* NULL: only to FETCH_HEAD */
	char		 old[HASH_SIZE + 1];
	bool		 has_old;
	bool		 for_merge;
	bool		 force;
	char		 code;			/* git's, \0 if it is unchanged */
	char		 summary[(2 * HASH_SIZE) + 4];
	const char	*error;
};

/* Every local ref and its object, read once, open addressing */
struct fetch_refmap {
	struct fetch_refmap_slot {
		char	*name;
		char	 sha[HASH_SIZE + 1];
	}		*slot;
	size_t		 n;
	size_t		 cap;
};

enum {
	FETCH_OPT_PROGRESS = 256,
	FETCH_OPT_NO_PROGRESS
};

static struct option long_options[] =
{
	{"quiet",	no_argument,	NULL,	'q'},
	{"progress",	no_argument,	NULL,	FETCH_OPT_PROGRESS},
	{"no-progress",	no_argument,	NULL,	FETCH_OPT_NO_PROGRESS},
	{NULL, 0, NULL, 0}
};

static void
fetch_usage(FILE *fp)
{
	fprintf(fp, "usage: ogit fetch [-q | --quiet] [--[no-]progress] "
	    "[<repository>]\n");
}

static void *
fetch_alloc(void *ptr, size_t count, size_t size)
{
	ptr = reallocarray(ptr, count, size);
	if (ptr == NULL) {
		fprintf(stderr, "Unable to allocate memory\n");
		exit(ENOMEM);
	}
	return (ptr);
}

/* FNV-1a, for ref names */
static size_t
fetch_refmap_hash(const char *name, size_t cap)
{
	uint64_t hash = 14695981039346656037ULL;

	for (; *name != '\0'; name++)
		hash = (hash ^ (unsigned char)*name) * 1099511628211ULL;
	return (hash % cap);
}

/* ref_foreach_cb: add a ref to the map, the first one seen winning */
static void
fetch_refmap_add(const char *name, const char *sha, void *arg)
{
	struct fetch_refmap *m = arg;
	struct fetch_refmap_slot *old;
	size_t i, oldcap;

	if ((m->n + 1) * 2 > m->cap) {
		old = m->slot;
		oldcap = m->cap;
		m->cap = m->cap > 0 ? m->cap * 2 : 1024;
		m->slot = calloc(m->cap, sizeof(*m->slot));
		if (m->slot == NULL) {
			fprintf(stderr, "Unable to allocate memory\n");
			exit(ENOMEM);
		}
		for (i = 0; i < oldcap; i++) {
			size_t j;

			if (old[i].name == NULL)
				continue;
			for (j = fetch_refmap_hash(old[i].name, m->cap);
			    m->slot[j].name != NULL; j = (j + 1) % m->cap)
				;
			m->slot[j] = old[i];
		}
		free(old);
	}
	for (i = fetch_refmap_hash(name, m->cap); m->slot[i].name != NULL;
	    i = (i + 1) % m->cap)
		if (strcmp(m->slot[i].name, name) == 0)
			return;
	m->slot[i].name = strdup(name);
	if (m->slot[i].name == NULL) {
		fprintf(stderr, "Unable to allocate memory\n");
		exit(ENOMEM);
	}
	strlcpy(m->slot[i].sha, sha, sizeof(m->slot[i].sha));
	m->n++;
}

/* The local ref name's object, or NULL if there is no such ref */
static const char *
fetch_refmap_get(const struct fetch_refmap *m, const char *name)
{
	if (m->cap == 0)
		return (NULL);
	for (size_t i = fetch_refmap_hash(name, m->cap);
	    m->slot[i].name != NULL; i = (i + 1) % m->cap)
		if (strcmp(m->slot[i].name, name) == 0)
			return (m->slot[i].sha);
	return (NULL);
}

static void
fetch_refmap_free(struct fetch_refmap *map)
{
	for (size_t i = 0; i < map->cap; i++)
		free(map->slot[i].name);
	free(map->slot);
}

/* ref_foreach_cb: queue the commit a ref names, through a tag */
static void
fetch_queue_ref(const char *name, const char *sha, void *arg)
{
	char target[HASH_SIZE + 1];

	if (commit_peel_tag(sha, target))
		commit_queue_push(arg, target);
	else
		commit_queue_push(arg, sha);
}

/* The newest commits we have, from every ref, as git sends them */
static int
fetch_collect_haves(char ***have)
{
	struct commit_queue queue = { 0 };
	struct commit_entry entry;
	char sha[HASH_SIZE + 1];
	int nhave = 0;

	*have = fetch_alloc(NULL, FETCH_MAX_HAVES, sizeof(**have));
	ref_foreach(fetch_queue_ref, &queue);
	if (ref_read("HEAD", sha))
		commit_queue_push(&queue, sha);
	while (nhave < FETCH_MAX_HAVES && commit_queue_pop(&queue, &entry)) {
		(*have)[nhave] = strdup(entry.sha);
		if ((*have)[nhave] == NULL) {
			fprintf(stderr, "Unable to allocate memory\n");
			exit(ENOMEM);
		}
		nhave++;
		for (int i = 0; i < entry.nparent; i++)
			commit_queue_push(&queue, entry.parent[i]);
		commit_entry_free(&entry);
	}
	commit_queue_free(&queue);
	return (nhave);
}

/* iterate_tree handler: every entry but a submodule's commit must exist */
static void
fetch_check_tree_entry(char *mode, uint8_t type, char *sha, char *filename,
    void *arg)
{
	bool *ok = arg;

	if (strcmp(mode, "160000") != 0 && !ref_object_exists(sha))
		*ok = false;
}

/*
 * Whether everything the nobjects objects of the new pack point to exists. The
 * repository had all it needed before, so then it still does.
 */
static bool
fetch_check_objects(const unsigned char *objects, int nobjects)
{
	struct decompressed_object dobj;
	struct commitcontent cc;
	char sha[HASH_SIZE + 1], target[HASH_SIZE + 1];
	char *content;
	size_t size;
	bool ok = true;
	int type;

	for (int x = 0; ok && x < nobjects; x++) {
		sha_bin_to_str((uint8_t *)objects + (x * HASH_BIN_SIZE), sha);
		sha[HASH_SIZE] = '\0';
		type = ref_object_type(sha);
		switch (type) {
		case OBJ_COMMIT:
			if (!commit_read(sha, &cc))
				return (false);
			ok = ref_object_exists(cc.treesha);
			for (int i = 0; ok && i < cc.numparent; i++)
				ok = ref_object_exists(cc.parent[i]);
			free_commitcontent(&cc);
			break;
		case OBJ_TREE:
			content = ref_object_content(sha, &size);
			dobj.data = (unsigned char *)content;
			dobj.size = size;
			dobj.deflated_size = 0;
			/* iterate_tree frees content */
			iterate_tree(&dobj, fetch_check_tree_entry, &ok);
			break;
		case OBJ_TAG:
			ok = commit_peel_tag(sha, target) &&
			    ref_object_exists(target);
			break;
		case OBJ_BLOB:
			break;
		default:
			ok = false;
		}
	}
	return (ok);
}

/*
 * Map the remote ref name through the refspec src:dst, each with at most
 * one '*'. Return the local name, or NULL if it does not match.
 */
static char *
fetch_map_ref(const char *name, const char *src, const char *dst)
{
	const char *sstar, *dstar;
	size_t pre, post, len = strlen(name);
	char *local;

	sstar = strchr(src, '*');
	if (sstar == NULL)
		return (strcmp(name, src) == 0 ? strdup(dst) : NULL);
	dstar = strchr(dst, '*');
	pre = sstar - src;
	post = strlen(sstar + 1);
	if (len <= pre + post || strncmp(name, src, pre) != 0 ||
	    strcmp(name + len - post, sstar + 1) != 0)
		return (NULL);
	if (asprintf(&local, "%.*s%.*s%s", (int)(dstar - dst), dst,
	    (int)(len - pre - post), name + pre, dstar + 1) == -1) {
		fprintf(stderr, "Unable to allocate memory\n");
		exit(ENOMEM);
	}
	return (local);
}

/* A refspec's '*' count must match on both sides, one at most */
static bool
fetch_refspec_valid(const char *src, const char *dst)
{
	const char *srcstar = strchr(src, '*'), *dststar;

	if (dst == NULL)
		return (srcstar == NULL);
	dststar = strchr(dst, '*');
	if ((srcstar == NULL) != (dststar == NULL))
		return (false);
	return (srcstar == NULL || (strchr(srcstar + 1, '*') == NULL &&
	    strchr(dststar + 1, '*') == NULL));
}

/*
 * Add the remote's tags that are new here and point at a commit we have
 * or fetch, as git follows them. After the pack, a tag counts if it came
 * with it, and so does what it points at.
 */
static void
fetch_follow_tags(struct smart_head *sh, struct fetch_ref *refs, int *nrefs,
    const struct fetch_refmap *local, const struct commit_set *tips,
    bool *followed, const char *src, const char *dst, bool after)
{
	const char *peeled;
	struct ref *ref;
	char *mapped;
	bool follow;

	for (int x = 0; x < sh->refcount; x++) {
		ref = &sh->refs[x];
		if (followed[x] || strncmp(ref->path, "refs/tags/", 10) != 0 ||
		    !common_ref_name_valid(ref->path) ||
		    !common_sha_hex_valid(ref->sha) ||
		    fetch_refmap_get(local, ref->path) != NULL)
			continue;
		/* A tag the refspec maps is fetched already */
		mapped = fetch_map_ref(ref->path, src, dst);
		if (mapped != NULL) {
			free(mapped);
			continue;
		}
			/* An annotated tag points at another object */
		peeled = ref->peeled[0] != '\0' ? ref->peeled : ref->sha;
		if (after)
			follow = ref_object_exists(ref->sha) &&
			    ref_object_exists(peeled);
		else
			follow = ref_object_exists(peeled) ||
			    commit_set_has(tips, peeled);
		if (!follow)
			continue;

		followed[x] = true;
		memset(&refs[*nrefs], 0, sizeof(refs[*nrefs]));
		refs[*nrefs].remote = ref->path;
		strlcpy(refs[*nrefs].sha, ref->sha, sizeof(refs[*nrefs].sha));
		refs[*nrefs].local = strdup(ref->path);
		if (refs[*nrefs].local == NULL) {
			fprintf(stderr, "Unable to allocate memory\n");
			exit(ENOMEM);
		}
		(*nrefs)++;
	}
}

/* git's short name for a ref: without refs/heads/, refs/tags/, ... */
static const char *
fetch_pretty(const char *name)
{
	static const char *prefix[] = { "refs/heads/", "refs/tags/",
	    "refs/remotes/" };

	for (size_t i = 0; i < nitems(prefix); i++)
		if (strncmp(name, prefix[i], strlen(prefix[i])) == 0)
			return (name + strlen(prefix[i]));
	return (name);
}

/* What git calls a ref in FETCH_HEAD: "branch", "tag", ... */
static const char *
fetch_kind(const char *name, const char **what)
{
	*what = fetch_pretty(name);
	if (strcmp(name, "HEAD") == 0) {
		*what = "";
		return ("");
	}
	if (strncmp(name, "refs/heads/", 11) == 0)
		return ("branch");
	if (strncmp(name, "refs/tags/", 10) == 0)
		return ("tag");
	if (strncmp(name, "refs/remotes/", 13) == 0)
		return ("remote-tracking branch");
	*what = name;
	return ("");
}

/* The terminal's width, as git finds it */
static int
fetch_term_columns(void)
{
	struct winsize ws;
	const char *columns = getenv("COLUMNS");

	if (columns != NULL && atoi(columns) > 0)
		return (atoi(columns));
	if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) == 0 && ws.ws_col > 0)
		return (ws.ws_col);
	return (80);
}

/*
 * The URL as git shows it: without a user name or password, a trailing
 * '/' or ".git"
 */
static char *
fetch_display_url(const char *url)
{
	const char *scheme, *at, *slash, *colon, *start = url;
	size_t len;
	char *out;

	scheme = strstr(url, "://");
	if (scheme != NULL) {
		/* user:password@ comes before the path */
		at = strchr(scheme + 3, '@');
		slash = strchr(scheme + 3, '/');
		if (at != NULL && (slash == NULL || at < slash)) {
			len = scheme + 3 - url;
			if (asprintf(&out, "%.*s%s", (int)len, url, at + 1) == -1)
				out = NULL;
		} else
			out = strdup(url);
	} else {
		at = strchr(url, '@');
		colon = strchr(url, ':');
		if (at != NULL && colon != NULL && at < colon)
			start = at + 1;
		out = strdup(start);
	}
	if (out == NULL) {
		fprintf(stderr, "Unable to allocate memory\n");
		exit(ENOMEM);
	}
	len = strlen(out);
	while (len > 0 && out[len - 1] == '/')
		len--;
	if (len > 4 && strncmp(out + len - 4, ".git", 4) == 0)
		len -= 4;
	out[len] = '\0';
	return (out);
}

/* The branch HEAD names, or NULL if it is detached */
static char *
fetch_head_branch(void)
{
	static char target[PATH_MAX];

	if (!ref_read_symref("HEAD", target, sizeof(target)) ||
	    strncmp(target, "refs/heads/", 11) != 0)
		return (NULL);
	return (target);
}

static struct section *
fetch_find_section(enum section_types type, const char *name)
{
	for (struct section *s = sections; s != NULL; s = s->next)
		if (s->type == type && s->repo_name != NULL &&
		    strcmp(s->repo_name, name) == 0)
			return (s);
	return (NULL);
}

/* Print one line of what changed, git's "From" line first, unless quiet */
static void
fetch_display(const struct fetch_opts *opts, const char *url, bool *shown_url,
    char code, int width, int refcol, const char *summary, const char *remote,
    const char *local, const char *error)
{
	if (opts->quiet)
		return;
	if (!*shown_url) {
		fprintf(stderr, "From %s\n", url);
		*shown_url = true;
	}
	fprintf(stderr, " %c %-*s %-*s -> %s", code, width, summary, refcol,
	    remote, local);
	if (error != NULL)
		fprintf(stderr, "  (%s)", error);
	fprintf(stderr, "\n");
}

/*
 * Fetch from remote, or the current branch's remote if it is NULL
 * Call after git_repository_path and config_parser
 * Return git's exit status
 */
int
fetch_run(const char *remote, const struct fetch_opts *opts)
{
	struct smart_head smart_head;
	struct transport_handler *handler;
	struct fetch_ref *refs;
	struct section *remote_section, *branch_section;
	struct symref *symref;
	const char *remote_name, *url, *refspec, *kind, *what;
	char *src = NULL, *dst = NULL, *branch, *display_url = NULL;
	char **have = NULL, path[PATH_MAX], target[PATH_MAX], spec[PATH_MAX];
	const char **want;
	unsigned char *objects;
	bool force = false, shown_url = false, rejected = false;
	bool lock_failed = false, bare;
	int nrefs = 0, nwant = 0, nhave = 0, nobjects;
	int width, refcol, columns, ret = 0, pass;
	FILE *fetch_head;
	struct commit_set tips = { 0 };
	struct fetch_refmap localrefs = { 0 };
	const char *old;
	bool *followed = NULL;

	/* FETCH_HEAD is emptied before the remote is contacted, as git does */
	snprintf(path, sizeof(path), "%s/FETCH_HEAD", dotgitpath);
	fetch_head = fopen(path, "w");
	if (fetch_head == NULL) {
		fprintf(stderr, "error: cannot open '%s': %s\n", path,
		    strerror(errno));
		return (1);
	}

	/* The current branch's remote, else origin */
	branch = fetch_head_branch();
	branch_section = branch != NULL ?
	    fetch_find_section(BRANCH, branch + 11) : NULL;
	if (remote != NULL)
		remote_name = remote;
	else if (branch_section != NULL && branch_section->remote != NULL)
		remote_name = branch_section->remote;
	else
		remote_name = "origin";

	/* A configured remote, or a URL fetched into FETCH_HEAD alone */
	remote_section = fetch_find_section(REMOTE, remote_name);
	if (remote_section != NULL && remote_section->url != NULL) {
		url = remote_section->url;
		refspec = remote_section->fetch;
	} else {
		url = remote_name;
		refspec = NULL;
	}
	handler = transport_find_handler((char *)url);
	if (handler == NULL) {
		fprintf(stderr, "fatal: '%s' does not appear to be a git "
		    "repository\nfatal: Could not read from remote "
		    "repository.\n\nPlease make sure you have the correct "
		    "access rights\nand the repository exists.\n", url);
		ret = 128;
		goto out;
	}

	if (refspec != NULL) {
		if (refspec[0] == '+') {
			force = true;
			refspec++;
		}
		if (strlcpy(spec, refspec, sizeof(spec)) >= sizeof(spec)) {
			fprintf(stderr, "fatal: invalid refspec '%s'\n",
			    refspec);
			ret = 128;
			goto out;
		}
		src = spec;
		dst = strchr(src, ':');
		if (dst != NULL)
			*dst++ = '\0';
		if (dst != NULL && *dst == '\0')
			dst = NULL;
		if (*src == '\0' || !fetch_refspec_valid(src, dst)) {
			fprintf(stderr, "fatal: invalid refspec '%s'\n",
			    refspec);
			ret = 128;
			goto out;
		}
	}

	memset(&smart_head, 0, sizeof(smart_head));
	STAILQ_INIT(&smart_head.symrefs);
	ret = transport_read_refs(handler, &smart_head);
	if (ret != 0) {
		fprintf(stderr, "fatal: Could not read from remote repository."
		    "\n\nPlease make sure you have the correct access rights\n"
		    "and the repository exists.\n");
		ret = 128;
		goto out;
	}

	/* Every local ref, read once: there may be very many */
	ref_foreach(fetch_refmap_add, &localrefs);

	/* Every ref the refspec maps, in the remote's order */
	refs = fetch_alloc(NULL, smart_head.refcount + 1, sizeof(*refs));
	for (int x = 0; x < smart_head.refcount && src != NULL; x++) {
		struct ref *ref = &smart_head.refs[x];
		char *local;

		/* A server's names are checked like any other */
		if (!common_ref_name_valid(ref->path) ||
		    !common_sha_hex_valid(ref->sha))
			continue;
		local = fetch_map_ref(ref->path, src, dst != NULL ? dst : src);
		if (local == NULL)
			continue;
		/* Without a destination, only to FETCH_HEAD */
		if (dst == NULL) {
			free(local);
			local = NULL;
		} else if (strncmp(local, "refs/", 5) != 0 ||
		    !common_ref_name_valid(local)) {
			free(local);
			continue;
		}
		memset(&refs[nrefs], 0, sizeof(refs[nrefs]));
		refs[nrefs].remote = ref->path;
		strlcpy(refs[nrefs].sha, ref->sha, sizeof(refs[nrefs].sha));
		refs[nrefs].local = local;
		refs[nrefs].force = force;
		nrefs++;
	}
	/* A refspec without '*' names a ref the remote must have */
	if (src != NULL && strchr(src, '*') == NULL && nrefs == 0) {
		fprintf(stderr, "fatal: couldn't find remote ref %s\n", src);
		ret = 128;
		goto out;
	}
	/* Without a refspec, the remote's HEAD goes to FETCH_HEAD */
	if (src == NULL && common_sha_hex_valid(smart_head.sha)) {
		memset(&refs[nrefs], 0, sizeof(refs[nrefs]));
		refs[nrefs].remote = "HEAD";
		strlcpy(refs[nrefs].sha, smart_head.sha, sizeof(refs[nrefs].sha));
		refs[nrefs].for_merge = true;
		nrefs++;
	}

	/* Tags follow what is fetched, when the refspec stores refs */
	followed = calloc(smart_head.refcount + 1, sizeof(*followed));
	if (followed == NULL) {
		fprintf(stderr, "Unable to allocate memory\n");
		exit(ENOMEM);
	}
	for (int x = 0; x < nrefs; x++)
		commit_set_add(&tips, refs[x].sha);
	if (dst != NULL)
		fetch_follow_tags(&smart_head, refs, &nrefs, &localrefs, &tips,
		    followed, src, dst, false);

	bare = false;
	for (struct section *s = sections; s != NULL; s = s->next)
		if (s->type == CORE && s->bare == TRUE)
			bare = true;
	for (int x = 0; x < nrefs; x++) {
		if (refs[x].local == NULL)
			continue;
		/* The checked out branch is never fetched into */
		if (!bare && branch != NULL &&
		    strcmp(refs[x].local, branch) == 0) {
			fprintf(stderr, "fatal: refusing to fetch into branch "
			    "'%s' checked out at '%.*s'\n", branch,
			    (int)(strlen(dotgitpath) - 5), dotgitpath);
			ret = 128;
			goto out;
		}
		old = fetch_refmap_get(&localrefs, refs[x].local);
		if (old != NULL) {
			refs[x].has_old = true;
			strlcpy(refs[x].old, old, sizeof(refs[x].old));
		}
		/* The current branch's upstream is the one to merge */
		if (branch_section != NULL && branch_section->remote != NULL &&
		    branch_section->merge != NULL &&
		    strcmp(branch_section->remote, remote_name) == 0 &&
		    strcmp(branch_section->merge, refs[x].remote) == 0)
			refs[x].for_merge = true;
	}

	/* Ask only for what is not here yet */
	want = fetch_alloc(NULL, nrefs + 1, sizeof(*want));
	for (int x = 0; x < nrefs; x++)
		if (!ref_object_exists(refs[x].sha))
			want[nwant++] = refs[x].sha;
	if (nwant > 0) {
		nhave = fetch_collect_haves(&have);
		nobjects = transport_receive_pack(handler, want, nwant,
		    (const char **)have, nhave, &objects,
		    (opts->progress ? TRANSPORT_PROGRESS : 0) |
		    (opts->progress && !opts->quiet ? TRANSPORT_METERS : 0));
		/* A ref must never name something that is not all here */
		for (int x = 0; x < nrefs; x++)
			if (!ref_object_exists(refs[x].sha))
				nobjects = -1;
		if (nobjects == -1 || !fetch_check_objects(objects, nobjects)) {
			fprintf(stderr, "error: %s did not send all necessary "
			    "objects\n\n", url);
			ret = 1;
			goto out;
		}
		free(objects);
		for (int x = 0; x < nhave; x++)
			free(have[x]);
		free(have);

		/* And the tags that came with the pack */
		if (dst != NULL)
			fetch_follow_tags(&smart_head, refs, &nrefs,
			    &localrefs, &tips, followed, src, dst, true);
	}
	free(want);

	/* What happens to each ref, and git's summary of it */
	for (int x = 0; x < nrefs; x++) {
		struct fetch_ref *entry = &refs[x];

		if (entry->local == NULL || (entry->has_old &&
		    strcmp(entry->old, entry->sha) == 0))
			continue;
		if (!entry->has_old) {
			entry->code = '*';
			snprintf(entry->summary, sizeof(entry->summary), "%s",
			    strncmp(entry->remote, "refs/tags/", 10) == 0 ?
			    "[new tag]" : strncmp(entry->remote, "refs/heads/",
			    11) == 0 ? "[new branch]" : "[new ref]");
		} else if (strncmp(entry->local, "refs/tags/", 10) == 0) {
			entry->code = entry->force ? 't' : '!';
			snprintf(entry->summary, sizeof(entry->summary), "%s",
			    entry->force ? "[tag update]" : "[rejected]");
			if (!entry->force)
				entry->error = "would clobber existing tag";
		} else if (commit_is_ancestor(entry->old, entry->sha)) {
			entry->code = ' ';
			snprintf(entry->summary, sizeof(entry->summary),
			    "%.*s..%.*s",
			    ref_abbrev(entry->old), entry->old,
			    ref_abbrev(entry->sha),
			    entry->sha);
		} else if (entry->force) {
			entry->code = '+';
			snprintf(entry->summary, sizeof(entry->summary),
			    "%.*s...%.*s",
			    ref_abbrev(entry->old), entry->old,
			    ref_abbrev(entry->sha),
			    entry->sha);
			entry->error = "forced update";
		} else {
			entry->code = '!';
			snprintf(entry->summary, sizeof(entry->summary),
			    "[rejected]");
			entry->error = "non-fast-forward";
		}
		if (entry->code == '!')
			rejected = true;
	}

	/* Column widths, as git works them out */
	width = 7;
	for (int x = 0; x < nrefs; x++) {
		int abbrev = ref_abbrev(refs[x].sha);

		if (abbrev > width)
			width = abbrev;
	}
	width = (2 * width) + 3;
	/* git pads nothing when a fetch rejects a ref */
	if (rejected)
		width = 1;
	refcol = 10;
	columns = fetch_term_columns();
	for (int x = 0; x < nrefs; x++) {
		int rlen, llen;

		if (refs[x].code == '\0')
			continue;
		rlen = strlen(fetch_pretty(refs[x].remote));
		llen = strlen(fetch_pretty(refs[x].local));
		if (21 + rlen + 4 + llen < columns && rlen > refcol)
			refcol = rlen;
	}

	display_url = fetch_display_url(url);

	/* The ref to merge first, then the others, as git writes them */
	for (pass = 0; pass < 2; pass++)
	for (int x = 0; x < nrefs; x++) {
		struct fetch_ref *entry = &refs[x];

		if (entry->for_merge != (pass == 0))
			continue;
		kind = fetch_kind(entry->remote, &what);
		fprintf(fetch_head, "%s\t%s\t", entry->sha,
		    entry->for_merge ? "" : "not-for-merge");
		if (*kind != '\0')
			fprintf(fetch_head, "%s '%s' of ", kind, what);
		else if (*what != '\0')
			fprintf(fetch_head, "'%s' of ", what);
		fprintf(fetch_head, "%s\n", display_url);

		if (entry->local == NULL) {
			fetch_display(opts, display_url, &shown_url, '*',
			    width, refcol, *kind != '\0' ? kind : "branch",
			    *kind != '\0' ? what : "HEAD", "FETCH_HEAD", NULL);
			continue;
		}
		if (entry->code == '\0')
			continue;
		if (entry->code != '!' && !ref_write(entry->local,
		    entry->sha)) {
			entry->code = '!';
			entry->error = "unable to update local ref";
			lock_failed = true;
		}
		fetch_display(opts, display_url, &shown_url, entry->code,
		    width, refcol,
		    entry->summary, fetch_pretty(entry->remote),
		    fetch_pretty(entry->local),
		    entry->error);
	}
	if (fclose(fetch_head) != 0) {
		fprintf(stderr, "error: cannot write '%s'\n", path);
		ret = 1;
	}
	fetch_head = NULL;

	/* refs/remotes/<remote>/HEAD follows the remote's HEAD, if missing */
	snprintf(path, sizeof(path), "refs/remotes/%s/HEAD", remote_name);
	if (remote_section != NULL && dst != NULL &&
	    !ref_read_symref(path, target, sizeof(target)) &&
	    !ref_read(path, target)) {
		STAILQ_FOREACH(symref, &smart_head.symrefs, link) {
			char *local;

			if (strcmp(symref->symbol, "HEAD") != 0 ||
			    !common_ref_name_valid(symref->path))
				continue;
			local = fetch_map_ref(symref->path, src, dst);
			if (local != NULL && strncmp(local, "refs/remotes/",
			    13) == 0 && common_ref_name_valid(local) &&
			    ref_read(local, target))
				(void)ref_write_symref(path, local);
			free(local);
			break;
		}
	}

	if (rejected || lock_failed)
		ret = 1;
out:
	if (fetch_head != NULL)
		fclose(fetch_head);
	free(display_url);
	free(followed);
	commit_set_free(&tips);
	fetch_refmap_free(&localrefs);
	return (ret);
}

int
fetch_main(int argc, char *argv[])
{
	struct fetch_opts opts = { false, false };
	int ch, asked = -1;

	argc--; argv++;

	opterr = 0;	/* Errors are reported below, worded as git does */
	while ((ch = getopt_long(argc, argv, "hq", long_options, NULL)) != -1)
		switch (ch) {
		case 'h':
			fetch_usage(stdout);
			return (0);
		case 'q':
			opts.quiet = true;
			break;
		case FETCH_OPT_PROGRESS:
			asked = 1;
			break;
		case FETCH_OPT_NO_PROGRESS:
			asked = 0;
			break;
		default:
			if (optopt != 0)
				fprintf(stderr, "error: unknown switch `%c'\n",
				    optopt);
			else
				fprintf(stderr, "error: unknown option `%s'\n",
				    argv[optind - 1] + 2);
			fetch_usage(stderr);
			return (129);
		}
	argc -= optind;
	argv += optind;
	if (argc > 1) {
		fprintf(stderr, "fatal: refspecs on the command line are not "
		    "supported yet\n");
		return (128);
	}

	if (git_repository_path() != 0) {
		fprintf(stderr, "fatal: not a git repository (or any of the "
		    "parent directories): .git\n");
		return (128);
	}
	if (config_parser() != 0)
		return (128);

	opts.progress = progress_wanted(asked, opts.quiet);
	return (fetch_run(argc == 1 ? argv[0] : NULL, &opts));
}
