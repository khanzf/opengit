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

#include <sys/queue.h>
#include <ctype.h>
#include <limits.h>
#include <stdbool.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <errno.h>
#include <unistd.h>
#include "common.h"
#include "protocol.h"

/* The most pack data accepted from a server: ogit indexes up to 2 GiB */
#ifndef PACK_DOWNLOAD_LIMIT
#define PACK_DOWNLOAD_LIMIT	INT_MAX
#endif


/* Writes a server message, masking control characters as git does */
static void
proto_print_remote(FILE *fp, const unsigned char *s, size_t len)
{
	for (size_t i = 0; i < len; i++) {
		unsigned char c = s[i];

		if (c == 0x1b && i + 1 < len && s[i + 1] == '[') {
			size_t j = i + 2;

			while (j < len && (isdigit(s[j]) || s[j] == ';'))
				j++;
			if (j < len && s[j] == 'm') {
				fwrite(s + i, 1, j - i + 1, fp);
				i = j;
				continue;
			}
		}
		if ((c < 0x20 && c != '\n' && c != '\t' && c != '\r') || c == 0x7f) {
			fputc('^', fp);
			fputc(c ^ 0x40, fp);
		} else
			fputc(c, fp);
	}
}

size_t
proto_process_pack(int packfd, FILE *stream)
{
	char lenbuf[PKTSIZELEN + 1];
	char *endptr;
	long pktsize;
	size_t sz;
	ssize_t w;
	/* MAXPKTSIZE bytes of data, plus room to NUL-terminate a message */
	unsigned char buf[MAXPKTSIZE + 1];
	size_t packsize = 0;

	while(1) {
		/* Every packet starts with its length as 4 hexadecimal digits */
		if (fread(lenbuf, 1, PKTSIZELEN, stream) != PKTSIZELEN) {
			fprintf(stderr, "fatal: the remote end hung up unexpectedly\n");
			exit(128);
		}
		lenbuf[PKTSIZELEN] = '\0';
		pktsize = strtol(lenbuf, &endptr, 16);
		if (*endptr != '\0') {
			fprintf(stderr, "fatal: protocol error: bad line length "
			    "character: %.4s\n", lenbuf);
			exit(128);
		}
		if (pktsize == 0) {
#ifdef NDEBUG
			fprintf(stderr, "debug: end of pack stream\n");
#endif
			break;
		}
		if (pktsize <= PKTSIZELEN || pktsize > MAXPKTSIZE + PKTSIZELEN) {
			fprintf(stderr, "fatal: protocol error: bad line length %ld\n",
			    pktsize);
			exit(128);
		}

#ifdef NDEBUG
		fprintf(stderr, "debug: packet size: %ld\n", pktsize);
#endif
		sz = fread(buf, 1, pktsize-PKTSIZELEN, stream);
		if (sz != (size_t)(pktsize - PKTSIZELEN)) {
			fprintf(stderr, "fatal: the remote end hung up unexpectedly\n");
			exit(128);
		}

		if (sz >= 4 && memcmp(buf, "NAK\n", 4)==0) {
#ifdef NDEBUG
			fprintf(stderr, "debug: received NAK packet\n");
#endif
			continue;
		}

		/* side-band-64k: the first byte says which band the data is on */
		switch (buf[0]) {
		case 0x01:	/* Pack data */
			/* Stop a server from filling the disk */
			packsize += sz - 1;
			if (packsize > PACK_DOWNLOAD_LIMIT) {
				fprintf(stderr, "fatal: ogit does not support packs "
				    "larger than 2 GiB yet\n");
				exit(128);
			}
			w = write(packfd, buf+1, sz-1);
			if (w != (ssize_t)(sz-1)) {
				fprintf(stderr, "fatal: unable to write pack file: %s\n",
				    strerror(errno));
				exit(128);
			}
			break;
		case 0x02:	/* Progress messages */
			fprintf(stderr, "remote: ");
			proto_print_remote(stderr, buf + 1, sz - 1);
			if (buf[sz-1] != '\n' && buf[sz-1] != '\r')
				fprintf(stderr, "\n");
			break;
		case 0x03:	/* Fatal error from the remote */
			fprintf(stderr, "fatal: remote error: ");
			proto_print_remote(stderr, buf + 1, sz - 1);
			if (buf[sz-1] != '\n')
				fprintf(stderr, "\n");
			exit(128);
		default:
			fprintf(stderr, "fatal: protocol error: bad band #%d\n",
			    buf[0]);
			exit(128);
		}
	}

	return (0);
}

