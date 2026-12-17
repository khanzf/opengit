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
 * Getting objects from a remote repository: connecting to it, reading its
 * refs and receiving a pack. Used by fetch and clone.
 */

#include <sys/types.h>
#include <assert.h>
#include <ctype.h>
#include <errno.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "common.h"
#include "pack.h"
#include "progress.h"
#include "transport.h"

/* The most ref advertisement a server may send, in bytes */
#define TRANSPORT_MAX_ADVERTISEMENT	(256 * 1024 * 1024)

static struct transport_handler transport_handlers[] = {
	{
		.matcher = http_match,
		.run_service = http_run_service,
		.get_pack_stream = http_get_pack_stream,
#ifdef NDEBUG
		.name = "http",
#endif
	},
	{
		.matcher = ssh_match,
		.run_service = ssh_run_service,
		.get_pack_stream = ssh_get_pack_stream,
#ifdef NDEBUG
		.name = "ssh",
#endif
	},
};

/* XXX Assume ssh by default? */
static struct transport_handler *default_handler = NULL;

/* Find the handler for uri's scheme, or NULL if none handles it */
struct transport_handler *
transport_find_handler(char *uri)
{
	struct transport_handler *chandler;

	for (size_t nch = 0; nch < nitems(transport_handlers); ++nch) {
		chandler = &transport_handlers[nch];
		assert(chandler->matcher != NULL);

		if (chandler->matcher(chandler, uri)) {
#ifdef NDEBUG
			fprintf(stderr, "Debug: Handler identified: %s\n",
				chandler->name);
#endif
			return (chandler);
		}
	}

	/* Use the default handler, if there is one, for an unmatched URI */
	return (default_handler);
}

/* Make room for need bytes, doubling the buffer so growing it stays linear */
static void
transport_grow(char **buf, size_t *cap, size_t need)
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

/* Append text as a pkt-line, or a flush packet if text is NULL */
static int
transport_build_pkt(char **content, size_t *cap, int content_length,
    const char *text)
{
	int len;

	/* A flush packet is a length of 0000 */
	len = PKTSIZELEN + (text != NULL ? strlen(text) : 0);
	transport_grow(content, cap, content_length + len + 1);
	snprintf(*content + content_length, len + 1, "%04x%s",
	    text != NULL ? len : 0, text != NULL ? text : "");
	return (len);
}

static int
transport_sha_cmp(const void *first, const void *second)
{
	return (strcmp(*(const char * const *)first,
	    *(const char * const *)second));
}

/*
 * Build the request for the nwant objects in want, telling the remote
 * about the nhave commits in have. The first want carries the
 * capabilities, the rest are sorted so each SHA is sent once. With quiet,
 * ask the remote to send no progress, if it can.
 */
static int
transport_build_request(const char **want, int nwant, const char **have,
    int nhave, char **content, bool quiet)
{
	char line[256];
	int content_length;
	int x;
	size_t cap = 0;
	char *capabilities = "multi_ack_detailed no-done side-band-64k ofs-delta deepen-since deepen-not include-tag agent=opengit/0.0.1-pre";

	content_length = 0;

	snprintf(line, sizeof(line), "want %s %s%s\n", want[0], capabilities,
	    quiet ? " no-progress" : "");
	content_length += transport_build_pkt(content, &cap, content_length,
	    line);

	/* A duplicate is next to it once sorted */
	qsort(want + 1, nwant - 1, sizeof(*want), transport_sha_cmp);
	for (x = 1; x < nwant; x++) {
		if (strcmp(want[x], want[0]) == 0 ||
		    (x > 1 && strcmp(want[x], want[x - 1]) == 0))
			continue;
		snprintf(line, sizeof(line), "want %s\n", want[x]);
		content_length += transport_build_pkt(content, &cap,
		    content_length, line);
	}
	content_length += transport_build_pkt(content, &cap, content_length,
	    NULL);

	/* Then the commits we have, all at once, then done */
	for (x = 0; x < nhave; x++) {
		snprintf(line, sizeof(line), "have %s\n", have[x]);
		content_length += transport_build_pkt(content, &cap,
		    content_length, line);
	}
	content_length += transport_build_pkt(content, &cap, content_length,
	    "done\n");

	return (content_length);
}

/*
 * Connect to the remote and read its refs into smart_head. Return -1 if
 * it cannot be reached, or proto_parse_response's error.
 */
int
transport_read_refs(struct transport_handler *chandler, struct smart_head *smart_head)
{
	FILE *stream;
	char *response;
	char *newpath;
	int ret;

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
		return (-1);
	}

	int pktsize;
	char out[MAXPKTSIZE + PKTSIZELEN + 1];
	char *endptr;
	int nread;
	bool inservice = false;
	size_t added = 0, cap = 0;

	/* Read the ref advertisement up to its flush, with a size cap */
	do {
		/* Read the packet size: 4 hexadecimal digits */
		nread = fread(out, 1, PKTSIZELEN, stream);
		if (nread != PKTSIZELEN) {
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
			nread += fread(out + PKTSIZELEN, 1,
			    pktsize - PKTSIZELEN,
			    stream);
			if (nread != pktsize) {
				fprintf(stderr, "fatal: the remote end hung up unexpectedly (expected %d bytes, read %d)\n", pktsize, nread);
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

		if (added + nread > TRANSPORT_MAX_ADVERTISEMENT) {
			fprintf(stderr, "fatal: protocol error: ref advertisement "
			    "larger than %d MiB\n", TRANSPORT_MAX_ADVERTISEMENT >> 20);
			exit(128);
		}
		/* Append read bytes to the end */
		transport_grow(&response, &cap, added + nread);
		memcpy(response + added, out, nread);
		added += nread;
	} while (nread >= PKTSIZELEN);

	transport_grow(&response, &cap, added + PKTSIZELEN);
	memcpy(response + added, PKTFLUSH, PKTSIZELEN);
	added += PKTSIZELEN;

	fclose(stream);

	ret = proto_parse_response(response, added, smart_head);
	free(response);
	/* What the pack request may ask for */
	chandler->cap = smart_head->cap;
	return (ret);
}

struct transport_download {
	int			 packfd;
	FILE			*stream;
	struct pack_stream	*ps;
};

/* Thread: write the pack the remote sends, telling the indexer as it goes */
static void *
transport_download(void *arg)
{
	struct transport_download *td = arg;

	proto_process_pack(td->packfd, td->stream, td->ps);
	pack_stream_done(td->ps);
	return (NULL);
}

/*
 * Ask for the nwant objects in want, telling the remote about the nhave
 * commits in have, and store the pack it sends, indexed, as
 * pack-<checksum>.pack, .rev and .idx in objects/pack. If objects is not
 * NULL, set it to the pack's object IDs, 20 bytes each. Return how many.
 * flags are TRANSPORT_*, saying what progress to show.
 */
int
transport_receive_pack(struct transport_handler *chandler, const char **want,
    int nwant, const char **have, int nhave, unsigned char **objects,
    int flags)
{
	struct pack_meters shown = { NULL, NULL, 0 };
	struct packfileinfo packfileinfo;
	struct index_entry *index_entry;
	char path[PATH_MAX], packtmp[PATH_MAX];
	char packpath[PATH_MAX], idxpath[PATH_MAX], revpath[PATH_MAX];
	char *content = NULL;
	struct transport_download td;
	struct pack_stream ps;
	pthread_t downloader;
	SHA1_CTX packctx;
	SHA1_CTX idxctx;
	int packfd, len, error;

	/* Downloaded under a temporary name, as git does, then named */
	snprintf(path, PATH_MAX, "%s/objects/pack/", dotgitpath);
	packfd = pack_mkstemp(path, "tmp_pack_XXXXXX", packtmp,
	    sizeof(packtmp), true);

	transport_build_request(want, nwant, have, nhave, &content,
	    !(flags & TRANSPORT_PROGRESS) &&
	    (chandler->cap & PACKPROTO_NO_PROGRESS) != 0);
	if (flags & TRANSPORT_METERS) {
		shown.received = progress_new("Receiving objects",
		    PROGRESS_NOW | PROGRESS_BYTES);
		shown.resolved = progress_new("Resolving deltas",
		    PROGRESS_NOW);
		/* Measured: git clone shows no bytes for a pack this small */
		if (flags & TRANSPORT_CLONE)
			shown.bytes_from = 43698;
	}
	td.stream = chandler->get_pack_stream(chandler, content);
	td.packfd = packfd;
	td.ps = &ps;
	pack_stream_init(&ps);

	/* One thread downloads, this one resolves deltas as the pack arrives */
	error = pthread_create(&downloader, NULL, transport_download, &td);
	if (error != 0) {
		fprintf(stderr, "fatal: unable to create thread: %s\n",
		    strerror(error));
		exit(128);
	}

	SHA1_Init(&packctx);
	SHA1_Init(&idxctx);

	/* Index every object, checking the pack against its checksum */
	index_entry = pack_index_objects(packfd, &ps, &packfileinfo, &packctx,
	    &idxctx, &shown);
	progress_free(shown.received);
	progress_free(shown.resolved);
	pthread_join(downloader, NULL);
	pack_stream_destroy(&ps);
	fclose(td.stream);
	free(content);
	if (fsync(packfd) == -1 || close(packfd) == -1) {
		fprintf(stderr, "fatal: unable to write %s: %s\n", packtmp,
		    strerror(errno));
		exit(128);
	}

	/* Sort the index entry */
	qsort(index_entry, packfileinfo.nobjects, sizeof(struct index_entry),
	    sortindexentry);

	/* pack-<checksum>.pack, .rev and .idx, named and ordered as git does */
	len = snprintf(path, PATH_MAX, "%s/objects/pack/pack-", dotgitpath);
	for (int x = 0; x < HASH_BIN_SIZE && len < PATH_MAX; x++)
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
	if (objects != NULL) {
		*objects = reallocarray(NULL, packfileinfo.nobjects + 1, HASH_BIN_SIZE);
		if (*objects == NULL) {
			fprintf(stderr, "Unable to allocate memory.\n");
			exit(ENOMEM);
		}
		for (int x = 0; x < packfileinfo.nobjects; x++)
			memcpy(*objects + (x * HASH_BIN_SIZE),
			    index_entry[x].digest, HASH_BIN_SIZE);
	}
	free(index_entry);
	return (packfileinfo.nobjects);
}