static int
push_ref(struct smart_head *smart_head, const char *refspec)   
{
	char *ref, *sep;
	struct symref *symref;
	int ret;
										       
	ref = strdup(refspec);
	if (ref == NULL)
		return (ENOMEM);

	symref = malloc(sizeof(*symref));
	if (symref == NULL) {
		ret = ENOMEM;			       
		goto out;
	}							 
							       
	sep = strchr(ref, ':');
	if (sep == NULL) {
		ret = EINVAL;
		goto out;
	}

	*sep++ = '\0';
	symref->symbol = strdup(ref);
	symref->path = strdup(sep);
	STAILQ_INSERT_HEAD(&smart_head->symrefs, symref, link);

	ret = 0;
out:
	if (ret != 0)
		free(symref);
	free(ref);
	return (ret);
}

/*
 * Reads the pkt-line at *pos in buf, which holds len bytes. Returns 1 with
 * the line's data in *data and *dlen, 0 for a flush packet, and exits on
 * anything malformed: every length comes from the server.
 */
static int
proto_next_pkt(const char *buf, size_t len, size_t *pos, const char **data,
    size_t *dlen)
{
	size_t n = 0;
	int i;

	if (len - *pos < PKTSIZELEN)
		goto bad;
	for (i = 0; i < PKTSIZELEN; i++) {
		char c = buf[*pos + i];

		n <<= 4;
		if (c >= '0' && c <= '9')
			n |= c - '0';
		else if (c >= 'a' && c <= 'f')
			n |= c - 'a' + 10;
		else if (c >= 'A' && c <= 'F')
			n |= c - 'A' + 10;
		else
			goto bad;
	}
	if (n == 0) {
		*pos += PKTSIZELEN;
		return (0);
	}
	if (n < PKTSIZELEN || n > MAXPKTSIZE + PKTSIZELEN || n > len - *pos)
		goto bad;
	*data = buf + *pos + PKTSIZELEN;
	*dlen = n - PKTSIZELEN;
	*pos += n;
	return (1);
bad:
	fprintf(stderr, "fatal: protocol error: bad ref advertisement\n");
	exit(128);
}

static void
proto_parse_caps(char *caps, struct smart_head *smart_head)
{
	char *token, *string = caps;

	while((token = strsep(&string, " ")) != NULL) {
		if (!strcmp(token, "multi_ack"))
			smart_head->cap |= PACKPROTO_MULTI_ACK;
		else if (!strcmp(token, "multi_ack_detailed"))
			smart_head->cap |= PACKPROTO_MULTI_ACK_DETAILED;
		else if (!strcmp(token, "no-done"))
			smart_head->cap |= PACKPROTO_MULTI_NO_DONE;
		else if (!strcmp(token, "thin-pack"))
			smart_head->cap |= PACKPROTO_THIN_PACK;
		else if (!strcmp(token, "side-band"))
			smart_head->cap |= PACKPROTO_SIDE_BAND;
		else if (!strcmp(token, "side-band-64k"))
			smart_head->cap |= PACKPROTO_SIDE_BAND_64K;
		else if (!strcmp(token, "ofs-delta"))
			smart_head->cap |= PACKPROTO_OFS_DELTA;
		else if (!strncmp(token, "agent=", 6))
			smart_head->cap |= PACKPROTO_AGENT;
		else if (!strcmp(token, "shallow"))
			smart_head->cap |= PACKPROTO_SHALLOW;
		else if (!strcmp(token, "deepen-since"))
			smart_head->cap |= PACKPROTO_DEEPEN_SINCE;
		else if (!strcmp(token, "deepen-not"))
			smart_head->cap |= PACKPROTO_DEEPEN_NOT;
		else if (!strcmp(token, "deepen-relative"))
			smart_head->cap |= PACKPROTO_DEEPEN_RELATIVE;
		else if (!strcmp(token, "no-progress"))
			smart_head->cap |= PACKPROTO_NO_PROGRESS;
		else if (!strcmp(token, "include-tag"))
			smart_head->cap |= PACKPROTO_INCLUDE_TAG;
		else if (!strcmp(token, "report-status"))
			smart_head->cap |= PACKPROTO_REPORT_STATUS;
		else if (!strcmp(token, "delete-refs"))
			smart_head->cap |= PACKPROTO_DELETE_REFS;
		else if (!strcmp(token, "quiet"))
			smart_head->cap |= PACKPROTO_QUIET;
		else if (!strcmp(token, "atomic"))
			smart_head->cap |= PACKPROTO_ATOMIC;
		else if (!strcmp(token, "push-options"))
			smart_head->cap |= PACKPROTO_PUSH_OPTIONS;
		else if (!strcmp(token, "allow-tip-sha1-in-want"))
			smart_head->cap |= PACKPROTO_ALLOW_TIP_SHA1_IN_WANT;
		else if (!strcmp(token, "allow-reachable-sha1-in-want"))
			smart_head->cap |= PACKPROTO_ALLOW_REACHABLE_SHA1_IN_WANT;
		else if (!strcmp(token, "push-cert") ||
		    !strncmp(token, "push-cert=", 10))
			smart_head->cap |= PACKPROTO_PUSH_CERT;
		else if (!strcmp(token, "filter"))
			smart_head->cap |= PACKPROTO_FILTER;
		else if (!strncmp(token, "symref=HEAD:", 12)) {
			/* HEAD's target becomes a path, so it must be valid */
			const char *target = token + 12;

			if (strncmp(target, "refs/heads/", 11) == 0 &&
			    common_ref_name_valid(target))
				push_ref(smart_head, token + 7);
		}
	}
}

/* Parses the ref advertisement: len bytes of pkt-lines ending in a flush */
int
proto_parse_response(const char *response, size_t len,
    struct smart_head *smart_head)
{
	/* One packet's data, NUL-terminated for the string functions */
	char line[MAXPKTSIZE + 1];
	const char *data;
	size_t pos = 0, dlen;
	struct ref *newrefs;
	char *name, *nul;
	int count = 0, invalid = 0;
	bool first = true;

	if (proto_next_pkt(response, len, &pos, &data, &dlen) == 0)
		return (EINVAL);
	if (dlen >= 10 && memcmp(data, "# service=", 10) == 0) {
		/* Smart HTTP: the service line, then a flush */
		if (proto_next_pkt(response, len, &pos, &data, &dlen) != 0)
			return (EINVAL);
		if (proto_next_pkt(response, len, &pos, &data, &dlen) == 0)
			return (EINVAL);
	}

	do {
		memcpy(line, data, dlen);
		line[dlen] = '\0';
		if (dlen > 0 && line[dlen - 1] == '\n')
			line[--dlen] = '\0';

		if (strncmp(line, "ERR ", 4) == 0) {
			/* Not printed as is: it could hold terminal escapes */
			fprintf(stderr, "fatal: remote error: ");
			for (char *c = line + 4; *c != '\0'; c++)
				fputc(isprint((unsigned char)*c) ? *c : '?', stderr);
			fputc('\n', stderr);
			exit(128);
		}

		/* The first line carries the capabilities after a NUL */
		if (first) {
			nul = memchr(line, '\0', dlen);
			if (nul != NULL)
				proto_parse_caps(nul + 1, smart_head);
		}

		/* "<40 hex digits> <name>" */
		if (strlen(line) < HASH_SIZE + 2 || line[HASH_SIZE] != ' ') {
			fprintf(stderr, "fatal: protocol error: expected sha/ref\n");
			exit(128);
		}
		line[HASH_SIZE] = '\0';
		name = line + HASH_SIZE + 1;
		if (!common_sha_hex_valid(line)) {
			fprintf(stderr, "fatal: protocol error: expected sha/ref\n");
			exit(128);
		}

		if (first) {
			strlcpy(smart_head->sha, line, HASH_SIZE+1);
			first = false;
			/* HEAD, or "capabilities^{}" in an empty repository */
			if (strcmp(name, "HEAD") == 0 ||
			    strcmp(name, "capabilities^{}") == 0)
				continue;
		}

		/* Peeled tags ("refs/tags/v1^{}") are not cloned */
		dlen = strlen(name);
		if (dlen > 3 && strcmp(name + dlen - 3, "^{}") == 0)
			continue;
		if (!common_ref_name_valid(name)) {
			invalid++;
			continue;
		}

		newrefs = realloc(smart_head->refs, sizeof(struct ref) * (count+1));
		if (newrefs == NULL) {
			smart_head->refcount = count;
			return (ENOMEM);
		}
		smart_head->refs = newrefs;
		strlcpy(smart_head->refs[count].sha, line, HASH_SIZE+1);
		smart_head->refs[count].path = strdup(name);
		if (smart_head->refs[count].path == NULL) {
			smart_head->refcount = count;
			return (ENOMEM);
		}
		count++;
	} while (proto_next_pkt(response, len, &pos, &data, &dlen) == 1);

	if (invalid > 0)
		fprintf(stderr, "warning: ignoring %d refs with invalid names\n",
		    invalid);
	smart_head->refcount = count;
	return (0);
}
