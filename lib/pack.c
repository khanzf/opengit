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


#include <netinet/in.h>
#include <sys/endian.h>
#include <sys/queue.h>
#include <sys/stat.h>
#include <sys/tree.h>
#include <sys/mman.h>
#include <dirent.h>
#include <pthread.h>
#include <string.h>
#include <errno.h>
#include <stdbool.h>
#include <stdlib.h>
#include <stdio.h>
#include <limits.h>
#include <fcntl.h>
#include <unistd.h>
#include <zlib.h>
#include "buffering.h"
#include "zlib-handler.h"
#include "pack.h"
#include "common.h"
#include "ini.h"

/* Which pack an object came from, for the caches */
struct dcache_pack {
	dev_t		 dev;
	ino_t		 ino;
	off_t		 size;
	struct timespec	 mtime;
};

/*
 * A pack mapped into memory. Every read is from here, by offset, after
 * pack_map_need() says the bytes are there.
 */
struct pack_map {
	const unsigned char	*data;
	size_t			 size;		/* Bytes mapped */
	struct dcache_pack	 id;
	struct pack_stream	*stream;	/* Set while it downloads */
};

/* Address space for a pack that is still downloading: its largest size */
#define PACK_STREAM_RESERVE	(1UL << 40)

static int	pack_parse_header(const struct pack_map *pm,
		    struct packfileinfo *packfileinfo, SHA1_CTX *packctx);
static void	pack_object_header(const struct pack_map *pm,
		    unsigned long offset, struct objectinfo *objectinfo,
		    SHA1_CTX *packctx, pack_ref_lookup *lookup, void *larg);
static _Noreturn void pack_corrupt(const char *what);
static off_t	pack_find_sha_offset(unsigned char *sha, unsigned char *idxmap,
		    size_t idxsize);
static unsigned char	*pack_get_index_bytes_cb(unsigned char *buf, int size,
		    int deflated_bytes, void *arg);

/* Map the pack open on fd, read-only, or die */
static void
pack_map_open(int fd, const char *name, struct pack_map *pm)
{
	struct stat sb;
	void *data;

	if (fstat(fd, &sb) != 0) {
		fprintf(stderr, "fatal: cannot stat %s: %s\n", name,
		    common_strerror(errno));
		common_exit(128);
	}
	pm->id.dev = sb.st_dev;
	pm->id.ino = sb.st_ino;
	pm->id.size = sb.st_size;
	pm->id.mtime = sb.st_mtim;
	pm->size = sb.st_size;
	pm->data = NULL;
	pm->stream = NULL;
	/* An empty file cannot be mapped, and holds no pack anyway */
	if (pm->size == 0)
		return;
	data = mmap(NULL, pm->size, PROT_READ, MAP_SHARED, fd, 0);
	if (data == MAP_FAILED) {
		fprintf(stderr, "fatal: unable to map %s: %s\n", name,
		    common_strerror(errno));
		common_exit(128);
	}
	pm->data = data;
}

static void
pack_map_close(struct pack_map *pm)
{
	if (pm->data != NULL)
		munmap((void *)pm->data, pm->size);
	pm->data = NULL;
	pm->size = 0;
}

/*
 * Map the pack that another thread writes to fd, reporting to ps. The
 * mapping is larger than the file will be: only what is written is read.
 * Returns false if the address space is not there.
 */
static bool
pack_map_open_stream(int fd, struct pack_stream *ps, struct pack_map *pm)
{
	struct stat sb;
	void *data;

	if (fstat(fd, &sb) != 0)
		return (false);
	pm->id.dev = sb.st_dev;
	pm->id.ino = sb.st_ino;
	pm->id.size = sb.st_size;
	pm->id.mtime = sb.st_mtim;
	for (pm->size = PACK_STREAM_RESERVE; pm->size >= (1UL << 30);
	    pm->size >>= 1) {
		data = mmap(NULL, pm->size, PROT_READ, MAP_SHARED, fd, 0);
		if (data != MAP_FAILED) {
			pm->data = data;
			pm->stream = ps;
			return (true);
		}
	}
	return (false);
}

/* Wait for the writer to finish, and return the file's size */
static size_t
pack_stream_wait(struct pack_stream *ps)
{
	size_t written;

	pthread_mutex_lock(&ps->lock);
	while (!ps->done)
		pthread_cond_wait(&ps->cond, &ps->lock);
	written = ps->written;
	pthread_mutex_unlock(&ps->lock);
	return (written);
}

/*
 * Wait until the first end bytes of the pack can be read. Returns false
 * if they never will be: the pack is shorter.
 */
static bool
pack_map_need(const struct pack_map *pm, size_t end)
{
	struct pack_stream *ps = pm->stream;
	size_t written;

	/* An empty file has no mapping */
	if (pm->data == NULL)
		return (false);
	if (ps == NULL)
		return (end <= pm->size);
	if (end <= ps->seen)
		return (true);

	pthread_mutex_lock(&ps->lock);
	while (ps->written < end && !ps->done)
		pthread_cond_wait(&ps->cond, &ps->lock);
	written = ps->written;
	pthread_mutex_unlock(&ps->lock);

	/* Past the mapping, the pack cannot be read */
	if (end > pm->size && written >= end) {
		fprintf(stderr, "fatal: pack larger than %zu bytes, which ogit "
		    "does not support\n", pm->size);
		common_exit(128);
	}
	ps->seen = written < pm->size ? written : pm->size;
	return (end <= ps->seen);
}

/* Bytes of the pack that can be read now */
static size_t
pack_map_avail(const struct pack_map *pm)
{
	return (pm->stream != NULL ? pm->stream->seen : pm->size);
}

struct pack_more_arg {
	const struct pack_map	*pm;
	unsigned long		 offset;
};

/* zlib_more for pack_inflate_at: waits for more of the pack */
static size_t
pack_inflate_more(size_t have, void *arg)
{
	struct pack_more_arg *more = arg;

	(void)pack_map_need(more->pm, more->offset + have + 1);
	return (pack_map_avail(more->pm) - more->offset);
}

/* Inflate the zlib stream at offset, exactly expected bytes, or die */
static unsigned long
pack_inflate_at(const struct pack_map *pm, unsigned long offset,
    deflated_handler deflated_handler, void *darg,
    inflated_handler inflated_handler, void *iarg, unsigned long expected)
{
	struct pack_more_arg more = { pm, offset };

	if (!pack_map_need(pm, offset + 1))
		pack_corrupt("bad object offset");
	return (zlib_inflate_buf(pm->data + offset,
	    pack_map_avail(pm) - offset, pack_inflate_more, &more,
	    deflated_handler, darg, inflated_handler, iarg, expected));
}

/*
 * Inflate the zlib stream at offset, exactly expected bytes, into obj's
 * new buffer, a NUL after it, or die
 */
static void
pack_inflate_alloc(const struct pack_map *pm, unsigned long offset,
    deflated_handler deflated_handler, void *darg,
    struct decompressed_object *obj, unsigned long expected)
{
	struct pack_more_arg more = { pm, offset };
	unsigned long used;

	if (!pack_map_need(pm, offset + 1))
		pack_corrupt("bad object offset");
	obj->data = zlib_inflate_alloc(pm->data + offset,
	    pack_map_avail(pm) - offset, pack_inflate_more, &more,
	    deflated_handler, darg, expected, &used);
	obj->size = expected;
	obj->deflated_size = used;
}

void
pack_stream_init(struct pack_stream *ps)
{
	pthread_mutex_init(&ps->lock, NULL);
	pthread_cond_init(&ps->cond, NULL);
	ps->written = 0;
	ps->done = false;
	ps->seen = 0;
}

/* The writer added nbytes bytes to the file */
void
pack_stream_wrote(struct pack_stream *ps, size_t nbytes)
{
	pthread_mutex_lock(&ps->lock);
	ps->written += nbytes;
	pthread_cond_broadcast(&ps->cond);
	pthread_mutex_unlock(&ps->lock);
}

/* The writer will add nothing more */
void
pack_stream_done(struct pack_stream *ps)
{
	pthread_mutex_lock(&ps->lock);
	ps->done = true;
	pthread_cond_broadcast(&ps->cond);
	pthread_mutex_unlock(&ps->lock);
}

void
pack_stream_destroy(struct pack_stream *ps)
{
	pthread_cond_destroy(&ps->cond);
	pthread_mutex_destroy(&ps->lock);
}

/* Inflate a non-delta object's data, as pack_object_header found it */
void
pack_inflate_object(struct objectinfo *objectinfo,
    inflated_handler inflated_handler, void *arg)
{
	pack_inflate_at(objectinfo->pack, objectinfo->offset + objectinfo->used,
	    NULL, NULL, inflated_handler, arg, objectinfo->psize);
}

/* Set by a short sha_write(), checked by pack_write_index_files() */
static int pack_write_errno;

/* The .idx or .rev being written, gathered into large writes */
static struct {
	int		 fd;
	size_t		 len;
	unsigned char	 buf[64 * 1024];
} pack_wbuf = { -1, 0, { 0 } };

/* Write all of buf, noting a failure for pack_finish_tmp() to report */
static void
pack_write_all(int fd, const void *buf, size_t nbytes)
{
	size_t done = 0;
	ssize_t nwritten;

	while (done < nbytes) {
		nwritten = write(fd, (const char *)buf + done, nbytes - done);
		if (nwritten <= 0) {
			if (pack_write_errno == 0)
				pack_write_errno = (nwritten == -1) ? errno :
				    EIO;
			return;
		}
		done += nwritten;
	}
}

/* Write out what sha_write() gathered */
static void
pack_write_flush(void)
{
	if (pack_wbuf.len > 0)
		pack_write_all(pack_wbuf.fd, pack_wbuf.buf, pack_wbuf.len);
	pack_wbuf.len = 0;
}

/* Write buf to fd through pack_wbuf, adding it to the SHA context */
static void
sha_write(int fd, const void *buf, size_t nbytes, SHA1_CTX *idxctx)
{
	SHA1_Update(idxctx, buf, nbytes);
	if (fd != pack_wbuf.fd) {
		pack_write_flush();
		pack_wbuf.fd = fd;
	}
	if (pack_wbuf.len + nbytes > sizeof(pack_wbuf.buf))
		pack_write_flush();
	/* A large table goes straight out */
	if (nbytes >= sizeof(pack_wbuf.buf)) {
		pack_write_all(fd, buf, nbytes);
		return;
	}
	memcpy(pack_wbuf.buf + pack_wbuf.len, buf, nbytes);
	pack_wbuf.len += nbytes;
}

void
write_pack_cb(struct objectinfo *objectinfo, void *pargs)
{
	struct writer_args *writer_args = pargs;
	if (!pack_is_delta(objectinfo->ptype))
		pack_inflate_object(objectinfo, write_cb, writer_args);
	else {
		pack_delta_content(objectinfo, NULL);
		write(writer_args->fd, objectinfo->data, objectinfo->isize);

		free(objectinfo->data);
		free(objectinfo->deltas);
	}
}

void
get_type_pack_cb(struct objectinfo *objectinfo, void *pargs)
{
	uint8_t *type = pargs;
	*type = objectinfo->ftype;
}


int
sortindexentry(const void *first, const void *second)
{
	struct index_entry *left = (struct index_entry *)first;
	struct index_entry *right = (struct index_entry *)second;
	return (memcmp(left->digest, right->digest, HASH_BIN_SIZE));
}

static unsigned long
readvint(unsigned char **datap, unsigned char *top)
{
	unsigned char *data = *datap;
	unsigned long opcode, size = 0;
	int shift = 0;

	while (data < top && shift < 64) {
		opcode = *data++;
		size |= (opcode & 0x7f) << shift;
		shift += 7;
		if (!(opcode & BIT(7)))
			break;
	}
	*datap = data;
	return (size);
}

static void
pack_applypatch_corrupt(const char *what)
{
	fprintf(stderr, "fatal: corrupt delta in pack file: %s\n", what);
	common_exit(128);
}

/* Applies a delta to base into objectinfo->data, bounds checking it all */
static void
applypatch(struct decompressed_object *base, struct decompressed_object *delta, struct objectinfo *objectinfo)
{
	unsigned long size;
	unsigned char *data, *top;
	unsigned char *out, *outend, opcode;
	unsigned long cp_off, cp_size;
	int bit;

	data = delta->data;
	top = delta->data + delta->size;

	size = readvint(&data, top);
	if (size != base->size)
		pack_applypatch_corrupt("base size does not match");

	size = readvint(&data, top);
	/* The result is allocated whole: a delta may declare any size */
	if (size > OGIT_MAX_OBJECT_SIZE)
		pack_applypatch_corrupt("result larger than 1 GiB");

	/* A NUL after it, so a reader may take it as a string */
	objectinfo->data = malloc(size + 1);
	if (objectinfo->data == NULL) {
		fprintf(stderr, "Unable to allocate memory\n");
		common_exit(ENOMEM);
	}
	objectinfo->data[size] = '\0';
	objectinfo->isize = size;
	out = objectinfo->data;
	outend = out + size;

	while (data < top) {
		opcode = *data++;
		if (opcode & BIT(7)) {
			cp_off = 0;
			cp_size = 0;

			/* Offset in base: bits 0-3 select which bytes follow */
			for (bit = 0; bit < 4; bit++) {
				if (opcode & BIT(bit)) {
					if (data >= top)
						pack_applypatch_corrupt(
						    "truncated copy");
					cp_off |= (unsigned long)*data++ << (bit * 8);
				}
			}

			/* Length to copy: bits 4-6 */
			for (bit = 0; bit < 3; bit++) {
				if (opcode & BIT(bit + 4)) {
					if (data >= top)
						pack_applypatch_corrupt(
						    "truncated copy");
					cp_size |= (unsigned long)*data++ << (bit * 8);
				}
			}

			if (cp_size == 0)
				cp_size = 0x10000;

			if (cp_off > base->size || cp_size > base->size - cp_off)
				pack_applypatch_corrupt(
				    "copy outside the base object");
			if (cp_size > (unsigned long)(outend - out))
				pack_applypatch_corrupt(
				    "copy past the end of the result");
			memcpy(out, (char *) base->data + cp_off, cp_size);
			out += cp_size;
		} else if (opcode) {
			if (opcode > (unsigned long)(top - data))
				pack_applypatch_corrupt("truncated insert");
			if (opcode > (unsigned long)(outend - out))
				pack_applypatch_corrupt(
				    "insert past the end of the result");
			memcpy(out, data, opcode);
			out += opcode;
			data += opcode;
		} else
			pack_applypatch_corrupt("unexpected opcode 0x00");
	}

	if (out != outend)
		pack_applypatch_corrupt("result size does not match");
}

/*
 * index-pack's objects whose SHA is known, by SHA, for REF_DELTA bases.
 * A tree, not a hash table: a pack's SHAs can be made to collide in one.
 */
struct pack_known {
	RB_ENTRY(pack_known)	 entry;
	unsigned char		 sha[HASH_BIN_SIZE];	/* Its index_entry's digest */
	off_t			 offset;
};

static int
pack_known_cmp(const struct pack_known *left, const struct pack_known *right)
{
	return (memcmp(left->sha, right->sha, HASH_BIN_SIZE));
}

RB_HEAD(pack_known_tree, pack_known);
RB_GENERATE_STATIC(pack_known_tree, pack_known, entry, pack_known_cmp)

/* A delta whose REF_DELTA base was not known when it was read */
struct pack_deferred {
	int		 x;		/* Its index_entry */
	unsigned char	 want[HASH_BIN_SIZE];	/* The base SHA it waits for */
	bool		 done;
};

/* Tree nodes are allocated this many at a time, and never move */
#define PACK_KNOWN_CHUNK	4096

struct pack_resolver {
	/* Grown as objects arrive, up to the count in the pack's header */
	struct index_entry	*entries;
	int			 capentries;
	int			 nobjects;
	int			 cur;	/* Entries before it are known */
	/* One node per object, from the first REF_DELTA lookup on */
	bool			 built;
	struct pack_known	**chunks;
	int			 nchunks;
	struct pack_known_tree	 tree;
	struct pack_deferred	*deferred;
	int			 ndeferred;
	int			 capdeferred;
};

/* Records object x's SHA and offset, so REF_DELTAs can find it as a base */
static void
pack_known_add(struct pack_resolver *resolver, int obj)
{
	struct pack_known **grown, *known;
	int chunk = obj / PACK_KNOWN_CHUNK;

	if (!resolver->built)
		return;
	if (chunk >= resolver->nchunks) {
		grown = reallocarray(resolver->chunks, chunk + 1,
		    sizeof(*resolver->chunks));
		if (grown == NULL)
			goto nomem;
		memset(grown + resolver->nchunks, 0,
		    (chunk + 1 - resolver->nchunks) * sizeof(*grown));
		resolver->chunks = grown;
		resolver->nchunks = chunk + 1;
	}
	if (resolver->chunks[chunk] == NULL &&
	    (resolver->chunks[chunk] = calloc(PACK_KNOWN_CHUNK, sizeof(**resolver->chunks))) == NULL)
		goto nomem;
	known = &resolver->chunks[chunk][obj % PACK_KNOWN_CHUNK];
	memcpy(known->sha, resolver->entries[obj].digest, HASH_BIN_SIZE);
	known->offset = resolver->entries[obj].offset;
	/* A duplicate object keeps the first copy, which is as good */
	(void)RB_INSERT(pack_known_tree, &resolver->tree, known);
	return;
nomem:
	fprintf(stderr, "Unable to allocate memory\n");
	common_exit(ENOMEM);
}

/* Make room for entry obj, zeroed, without going past the header's count */
static void
pack_entries_grow(struct pack_resolver *resolver, int obj)
{
	struct index_entry *grown;
	int cap;

	if (obj < resolver->capentries)
		return;
	cap = resolver->capentries < 1024 ? 1024 : resolver->capentries;
	cap = cap > resolver->nobjects / 2 ? resolver->nobjects : cap * 2;
	if (cap <= obj)
		cap = obj + 1;
	grown = reallocarray(resolver->entries, cap,
	    sizeof(*resolver->entries));
	if (grown == NULL) {
		fprintf(stderr, "Unable to allocate memory\n");
		common_exit(ENOMEM);
	}
	memset(grown + resolver->capentries, 0,
	    (cap - resolver->capentries) * sizeof(*grown));
	resolver->entries = grown;
	resolver->capentries = cap;
}

static void
pack_known_free(struct pack_resolver *resolver)
{
	for (int c = 0; c < resolver->nchunks; c++)
		free(resolver->chunks[c]);
	free(resolver->chunks);
	resolver->chunks = NULL;
	resolver->nchunks = 0;
}

/* pack_ref_lookup for index-pack: the objects whose SHA is known so far */
static off_t
pack_known_lookup(const unsigned char *sha, void *arg)
{
	struct pack_resolver *resolver = arg;
	struct pack_known key, *known;

	/* Packs without REF_DELTAs, the usual case, never build the tree */
	if (!resolver->built) {
		resolver->built = true;
		RB_INIT(&resolver->tree);
		for (int i = 0; i < resolver->cur; i++)
			pack_known_add(resolver, i);
	}
	memcpy(key.sha, sha, HASH_BIN_SIZE);
	known = RB_FIND(pack_known_tree, &resolver->tree, &key);
	return (known != NULL ? known->offset : -1);
}

static void
pack_defer(struct pack_resolver *resolver, int obj, const unsigned char *want)
{
	struct pack_deferred *grown;

	if (resolver->ndeferred == resolver->capdeferred) {
		resolver->capdeferred = resolver->capdeferred ?
		    resolver->capdeferred * 2 : 64;
		grown = reallocarray(resolver->deferred, resolver->capdeferred,
		    sizeof(*resolver->deferred));
		if (grown == NULL) {
			fprintf(stderr, "Unable to allocate memory\n");
			common_exit(ENOMEM);
		}
		resolver->deferred = grown;
	}
	resolver->deferred[resolver->ndeferred].x = obj;
	memcpy(resolver->deferred[resolver->ndeferred].want, want,
	    HASH_BIN_SIZE);
	resolver->deferred[resolver->ndeferred].done = false;
	resolver->ndeferred++;
}

static int
pack_deferred_cmp(const void *first, const void *second)
{
	return (memcmp(((const struct pack_deferred *)first)->want,
	    ((const struct pack_deferred *)second)->want, HASH_BIN_SIZE));
}

/* The first deferred delta that waits for sha, or -1 (sorted by want) */
static int
pack_deferred_find(const struct pack_resolver *resolver,
    const unsigned char *sha)
{
	int lo = 0, hi = resolver->ndeferred, mid;

	while (lo < hi) {
		mid = lo + ((hi - lo) / 2);
		if (memcmp(resolver->deferred[mid].want, sha,
		    HASH_BIN_SIZE) < 0)
			lo = mid + 1;
		else
			hi = mid;
	}
	if (lo < resolver->ndeferred && memcmp(resolver->deferred[lo].want, sha, HASH_BIN_SIZE) == 0)
		return (lo);
	return (-1);
}

/* The SHA of a built delta: its "type size\0" header, then its data */
static void
pack_delta_digest(struct objectinfo *objectinfo, unsigned char *digest)
{
	SHA1_CTX ctx;
	char hdr[32];
	int hdrlen;

	hdrlen = snprintf(hdr, sizeof(hdr), "%s %lu",
	    common_object_type_name(objectinfo->ftype), objectinfo->isize) + 1;
	SHA1_Init(&ctx);
	SHA1_Update(&ctx, hdr, hdrlen);
	SHA1_Update(&ctx, objectinfo->data, objectinfo->isize);
	SHA1_Final(digest, &ctx);

	/* Both are allocated in pack_delta_content */
	free(objectinfo->data);
	free(objectinfo->deltas);
}

static unsigned char *
pack_count_cb(unsigned char *buf, int size, int deflated_bytes, void *arg)
{
	*(unsigned long *)arg += deflated_bytes;
	return (buf);
}

/* Read past a delta's data for the pack's SHA and crc, return its end */
static off_t
pack_skip_delta(const struct pack_map *pm, struct objectinfo *objectinfo,
    SHA1_CTX *packctx)
{
	struct two_darg two_darg;
	unsigned long consumed = 0;
	off_t start;

	start = objectinfo->offset + objectinfo->used + objectinfo->ofshdrsize;
	two_darg.crc = &objectinfo->crc;
	two_darg.sha = packctx;
	pack_inflate_at(pm, start, zlib_update_crc_sha, &two_darg,
	    pack_count_cb, &consumed, objectinfo->psize);
	return (start + consumed);
}

/*
 * Builds the deltas whose base came later in the pack. Each object that
 * becomes known releases the deltas that wait for it, as in git. Each one
 * built adds to nresolved, shown on the meter resolved.
 */
static void
pack_resolve_deferred(const struct pack_map *pm, struct pack_resolver *resolver,
    struct progress *resolved, uintmax_t *nresolved)
{
	struct objectinfo objectinfo;
	struct pack_deferred *deferred = resolver->deferred;
	unsigned char *digest;
	int *queue, head = 0, tail = 0, i, g, next, obj, unresolved = 0;

	qsort(deferred, resolver->ndeferred, sizeof(*deferred),
	    pack_deferred_cmp);
	/* Each group is queued once for a known base, once per new object */
	queue = reallocarray(NULL, resolver->ndeferred, 2 * sizeof(*queue));
	if (queue == NULL) {
		fprintf(stderr, "Unable to allocate memory\n");
		common_exit(ENOMEM);
	}

	for (i = 0; i < resolver->ndeferred; i++)
		if ((i == 0 || memcmp(deferred[i].want, deferred[i - 1].want, HASH_BIN_SIZE) != 0) &&
		    pack_known_lookup(deferred[i].want, resolver) != -1)
			queue[tail++] = i;

	while (head < tail) {
		g = queue[head++];
		for (i = g; i < resolver->ndeferred &&
		    memcmp(deferred[i].want, deferred[g].want,
		    HASH_BIN_SIZE) == 0; i++) {
			if (deferred[i].done)
				continue;
			deferred[i].done = true;
			obj = deferred[i].x;
			bzero(&objectinfo, sizeof(objectinfo));
			pack_object_header(pm, resolver->entries[obj].offset,
			    &objectinfo, NULL, pack_known_lookup, resolver);
			/* Its base is known, so is everything behind that */
			if (objectinfo.missing_base)
				pack_corrupt("delta base not resolved");
			pack_delta_content(&objectinfo, NULL);
			digest = resolver->entries[obj].digest;
			pack_delta_digest(&objectinfo, digest);
			pack_known_add(resolver, obj);
			progress_update(resolved, ++*nresolved);
			if ((next = pack_deferred_find(resolver, digest)) != -1)
				queue[tail++] = next;
		}
	}

	free(queue);

	/* A base that is not in the pack: a thin pack, or a corrupt one */
	for (i = 0; i < resolver->ndeferred; i++)
		if (!deferred[i].done)
			unresolved++;
	if (unresolved > 0) {
		fprintf(stderr, "fatal: pack has %d unresolved delta%s\n",
		    unresolved, unresolved == 1 ? "" : "s");
		common_exit(128);
	}
}

/*
 * Reads every object for its index entry: offset, crc32 and SHA. A delta
 * whose REF_DELTA base comes later in the pack is read here for the
 * pack's SHA and its crc32, then built by pack_resolve_deferred.
 */
static off_t
pack_get_object_meta(const struct pack_map *pm, off_t offset,
    struct packfileinfo *packfileinfo,
    struct index_entry **entriesp,
    SHA1_CTX *packctx, SHA1_CTX *idxctx, const struct pack_meters *meters)
{
	struct progress *received = meters != NULL ? meters->received : NULL;
	struct progress *resolved = meters != NULL ? meters->resolved : NULL;
	uintmax_t ndeltas = 0, nresolved = 0;
	size_t size;
	int x;
	struct index_entry *index_entry;
	struct objectinfo objectinfo;
	struct index_generate_arg index_generate_arg;
	struct pack_resolver resolver;
	char hdr[32];
	int hdrlen;
	struct two_darg two_darg;

	bzero(&resolver, sizeof(resolver));
	resolver.nobjects = packfileinfo->nobjects;
	/* Even an empty pack gets an array, which the caller frees */
	pack_entries_grow(&resolver, 0);
	progress_start(received, packfileinfo->nobjects);

	for (x = 0; x < packfileinfo->nobjects; x++) {
		pack_entries_grow(&resolver, x);
		index_entry = resolver.entries;
		resolver.cur = x;
		objectinfo.crc = 0x00;
		pack_object_header(pm, offset, &objectinfo, packctx,
		    pack_known_lookup, &resolver);
		index_entry[x].offset = objectinfo.offset;

		if (objectinfo.missing_base) {
			offset = pack_skip_delta(pm, &objectinfo, packctx);
			pack_defer(&resolver, x, objectinfo.missing_sha);
			ndeltas++;
		} else if (pack_is_delta(objectinfo.ptype)) {
			pack_delta_content(&objectinfo, packctx);
			offset = objectinfo.offset + objectinfo.used +
			    objectinfo.ofshdrsize + objectinfo.deflated_size;
			pack_delta_digest(&objectinfo, index_entry[x].digest);
			pack_known_add(&resolver, x);
			ndeltas++;
			nresolved++;
		} else {
			offset += objectinfo.used;
			index_generate_arg.bytes = 0;
			SHA1_Init(&index_generate_arg.shactx);

			hdrlen = snprintf(hdr, sizeof(hdr), "%s %lu",
			    common_object_type_name(objectinfo.ftype),
			    objectinfo.psize) + 1;
			SHA1_Update(&index_generate_arg.shactx, hdr, hdrlen);
			two_darg.crc = &objectinfo.crc;
			two_darg.sha = packctx;
			pack_inflate_at(pm, offset, zlib_update_crc_sha,
			    &two_darg, pack_get_index_bytes_cb,
			    &index_generate_arg, objectinfo.psize);

			SHA1_Final(index_entry[x].digest,
			    &index_generate_arg.shactx);
			offset += index_generate_arg.bytes;
			pack_known_add(&resolver, x);
		}

		index_entry[x].crc = objectinfo.crc;
		/* The bytes read, as git counts them, not those downloaded */
		progress_bytes(received, offset);
		progress_update(received, x + 1);
	}

	/* All is received when the stream ends, after the remote's last word */
	if (received != NULL) {
		size = pm->stream != NULL ? pack_stream_wait(pm->stream) :
		    pm->size;
		if (size < meters->bytes_from)
			progress_no_bytes(received);
		progress_bytes(received, size);
		progress_done(received);
	}

	/* Most deltas were built as they came: the rest wait for a base */
	progress_start(resolved, ndeltas);
	progress_update(resolved, nresolved);
	if (resolver.ndeferred > 0)
		pack_resolve_deferred(pm, &resolver, resolved, &nresolved);
	progress_done(resolved);

	pack_known_free(&resolver);
	free(resolver.deferred);
	*entriesp = resolver.entries;
	return (offset);
}

/*
 * Writes the header of the index file.
 */
static inline void
write_index_header(int idxfd, SHA1_CTX *idxctx)
{
	sha_write(idxfd, "\377tOc", 4, idxctx);
	sha_write(idxfd, "\x00\x00\x00\x02", 4, idxctx);
}

static inline void
write_hash_count(int idxfd, struct packfileinfo *packfileinfo,
    struct index_entry *index_entry, SHA1_CTX *idxctx)
{
	int hashnum;
	int reversed;
	int x;

	hashnum = 0;

	/* Fan-out entry x counts the objects whose first byte is <= x */
	for (x=0;x<256;x++) {
		while (hashnum < packfileinfo->nobjects &&
		    index_entry[hashnum].digest[0] == x)
			hashnum++;
		reversed = htonl(hashnum);
		sha_write(idxfd, &reversed, 4, idxctx);
	}
}

static inline void
write_hashes(int idxfd, struct packfileinfo *packfileinfo,
    struct index_entry *index_entry, SHA1_CTX *idxctx)
{
	int x;

	for (x=0;x<packfileinfo->nobjects; x++)
		sha_write(idxfd, index_entry[x].digest, HASH_BIN_SIZE, idxctx);
}

static inline void
write_crc_table(int idxfd, struct packfileinfo *packfileinfo,
    struct index_entry *index_entry, SHA1_CTX *idxctx)
{
	uint32_t crc32tmp;
	int x;

	for (x=0;x<packfileinfo->nobjects;x++) {
		crc32tmp = htonl(index_entry[x].crc);
		sha_write(idxfd, &crc32tmp, 4, idxctx);
	}
}

/* Offsets above this go in the 64-bit table, as git writes them */
#define PACK_IDX_OFF32_LIMIT	0x7fffffff

static inline void
write_32bit_table(int idxfd, struct packfileinfo *packfileinfo,
    struct index_entry *index_entry, SHA1_CTX *idxctx)
{
	uint32_t off32, nlarge = 0;
	int x;

	/* A large offset is stored as its index in the 64-bit table */
	for (x = 0; x < packfileinfo->nobjects; x++) {
		if (index_entry[x].offset > PACK_IDX_OFF32_LIMIT)
			off32 = htonl(0x80000000 | nlarge++);
		else
			off32 = htonl((uint32_t)index_entry[x].offset);
		sha_write(idxfd, &off32, 4, idxctx);
	}
}

/* The 64-bit offsets, in the order write_32bit_table() numbered them */
static void
pack_write_64bit_table(int idxfd, struct packfileinfo *packfileinfo,
    struct index_entry *index_entry, SHA1_CTX *idxctx)
{
	uint64_t off64;
	int x;

	for (x = 0; x < packfileinfo->nobjects; x++) {
		if (index_entry[x].offset <= PACK_IDX_OFF32_LIMIT)
			continue;
		off64 = htobe64((uint64_t)index_entry[x].offset);
		sha_write(idxfd, &off64, 8, idxctx);
	}
}

static inline void
write_checksums(int idxfd, struct packfileinfo *packfileinfo, SHA1_CTX *idxctx)
{
	sha_write(idxfd, packfileinfo->sha, HASH_BIN_SIZE, idxctx);
	SHA1_Final(packfileinfo->ctx, idxctx);
	sha_write(idxfd, packfileinfo->ctx, HASH_BIN_SIZE, idxctx);
}

/*
 * Builds the idx file, combines the functions above.
 */
static void
pack_build_index(int idxfd, struct packfileinfo *packfileinfo,
    struct index_entry *index_entry, SHA1_CTX *idxctx)
{
	/* Write pack header */
	write_index_header(idxfd, idxctx);
	/* Writing hash count */
	write_hash_count(idxfd, packfileinfo, index_entry, idxctx);
	/* Writing hashes */
	write_hashes(idxfd, packfileinfo, index_entry, idxctx);
	/* Write the crc32 table */
	write_crc_table(idxfd, packfileinfo, index_entry, idxctx);
	/* Write the 32-bit offset table */
	write_32bit_table(idxfd, packfileinfo, index_entry, idxctx);
	/* Write the 64-bit offset table, for packs over 2 GiB */
	pack_write_64bit_table(idxfd, packfileinfo, index_entry, idxctx);
	/* Write the SHA1 checksum of the corresponding packfile */
	write_checksums(idxfd, packfileinfo, idxctx);
}

/*
 * The .idx and .rev files are written as git writes them: each to a
 * temporary file beside it, made read-only, then renamed into place.
 */

/*
 * Makes <dir of path>/<template> with mkstemp(3), read-only as git makes
 * it: 0444, less the umask when umasked is set (clone, not index-pack).
 */
int
pack_mkstemp(const char *path, const char *template, char *tmp, size_t len,
    bool umasked)
{
	const char *slash;
	mode_t mask;
	int fd;

	slash = strrchr(path, '/');
	if (snprintf(tmp, len, "%.*s%s", slash ? (int)(slash - path + 1) : 0,
	    path, template) >= (int)len) {
		fprintf(stderr, "fatal: path too long: %s\n", path);
		common_exit(128);
	}
	fd = mkstemp(tmp);
	if (fd == -1) {
		fprintf(stderr, "fatal: unable to create temporary file "
		    "%s: %s\n", tmp, common_strerror(errno));
		common_exit(128);
	}
	/* The fd stays writable */
	mask = umask(0);
	umask(mask);
	(void)fchmod(fd, umasked ? 0444 & ~mask : 0444);
	return (fd);
}

/* Rename a finished temporary file, or remove it and die */
void
pack_rename(const char *from, const char *to)
{
	if (rename(from, to) == -1) {
		fprintf(stderr, "fatal: unable to rename %s to %s: %s\n", from,
		    to, common_strerror(errno));
		(void)unlink(from);
		common_exit(128);
	}
}

struct pack_rev_pos {
	off_t		offset;
	uint32_t	pos;		/* Its place in the .idx */
};

static int
pack_rev_cmp(const void *first, const void *second)
{
	off_t left = ((const struct pack_rev_pos *)first)->offset;
	off_t right = ((const struct pack_rev_pos *)second)->offset;

	return ((left > right) - (left < right));
}

/*
 * The reverse index: "RIDX", version 1, SHA-1, then the .idx position of
 * each object in pack order, the pack's checksum and a checksum of it all.
 */
static void
pack_write_rev(int fd, struct packfileinfo *packfileinfo,
    struct index_entry *index_entry)
{
	struct pack_rev_pos *order;
	uint32_t *table, hdr[3];
	unsigned char sum[HASH_BIN_SIZE];
	SHA1_CTX ctx;
	int nobjects = packfileinfo->nobjects;

	order = reallocarray(NULL, nobjects > 0 ? nobjects : 1, sizeof(*order));
	table = reallocarray(NULL, nobjects > 0 ? nobjects : 1, sizeof(*table));
	if (order == NULL || table == NULL) {
		fprintf(stderr, "Unable to allocate memory\n");
		common_exit(ENOMEM);
	}
	for (int i = 0; i < nobjects; i++) {
		order[i].offset = index_entry[i].offset;
		order[i].pos = i;
	}
	qsort(order, nobjects, sizeof(*order), pack_rev_cmp);
	for (int i = 0; i < nobjects; i++)
		table[i] = htonl(order[i].pos);

	SHA1_Init(&ctx);
	memcpy(hdr, "RIDX", 4);
	hdr[1] = htonl(1);
	hdr[2] = htonl(1);
	sha_write(fd, hdr, sizeof(hdr), &ctx);
	sha_write(fd, table, sizeof(*table) * nobjects, &ctx);
	sha_write(fd, packfileinfo->sha, HASH_BIN_SIZE, &ctx);
	SHA1_Final(sum, &ctx);
	sha_write(fd, sum, HASH_BIN_SIZE, &ctx);

	free(order);
	free(table);
}

/* Check the writes to tmp and close it, or remove it and die */
static void
pack_finish_tmp(int fd, const char *tmp)
{
	if (pack_wbuf.fd == fd) {
		pack_write_flush();
		pack_wbuf.fd = -1;
	}
	if (pack_write_errno == 0 && fsync(fd) == -1)
		pack_write_errno = errno;
	if (close(fd) == -1 && pack_write_errno == 0)
		pack_write_errno = errno;
	if (pack_write_errno != 0) {
		fprintf(stderr, "fatal: unable to write %s: %s\n", tmp,
		    common_strerror(pack_write_errno));
		(void)unlink(tmp);
		common_exit(128);
	}
}

/*
 * Writes idxpath and revpath for a pack whose entries are sorted by SHA.
 * Unlike git index-pack, git clone applies the umask to them.
 * The .rev goes into place before the .idx, which readers look for.
 */
void
pack_write_index_files(struct packfileinfo *packfileinfo,
    struct index_entry *index_entry, SHA1_CTX *idxctx, const char *idxpath,
    const char *revpath, bool umasked)
{
	char idxtmp[PATH_MAX], revtmp[PATH_MAX];
	int fd;

	pack_write_errno = 0;
	fd = pack_mkstemp(idxpath, "tmp_idx_XXXXXX", idxtmp, sizeof(idxtmp),
	    umasked);
	pack_build_index(fd, packfileinfo, index_entry, idxctx);
	pack_finish_tmp(fd, idxtmp);

	fd = pack_mkstemp(revpath, "tmp_rev_XXXXXX", revtmp, sizeof(revtmp),
	    umasked);
	pack_write_rev(fd, packfileinfo, index_entry);
	if (pack_write_errno != 0)
		(void)unlink(idxtmp);
	pack_finish_tmp(fd, revtmp);

	pack_rename(revtmp, revpath);
	pack_rename(idxtmp, idxpath);
}

/*
 * Delta base cache: built objects by pack and offset, at most 96 MiB,
 * least recently used dropped first (core.deltaBaseCacheLimit).
 */
#ifndef DCACHE_LIMIT
#define DCACHE_LIMIT	(96UL * 1024 * 1024)
#endif
#define DCACHE_BUCKETS	4096

struct dcache_entry {
	struct dcache_pack		 pack;
	unsigned long			 offset;
	unsigned char			*data;	/* Never changed once in */
	unsigned long			 size;
	unsigned long			 deflated_size;
	int				 refs;	/* Borrowers using data */
	bool				 cached;	/* Still in the cache */
	struct dcache_entry		*hnext;
	TAILQ_ENTRY(dcache_entry)	 lru;
};

/* The delta cache, shared by all threads: hold dcache_lock to use it */
static struct dcache_entry *dcache[DCACHE_BUCKETS];
static TAILQ_HEAD(dcache_lru_head, dcache_entry) dcache_lru =
    TAILQ_HEAD_INITIALIZER(dcache_lru);
static unsigned long dcache_bytes;
static pthread_mutex_t dcache_lock = PTHREAD_MUTEX_INITIALIZER;

static void
pack_dcache_lock(void)
{
	pthread_mutex_lock(&dcache_lock);
}

static void
pack_dcache_unlock(void)
{
	pthread_mutex_unlock(&dcache_lock);
}

static bool
pack_dcache_same_pack(const struct dcache_pack *left,
    const struct dcache_pack *right)
{
	return (left->dev == right->dev && left->ino == right->ino &&
	    left->size == right->size &&
	    left->mtime.tv_sec == right->mtime.tv_sec &&
	    left->mtime.tv_nsec == right->mtime.tv_nsec);
}

static unsigned
pack_dcache_hash(const struct dcache_pack *pack, unsigned long offset)
{
	return ((unsigned)((((unsigned long)pack->ino * 31) + offset) *
	    2654435761UL) % DCACHE_BUCKETS);
}

static struct dcache_entry **
pack_dcache_find(const struct dcache_pack *pack, unsigned long offset)
{
	struct dcache_entry **ep;

	for (ep = &dcache[pack_dcache_hash(pack, offset)]; *ep;
	    ep = &(*ep)->hnext)
		if ((*ep)->offset == offset &&
		    pack_dcache_same_pack(&(*ep)->pack, pack))
			return (ep);
	return (NULL);
}

/* Take an entry out of the cache, freed once no one borrows it */
static void
pack_dcache_remove(struct dcache_entry **ep)
{
	struct dcache_entry *entry = *ep;

	*ep = entry->hnext;
	TAILQ_REMOVE(&dcache_lru, entry, lru);
	dcache_bytes -= entry->size;
	entry->cached = false;
	if (entry->refs == 0) {
		free(entry->data);
		free(entry);
	}
}

/*
 * The cached object at offset, to read but not change, or NULL. Give it
 * back with pack_dcache_release: until then it stays whole.
 */
static struct dcache_entry *
pack_dcache_borrow(const struct dcache_pack *pack, unsigned long offset)
{
	struct dcache_entry **ep, *entry = NULL;

	pack_dcache_lock();
	if ((ep = pack_dcache_find(pack, offset)) != NULL) {
		entry = *ep;
		entry->refs++;
		TAILQ_REMOVE(&dcache_lru, entry, lru);
		TAILQ_INSERT_HEAD(&dcache_lru, entry, lru);
	}
	pack_dcache_unlock();
	return (entry);
}

/* Give back what pack_dcache_borrow or pack_dcache_adopt lent, or NULL */
static void
pack_dcache_release(struct dcache_entry *entry)
{
	if (entry == NULL)
		return;
	pack_dcache_lock();
	if (--entry->refs == 0 && !entry->cached) {
		free(entry->data);
		free(entry);
	}
	pack_dcache_unlock();
}

/*
 * Cache obj at offset, taking its data without a copy, and lend it back as
 * pack_dcache_borrow does. Return NULL if it is not cached: obj keeps it.
 */
static struct dcache_entry *
pack_dcache_adopt(const struct dcache_pack *pack, unsigned long offset,
    struct decompressed_object *obj)
{
	struct dcache_entry **ep, *entry;
	unsigned bucket;

	if (obj->size > DCACHE_LIMIT / 4)
		return (NULL);	/* Would push out too much else */
	entry = malloc(sizeof(*entry));
	if (entry == NULL)
		return (NULL);	/* Only a cache */
	pack_dcache_lock();
	if ((ep = pack_dcache_find(pack, offset)) != NULL)
		pack_dcache_remove(ep);
	while (dcache_bytes + obj->size > DCACHE_LIMIT &&
	    !TAILQ_EMPTY(&dcache_lru)) {
		ep = pack_dcache_find(&TAILQ_LAST(&dcache_lru,
		    dcache_lru_head)->pack, TAILQ_LAST(&dcache_lru,
		    dcache_lru_head)->offset);
		pack_dcache_remove(ep);
	}
	entry->pack = *pack;
	entry->offset = offset;
	entry->data = obj->data;
	entry->size = obj->size;
	entry->deflated_size = obj->deflated_size;
	entry->refs = 1;
	entry->cached = true;
	bucket = pack_dcache_hash(pack, offset);
	entry->hnext = dcache[bucket];
	dcache[bucket] = entry;
	TAILQ_INSERT_HEAD(&dcache_lru, entry, lru);
	dcache_bytes += entry->size;
	pack_dcache_unlock();
	obj->data = NULL;
	return (entry);
}

/* Cache a copy of obj at offset, which the caller keeps */
static void
pack_dcache_put_copy(const struct dcache_pack *pack, unsigned long offset,
    const struct decompressed_object *obj)
{
	struct decompressed_object copy = *obj;
	struct dcache_entry *entry;

	if (obj->size > DCACHE_LIMIT / 4)
		return;
	copy.data = malloc(obj->size + 1);
	if (copy.data == NULL)
		return;		/* Only a cache */
	memcpy(copy.data, obj->data, obj->size);
	copy.data[obj->size] = '\0';
	entry = pack_dcache_adopt(pack, offset, &copy);
	if (entry != NULL)
		pack_dcache_release(entry);
	else
		free(copy.data);
}

/*
 * This function reassembles a delta object (OFS_DELTA or REF_DELTA). It
 * requires that objectinfo has already passed through pack_object_header.
 * It starts from the object nearest the end of the chain that is in the
 * delta base cache, or else by inflating the base object. Then, it loops
 * through each remaining delta by offset, inflates the contents and applies
 * the patch. A base from the cache is read where it is, not copied, and
 * each object built on the way is cached as it is.
 *
 * This function also calculates the crc32 value. The code is not as clean as
 * it should be, but this is the best approach I had without using a file-scope
 * variable, which is GPL git's approach.
 */
void
pack_delta_content(struct objectinfo *objectinfo, SHA1_CTX *packctx)
{
	struct decompressed_object base_object, delta_object;
	const struct pack_map *pm = objectinfo->pack;
	struct dcache_entry *held = NULL;
	int q, start = -1;

	memset(&base_object, 0, sizeof(base_object));
	memset(&delta_object, 0, sizeof(delta_object));

	/*
	 * Start from the cached object nearest the chain's end. index-pack
	 * still reads the object's own delta, for its crc32 and SHA.
	 */
	for (q = (packctx ? 1 : 0); q < objectinfo->ndeltas; q++) {
		held = pack_dcache_borrow(&pm->id, objectinfo->deltas[q]);
		if (held != NULL) {
			start = q;
			break;
		}
	}
	/* The object itself is cached: the caller gets its own copy */
	if (start == 0) {
		objectinfo->data = malloc(held->size + 1);
		if (objectinfo->data == NULL) {
			fprintf(stderr, "Unable to allocate memory\n");
			common_exit(ENOMEM);
		}
		memcpy(objectinfo->data, held->data, held->size);
		objectinfo->data[held->size] = '\0';
		objectinfo->isize = held->size;
		objectinfo->deflated_size = held->deflated_size;
		pack_dcache_release(held);
		return;
	}

	if (start == -1) {
		held = pack_dcache_borrow(&pm->id, objectinfo->ofsbase);
		if (held == NULL) {
			pack_inflate_alloc(pm, objectinfo->ofsbase, NULL, NULL,
			    &base_object, objectinfo->basesize);
			held = pack_dcache_adopt(&pm->id, objectinfo->ofsbase,
			    &base_object);
		}
		q = objectinfo->ndeltas - 1;
	} else
		q = start - 1;

	for (; q >= 0; q--) {
		/* Read the base where the cache has it, else our own */
		if (held != NULL) {
			base_object.data = held->data;
			base_object.size = held->size;
			base_object.deflated_size = held->deflated_size;
		}
		/* Only calculate the crc32 for the first iteration */
		if (q == 0) {
			struct two_darg two_darg;
			two_darg.crc =  &objectinfo->crc;
			two_darg.sha = packctx;
			pack_inflate_alloc(pm, objectinfo->deltas[q],
			    zlib_update_crc_sha, &two_darg, &delta_object,
			    objectinfo->deltasizes[q]);
		}
		else
			pack_inflate_alloc(pm, objectinfo->deltas[q], NULL,
			    NULL, &delta_object, objectinfo->deltasizes[q]);

		applypatch(&base_object, &delta_object, objectinfo);
		/* The base and the delta are no longer needed */
		if (held != NULL)
			pack_dcache_release(held);
		else
			free(base_object.data);
		held = NULL;
		free(delta_object.data);

		base_object.data = objectinfo->data;
		base_object.size = objectinfo->isize;
		base_object.deflated_size = delta_object.deflated_size;
		/* An object on the way is cached as it is, not copied */
		if (q > 0)
			held = pack_dcache_adopt(&pm->id, objectinfo->deltas[q],
			    &base_object);
		/* index-pack builds on what it built: cache a copy of it */
		else if (packctx != NULL)
			pack_dcache_put_copy(&pm->id, objectinfo->deltas[q],
			    &base_object);
	}

	/*
	 * This instance of deflated_size is the 0th in the list which
	 * means it is the deflated_size of the current delta,
	 * not of the parent deltas.
	 */
	objectinfo->deflated_size = delta_object.deflated_size;
}

/* Used by index-pack to compute SHA and get offset bytes */
static unsigned char *
pack_get_index_bytes_cb(unsigned char *buf, int size, int deflated_bytes, void *arg)
{
	struct index_generate_arg *index_generate_arg = arg;
	SHA1_Update(&index_generate_arg->shactx, buf, size);
	index_generate_arg->bytes += deflated_bytes;
	return (buf);
}

/* Packs opened by lookups, kept open and mapped for the process's life */
struct pack_cache {
	char		 idxpath[PATH_MAX];
	unsigned char	*idxmap;
	size_t		 idxsize;
	struct pack_map	*map;		/* Its own allocation: never moves */
};

/*
 * The cached packs, for one pack directory. Threads read it holding
 * pack_list_rwlock to read, a scan changes it holding it to write. Each
 * pack is its own allocation, so a pointer to one stays good after the
 * lock is let go, until the repository changes.
 */
struct pack_list {
	char			 dir[PATH_MAX];
	int			 count;
	struct pack_cache	*pc[];
};

static struct pack_list *pack_list;
static pthread_rwlock_t pack_list_rwlock = PTHREAD_RWLOCK_INITIALIZER;

/* Start reading the list, NULL before the first scan */
static struct pack_list *
pack_list_read(void)
{
	pthread_rwlock_rdlock(&pack_list_rwlock);
	return (pack_list);
}

static void
pack_list_read_done(void)
{
	pthread_rwlock_unlock(&pack_list_rwlock);
}

/* Become the only one reading or changing the list */
static void
pack_list_write(void)
{
	pthread_rwlock_wrlock(&pack_list_rwlock);
}

static void
pack_list_write_done(void)
{
	pthread_rwlock_unlock(&pack_list_rwlock);
}

/* A new list for dir: old's packs and room for more. Free nothing */
static struct pack_list *
pack_list_new(const char *dir, const struct pack_list *old, int room)
{
	struct pack_list *list;
	int count = old != NULL ? old->count : 0;

	list = malloc(sizeof(*list) +
	    (sizeof(list->pc[0]) * (count + room)));
	if (list == NULL) {
		fprintf(stderr, "Unable to allocate memory\n");
		common_exit(ENOMEM);
	}
	strlcpy(list->dir, dir, sizeof(list->dir));
	list->count = count;
	if (count > 0)
		memcpy(list->pc, old->pc, sizeof(list->pc[0]) * count);
	return (list);
}

/* Put list in place of the old one, its packs kept. Hold pack_list_write */
static void
pack_list_publish(struct pack_list *list)
{
	free(pack_list);
	pack_list = list;
}

static bool
pack_cache_has(const struct pack_list *list, const char *idxpath)
{
	for (int i = 0; list != NULL && i < list->count; i++)
		if (strcmp(list->pc[i]->idxpath, idxpath) == 0)
			return (true);
	return (false);
}

/* A .idx's fan-out table, after its 8-byte header: 256 counts of 4 bytes */
#define PACK_IDX_FANOUT_SIZE	(256 * 4)

/* Return count i of the fan-out table of the .idx mapped at idxmap */
static size_t
pack_idx_fanout(const unsigned char *idxmap, unsigned int i)
{
	return (be32dec(idxmap + 8 + (i * 4)));
}

/* Maps a version 2 .idx and opens its .pack. Returns false to skip it. */
static bool
pack_cache_open(const char *idxpath, struct pack_cache *pc)
{
	char packpath[PATH_MAX];
	struct packfileinfo packfileinfo;
	struct stat sb;
	size_t nobjects;
	int fd;

	fd = open(idxpath, O_RDONLY | O_CLOEXEC);
	if (fd == -1)
		return (false);
	if (fstat(fd, &sb) != 0 || sb.st_size < 8 + PACK_IDX_FANOUT_SIZE) {
		close(fd);
		return (false);
	}
	pc->idxsize = sb.st_size;
	pc->idxmap = mmap(NULL, pc->idxsize, PROT_READ, MAP_PRIVATE, fd, 0);
	close(fd);
	if (pc->idxmap == MAP_FAILED) {
		fprintf(stderr, "mmap(2) error on %s, exiting.\n", idxpath);
		common_exit(128);
	}

	/* The .idx must hold its header, fan-out, names, CRCs and offsets */
	nobjects = pack_idx_fanout(pc->idxmap, 255);
	if (pc->idxsize <
	    8 + PACK_IDX_FANOUT_SIZE + (nobjects * 28) + 40) {
		fprintf(stderr, "error: index file %s is too small\n", idxpath);
		munmap(pc->idxmap, pc->idxsize);
		return (false);
	}

	/* A .idx without its .pack is ignored, as git does */
	strlcpy(packpath, idxpath, sizeof(packpath));
	strlcpy(packpath + strlen(packpath) - 4, ".pack", 6);
	fd = open(packpath, O_RDONLY | O_CLOEXEC);
	if (fd == -1) {
		munmap(pc->idxmap, pc->idxsize);
		return (false);
	}
	pc->map = malloc(sizeof(*pc->map));
	if (pc->map == NULL) {
		fprintf(stderr, "Unable to allocate memory\n");
		common_exit(ENOMEM);
	}
	/* Mapped once: every read after this is from memory */
	pack_map_open(fd, packpath, pc->map);
	close(fd);
	/* Checks the header once, not on every read */
	pack_parse_header(pc->map, &packfileinfo, NULL);

	strlcpy(pc->idxpath, idxpath, sizeof(pc->idxpath));
	return (true);
}

/*
 * Close every pack and drop every list. Hold pack_list_write. Only when
 * the repository changes, with no other thread reading packs.
 */
static void
pack_cache_flush(void)
{
	struct pack_list *list = pack_list;

	if (list == NULL)
		return;
	for (int i = 0; i < list->count; i++) {
		munmap(list->pc[i]->idxmap, list->pc[i]->idxsize);
		pack_map_close(list->pc[i]->map);
		free(list->pc[i]->map);
		free(list->pc[i]);
	}
	free(list);
	pack_list = NULL;
}

/* Starts over with no packs if dotgitpath now names another repository */
static void
pack_cache_check_repo(void)
{
	char packdir[PATH_MAX];
	struct pack_list *list;
	bool same;

	snprintf(packdir, sizeof(packdir), "%s/objects/pack", dotgitpath);
	list = pack_list_read();
	same = list != NULL && strcmp(list->dir, packdir) == 0;
	pack_list_read_done();
	if (same)
		return;
	pack_list_write();
	list = pack_list;
	if (list == NULL || strcmp(list->dir, packdir) != 0) {
		pack_cache_flush();
		pack_list_publish(pack_list_new(packdir, NULL, 0));
	}
	pack_list_write_done();
}

/* Adds the packs in objects/pack that are not cached yet */
static void
pack_cache_scan(void)
{
	char idxpath[PATH_MAX];
	struct pack_cache pc, **found = NULL, **grown;
	struct pack_list *old, *list;
	struct dirent *dir;
	char *file_ext;
	DIR *dirp;
	int nfound = 0;

	pack_cache_check_repo();
	pack_list_write();
	old = pack_list;
	dirp = opendir(old->dir);
	if (dirp == NULL) {
		pack_list_write_done();
		return;
	}
	while ((dir = readdir(dirp)) != NULL) {
		file_ext = strrchr(dir->d_name, '.');
		if (!file_ext || strcmp(file_ext, ".idx"))
			continue;
		if (snprintf(idxpath, sizeof(idxpath), "%s/%s", old->dir,
		    dir->d_name) >= (int)sizeof(idxpath))
			continue;
		if (pack_cache_has(old, idxpath) ||
		    !pack_cache_open(idxpath, &pc))
			continue;
		grown = realloc(found, sizeof(*found) * (nfound + 1));
		if (grown == NULL ||
		    (grown[nfound] = malloc(sizeof(pc))) == NULL) {
			fprintf(stderr, "Unable to allocate memory\n");
			common_exit(ENOMEM);
		}
		found = grown;
		*found[nfound++] = pc;
	}
	closedir(dirp);
	if (nfound > 0) {
		list = pack_list_new(old->dir, old, nfound);
		memcpy(list->pc + list->count, found, sizeof(*found) * nfound);
		list->count += nfound;
		pack_list_publish(list);
	}
	free(found);
	pack_list_write_done();
}

/* An offset must fall between the 12-byte header and the 20-byte trailer */
static void
pack_cache_check_offset(const struct pack_cache *pc, off_t offset)
{
	if (offset < 12 || (size_t)offset + HASH_BIN_SIZE + 2 > pc->map->size) {
		fprintf(stderr, "fatal: index points outside its pack: %s\n",
		    pc->idxpath);
		common_exit(128);
	}
}

/* pack_ref_lookup for a pack on disk: its own .idx, as git requires */
static off_t
pack_cache_ref_lookup(const unsigned char *sha, void *arg)
{
	struct pack_cache *pc = arg;
	off_t offset;

	offset = pack_find_sha_offset((unsigned char *)sha, pc->idxmap,
	    pc->idxsize);
	if (offset != -1)
		pack_cache_check_offset(pc, offset);
	return (offset);
}

/* Find sha in the cached packs and return its offset, or -1 */
static off_t
pack_cache_find(const uint8_t *sha_bin, struct pack_cache **found)
{
	struct pack_list *list;
	off_t offset = -1;

	list = pack_list_read();
	for (int i = 0; list != NULL && i < list->count; i++) {
		offset = pack_find_sha_offset((unsigned char *)sha_bin,
		    list->pc[i]->idxmap, list->pc[i]->idxsize);
		if (offset != -1) {
			pack_cache_check_offset(list->pc[i], offset);
			*found = list->pc[i];
			break;
		}
	}
	pack_list_read_done();
	return (offset);
}

/* Pass each packed object whose name starts with hex (len >= 2) to cb */
void
pack_find_prefix(const char *hex, size_t len,
    void (*cb)(const unsigned char *, void *), void *arg)
{
	struct pack_cache **packs;
	struct pack_list *list;
	const unsigned char *names;
	size_t lo, hi, nobjects;
	unsigned int first;
	int npacks;

	if (len < 2 || sscanf(hex, "%2x", &first) != 1 || first > 0xff)
		return;
	pack_cache_scan();
	/* cb may look objects up: do not read the list while it runs */
	list = pack_list_read();
	npacks = list->count;
	packs = malloc(sizeof(*packs) * (npacks + 1));
	if (packs == NULL) {
		fprintf(stderr, "Unable to allocate memory\n");
		common_exit(ENOMEM);
	}
	memcpy(packs, list->pc, sizeof(*packs) * npacks);
	pack_list_read_done();
	for (int i = 0; i < npacks; i++) {
		/* pack_cache_open checked the size, check the header */
		if (memcmp(packs[i]->idxmap, "\377tOc\0\0\0\2", 8) != 0)
			continue;
		names = packs[i]->idxmap + 8 + PACK_IDX_FANOUT_SIZE;
		nobjects = pack_idx_fanout(packs[i]->idxmap, 255);
		/* The fan-out gives the names starting with that first byte */
		lo = first == 0 ? 0 :
		    pack_idx_fanout(packs[i]->idxmap, first - 1);
		hi = pack_idx_fanout(packs[i]->idxmap, first);
		if (hi > nobjects)
			hi = nobjects;
		for (size_t j = lo; j < hi; j++)
			if (common_sha_has_prefix(names + (j * HASH_BIN_SIZE),
			    hex, len))
				cb(names + (j * HASH_BIN_SIZE), arg);
	}
	free(packs);
}

/* Number of objects in the repository's packs, as git counts for abbrev */
unsigned long
pack_count_objects(void)
{
	struct pack_list *list;
	unsigned long count = 0;

	pack_cache_scan();
	list = pack_list_read();
	for (int i = 0; i < list->count; i++)
		count += pack_idx_fanout(list->pc[i]->idxmap, 255);
	pack_list_read_done();
	return (count);
}

/* Offset of an object and the pack holding it, or -1 if it is not packed */
static off_t
pack_lookup(const char *sha_str, struct pack_cache **found)
{
	uint8_t sha_bin[HASH_BIN_SIZE];
	off_t offset;

	if (!common_sha_hex_valid(sha_str))
		return (-1);
	sha_str_to_bin_network((char *)sha_str, sha_bin);

	pack_cache_check_repo();
	offset = pack_cache_find(sha_bin, found);
	if (offset == -1) {
		pack_cache_scan();
		offset = pack_cache_find(sha_bin, found);
	}
	return (offset);
}

/* Whether sha, 40 hexadecimal digits, is in one of the packs */
bool
pack_object_exists(const char *sha)
{
	struct pack_cache *pc;

	return (pack_lookup(sha, &pc) != -1);
}

/* Gets the offset and the .idx path of the pack holding the SHA */
off_t
pack_get_packfile_offset(char *sha_str, char *filename)
{
	struct pack_cache *pc;
	off_t offset;

	offset = pack_lookup(sha_str, &pc);
	if (offset != -1)
		strlcpy(filename, pc->idxpath, PATH_MAX);
	return (offset);
}

static int
pack_parse_header(const struct pack_map *pm, struct packfileinfo *packfileinfo,
    SHA1_CTX *packctx)
{
	uint32_t version;
	uint32_t nobjects;

	if (!pack_map_need(pm, 4) || memcmp(pm->data, "PACK", 4)) {
		fprintf(stderr, "error: bad object header. Git repository may be corrupt.\n");
		common_exit(128);
	}
	if (!pack_map_need(pm, 12)) {
		fprintf(stderr, "fatal: pack file truncated\n");
		common_exit(128);
	}
	if (packctx != NULL)
		SHA1_Update(packctx, pm->data, 12);
	memcpy(&version, pm->data + 4, 4);
	memcpy(&nobjects, pm->data + 8, 4);
	packfileinfo->version = ntohl(version);
	if (packfileinfo->version != 2) {
		fprintf(stderr, "error: unsupported version: %d\n",
		    packfileinfo->version);
		common_exit(128);
	}

	nobjects = ntohl(nobjects);
	/*
	 * Each object takes at least 9 bytes, which bounds the count. A pack
	 * that is still downloading has no size yet: index-pack allocates as
	 * objects arrive instead.
	 */
	if (nobjects > INT_MAX || (pm->stream == NULL &&
	    nobjects > (pm->size >= 32 ? (pm->size - 32) / 9 : 0))) {
		fprintf(stderr, "fatal: pack claims more objects than it can hold\n");
		common_exit(128);
	}
	packfileinfo->nobjects = nobjects;

	/* This hardcoded value is because we read 4*3 bytes from the header */
	return (12);
}

/*
 * Reads all objects for index entries and checks the trailing SHA-1,
 * showing how far it got on meters, if not NULL
 */
struct index_entry *
pack_index_objects(int packfd, struct pack_stream *ps,
    struct packfileinfo *packfileinfo, SHA1_CTX *packctx, SHA1_CTX *idxctx,
    const struct pack_meters *meters)
{
	struct index_entry *index_entry;
	struct pack_map pm;
	size_t end;
	off_t offset;

	/*
	 * With ps, another thread writes the pack: index it as it arrives.
	 * Without the address space for that, index it once it is all there.
	 */
	if (ps == NULL || !pack_map_open_stream(packfd, ps, &pm)) {
		if (ps != NULL)
			(void)pack_stream_wait(ps);
		pack_map_open(packfd, "pack file", &pm);
	}
	if (!pack_map_need(&pm, 32)) {
		fprintf(stderr, "fatal: pack file truncated\n");
		common_exit(128);
	}

	offset = pack_parse_header(&pm, packfileinfo, packctx);
	offset = pack_get_object_meta(&pm, offset, packfileinfo, &index_entry,
	    packctx, idxctx, meters);
	SHA1_Final(packfileinfo->sha, packctx);

	/* The objects end where the trailer starts, and nothing follows it */
	end = (pm.stream != NULL) ? pack_stream_wait(pm.stream) : pm.size;
	if ((size_t)offset + HASH_BIN_SIZE != end || !pack_map_need(&pm, end) ||
	    memcmp(pm.data + offset, packfileinfo->sha, HASH_BIN_SIZE) != 0) {
		fprintf(stderr, "fatal: pack is corrupted (SHA1 mismatch)\n");
		common_exit(128);
	}
	pack_map_close(&pm);
	return (index_entry);
}

/*
 * The function pack_object_header checks the object type of the current object.
 * If the type is not deltified, it will immediately return and the variable
 * objectinfo will contain the type as objectinfo->ftype. Additionally, we will
 * have the objectinfo->isize.
 *
 * If the object is deltified, it walks the chain of delta objects to
 * locate the following values:
 * A. The base object type, stored in objectinto->ftype
 * B. The base offset, stored in objectinfo->ofsbase, its size in basesize
 * C. All delta offsets, stored in objectinfo->deltas, their sizes in
 *    objectinfo->deltasizes (deltas[0] is the object's own delta)
 * D. Number of deltas, stored in objectinfo->ndelta
 * Note: The objectinfo->isize value is NOT captured
 *
 * If the application needs the objectinfo->isize or objectinfo->data, it must
 * run pack_delta_content. This function will consumed values B-D to produce
 * the final non-deltified data.
 *
 * Everything here is read from the pack, which may come from the network:
 * every read, size, offset and type is checked.
 */

/* Deepest delta chain accepted. git pack-objects never writes over 4095. */
#define PACK_MAX_DELTA_DEPTH	10000

static _Noreturn void
pack_corrupt(const char *what)
{
	fprintf(stderr, "fatal: corrupt pack: %s\n", what);
	common_exit(128);
}

/* Read the object header byte at *pos, or die if the pack is cut short */
static uint8_t
pack_header_byte(const struct pack_map *pm, unsigned long *pos,
    SHA1_CTX *packctx, uLong *crc)
{
	uint8_t byte;

	if (!pack_map_need(pm, *pos + 1))
		pack_corrupt("truncated object header");
	byte = pm->data[(*pos)++];
	if (packctx != NULL)
		SHA1_Update(packctx, &byte, 1);
	if (crc != NULL)
		*crc = crc32(*crc, &byte, 1);
	return (byte);
}

/* Read a type and size header and return its length. Bad types are fatal */
static unsigned long
pack_read_type_size(const struct pack_map *pm, unsigned long *pos,
    unsigned *type, unsigned long *size, SHA1_CTX *packctx, uLong *crc)
{
	unsigned long used = 1;
	unsigned shift = 4;
	uint8_t byte;

	byte = pack_header_byte(pm, pos, packctx, crc);
	*type = (byte >> 4) & 7;
	*size = byte & 15;
	while (byte & 0x80) {
		/* 60 bits of size is plenty: more would overflow the shift */
		if (shift > 56)
			pack_corrupt("object size too large");
		byte = pack_header_byte(pm, pos, packctx, crc);
		*size += (unsigned long)(byte & 0x7f) << shift;
		shift += 7;
		used++;
	}
	if (*size > OGIT_MAX_OBJECT_SIZE)
		pack_corrupt("object larger than 1 GiB, which ogit does not "
		    "support");

	switch (*type) {
	case OBJ_COMMIT:
	case OBJ_TREE:
	case OBJ_BLOB:
	case OBJ_TAG:
	case OBJ_OFS_DELTA:
	case OBJ_REF_DELTA:
		break;
	default:
		pack_corrupt("invalid object type");
	}
	return (used);
}

/* Reads an OFS_DELTA's base offset, which must fall within the pack */
static unsigned long
pack_read_ofs_base(const struct pack_map *pm, unsigned long *pos,
    unsigned long offset, unsigned long *hdrsize, SHA1_CTX *packctx,
    uLong *crc)
{
	unsigned long delta;
	uint8_t byte;

	*hdrsize = 1;
	byte = pack_header_byte(pm, pos, packctx, crc);
	delta = byte & 0x7f;
	while (byte & 0x80) {
		if (delta >= (ULONG_MAX >> 7) - 1)
			pack_corrupt("delta base offset too large");
		delta += 1;
		byte = pack_header_byte(pm, pos, packctx, crc);
		delta = (delta << 7) + (byte & 0x7f);
		(*hdrsize)++;
	}
	if (delta == 0 || offset < 12 || delta > offset - 12)
		pack_corrupt("delta base offset out of bounds");
	return (offset - delta);
}

/* Reads a REF_DELTA's base: the 20-byte SHA after its header */
static void
pack_read_ref_base(const struct pack_map *pm, unsigned long *pos,
    unsigned char *sha, SHA1_CTX *packctx, uLong *crc)
{
	if (!pack_map_need(pm, *pos + HASH_BIN_SIZE))
		pack_corrupt("truncated object header");
	memcpy(sha, pm->data + *pos, HASH_BIN_SIZE);
	*pos += HASH_BIN_SIZE;
	if (packctx != NULL)
		SHA1_Update(packctx, sha, HASH_BIN_SIZE);
	if (crc != NULL)
		*crc = crc32(*crc, sha, HASH_BIN_SIZE);
}

/* Turns a REF_DELTA's base SHA into an offset, or notes it as missing */
static bool
pack_ref_base(const unsigned char *sha, pack_ref_lookup *lookup, void *larg,
    unsigned long *base, struct objectinfo *objectinfo)
{
	off_t offset;

	offset = (lookup != NULL) ? lookup(sha, larg) : -1;
	if (offset == -1) {
		objectinfo->missing_base = 1;
		memcpy(objectinfo->missing_sha, sha, HASH_BIN_SIZE);
		return (false);
	}
	*base = offset;
	return (true);
}

/*
 * Headers already read, by pack and offset, so that walking every
 * delta chain in index-pack is not quadratic.
 */
#define HMEMO_BUCKETS	65536
/* Entries before the table starts over */
#define HMEMO_LIMIT	(1 << 20)

struct hmemo {
	struct dcache_pack	 pack;
	unsigned long		 offset;	/* Of the object header */
	unsigned		 type;
	unsigned long		 size;		/* Declared size */
	unsigned long		 data;		/* Where its data starts */
	unsigned long		 base;		/* OBJ_OFS_DELTA: base's offset */
	unsigned char		 refsha[HASH_BIN_SIZE];	/* OBJ_REF_DELTA: base's SHA */
	struct hmemo		*next;
};

/*
 * The headers read so far, shared by all threads. hmemo_lock is held only
 * to find or add one: what is found is copied out, as a flush may free it.
 */
static struct hmemo *hmemo[HMEMO_BUCKETS];
static size_t hmemo_count;
static pthread_mutex_t hmemo_lock = PTHREAD_MUTEX_INITIALIZER;

static unsigned
pack_hmemo_hash(const struct dcache_pack *pack, unsigned long offset)
{
	return ((unsigned)(((((unsigned long)pack->ino * 31) + offset) *
	    0x9E3779B97F4A7C15UL) >> 40) % HMEMO_BUCKETS);
}

static struct hmemo *
pack_hmemo_find(const struct dcache_pack *pack, unsigned long offset)
{
	struct hmemo *m;

	for (m = hmemo[pack_hmemo_hash(pack, offset)]; m; m = m->next)
		if (m->offset == offset &&
		    pack_dcache_same_pack(&m->pack, pack))
			return (m);
	return (NULL);
}

static void
pack_hmemo_flush(void)
{
	struct hmemo *m, *next;

	for (size_t i = 0; i < HMEMO_BUCKETS; i++) {
		for (m = hmemo[i]; m; m = next) {
			next = m->next;
			free(m);
		}
		hmemo[i] = NULL;
	}
	hmemo_count = 0;
}

/* Reads, checks and remembers the header at offset, copied to out */
static void
pack_hmemo_read(const struct pack_map *pm, unsigned long offset,
    struct hmemo *out)
{
	struct hmemo *memo;
	unsigned long used, ofshdr = 0, pos = offset;
	unsigned bucket;

	pthread_mutex_lock(&hmemo_lock);
	memo = pack_hmemo_find(&pm->id, offset);
	if (memo != NULL)
		*out = *memo;
	pthread_mutex_unlock(&hmemo_lock);
	if (memo != NULL)
		return;

	/* Read without the lock: the pack's map is only read */
	if (!pack_map_need(pm, offset + 1))
		pack_corrupt("bad delta base offset");
	used = pack_read_type_size(pm, &pos, &out->type, &out->size, NULL,
	    NULL);
	out->base = 0;
	if (out->type == OBJ_OFS_DELTA)
		out->base = pack_read_ofs_base(pm, &pos, offset, &ofshdr, NULL,
		    NULL);
	else if (out->type == OBJ_REF_DELTA) {
		/* Kept as a SHA: index-pack learns more SHAs as it goes */
		pack_read_ref_base(pm, &pos, out->refsha, NULL, NULL);
		ofshdr = HASH_BIN_SIZE;
	}
	out->data = offset + used + ofshdr;
	out->offset = offset;
	out->pack = pm->id;

	memo = malloc(sizeof(*memo));
	if (memo == NULL) {
		fprintf(stderr, "Unable to allocate memory\n");
		common_exit(ENOMEM);
	}
	*memo = *out;
	pthread_mutex_lock(&hmemo_lock);
	/* Another thread may have added it meanwhile */
	if (pack_hmemo_find(&pm->id, offset) != NULL)
		free(memo);
	else {
		if (hmemo_count >= HMEMO_LIMIT)
			pack_hmemo_flush();
		bucket = pack_hmemo_hash(&pm->id, offset);
		memo->next = hmemo[bucket];
		hmemo[bucket] = memo;
		hmemo_count++;
	}
	pthread_mutex_unlock(&hmemo_lock);
}

/*
 * Walks a delta chain in a loop: a long one cannot exhaust the stack.
 * A REF_DELTA base that lookup does not know stops the walk, with
 * objectinfo->missing_base set.
 */
static void
pack_walk_delta_chain(const struct pack_map *pm, unsigned long base,
    unsigned long first_delta,
    unsigned long first_size, pack_ref_lookup *lookup, void *larg,
    struct objectinfo *objectinfo)
{
	unsigned long *offsets = NULL, *sizes = NULL, *grown;
	struct hmemo memo;
	int depth = 0, cap = 0;

	for (;;) {
		if (depth == cap) {
			cap = cap ? cap * 2 : 16;
			if ((grown = realloc(offsets, cap * sizeof(*offsets))) == NULL)
				goto nomem;
			offsets = grown;
			if ((grown = realloc(sizes, cap * sizeof(*sizes))) == NULL)
				goto nomem;
			sizes = grown;
		}
		if (depth == 0) {
			offsets[0] = first_delta;
			sizes[0] = first_size;
			depth = 1;
			continue;
		}

		pack_hmemo_read(pm, base, &memo);
		if (!pack_is_delta(memo.type)) {
			objectinfo->ftype = memo.type;
			objectinfo->ofsbase = memo.data;
			objectinfo->basesize = memo.size;
			break;
		}
		if (depth >= PACK_MAX_DELTA_DEPTH)
			pack_corrupt("delta chain too long");
		offsets[depth] = memo.data;
		sizes[depth] = memo.size;
		depth++;
		if (memo.type == OBJ_OFS_DELTA)
			base = memo.base;
		else if (!pack_ref_base(memo.refsha, lookup, larg, &base,
		    objectinfo)) {
			free(offsets);
			free(sizes);
			return;
		}
	}

	/* One allocation, so that callers' free(objectinfo->deltas) frees both */
	objectinfo->deltas = malloc(sizeof(unsigned long) * 2 * depth);
	if (objectinfo->deltas == NULL)
		goto nomem;
	memcpy(objectinfo->deltas, offsets, sizeof(unsigned long) * depth);
	objectinfo->deltasizes = objectinfo->deltas + depth;
	memcpy(objectinfo->deltasizes, sizes, sizeof(unsigned long) * depth);
	objectinfo->ndeltas = depth;

	free(offsets);
	free(sizes);
	return;
nomem:
	fprintf(stderr, "Unable to allocate memory\n");
	common_exit(ENOMEM);
}

/*
 * A REF_DELTA's base is found with lookup, in the same pack. If lookup
 * does not know it, objectinfo->missing_base is set and the chain is not
 * walked. index-pack resolves such an object once it knows the base.
 */
static void
pack_object_header(const struct pack_map *pm, unsigned long offset,
    struct objectinfo *objectinfo, SHA1_CTX *packctx,
    pack_ref_lookup *lookup, void *larg)
{
	unsigned char refsha[HASH_BIN_SIZE];
	unsigned long base = 0, hdrsize = 0, pos = offset;
	unsigned type;

	if (!pack_map_need(pm, offset + 1))
		pack_corrupt("bad object offset");

	objectinfo->pack = pm;
	objectinfo->offset = offset;
	objectinfo->deltas = NULL;
	objectinfo->deltasizes = NULL;
	objectinfo->ndeltas = 0;
	objectinfo->missing_base = 0;
	objectinfo->used = pack_read_type_size(pm, &pos, &type,
	    &objectinfo->psize, packctx, &objectinfo->crc);
	objectinfo->ptype = type;

	if (!pack_is_delta(type)) {
		objectinfo->ftype = type;
		return;
	}

	if (type == OBJ_OFS_DELTA)
		base = pack_read_ofs_base(pm, &pos, offset, &hdrsize, packctx,
		    &objectinfo->crc);
	else {
		pack_read_ref_base(pm, &pos, refsha, packctx, &objectinfo->crc);
		hdrsize = HASH_BIN_SIZE;
	}
	objectinfo->ofshdrsize = hdrsize;
	if (type == OBJ_REF_DELTA &&
	    !pack_ref_base(refsha, lookup, larg, &base, objectinfo))
		return;
	pack_walk_delta_chain(pm, base, offset + objectinfo->used + hdrsize,
	    objectinfo->psize, lookup, larg, objectinfo);
}

/* Return sha's pack offset from a v2 index, or -1. Reads are checked */
static off_t
pack_find_sha_offset(unsigned char *sha, unsigned char *idxmap, size_t idxsize)
{
	const unsigned char *names;
	size_t idx_offset, large_table, nelements;
	uint32_t off32;
	uint64_t off64;
	int found;

	if (idxsize < 8 + PACK_IDX_FANOUT_SIZE + 40 ||
	    memcmp(idxmap, "\xff\x74\x4f\x63", 4)) {
		fprintf(stderr, "Header signature does not match index version 2.\n");
		common_exit(128);
	}
	if (idxmap[7] != 2 || idxmap[4] || idxmap[5] || idxmap[6]) {
		fprintf(stderr, "opengit currently only supports version 2. Exiting.\n");
		common_exit(128);
	}
	idx_offset = 8;

	// The fan-out table's last count is the number of objects
	nelements = pack_idx_fanout(idxmap, 255);
	// Names, CRCs and offsets, then the two checksums, must all be there
	if (nelements >
	    (idxsize - idx_offset - PACK_IDX_FANOUT_SIZE - 40) / 28) {
		fprintf(stderr, "fatal: index file is too small\n");
		common_exit(128);
	}
	// Move to the object names, sorted, HASH_BIN_SIZE bytes each
	idx_offset += PACK_IDX_FANOUT_SIZE;
	names = idxmap + idx_offset;

	/* Binary search within the fan-out range */
	{
		size_t lo, hi, mid;
		int cmp;

		lo = (sha[0] == 0) ? 0 : pack_idx_fanout(idxmap, sha[0] - 1);
		hi = pack_idx_fanout(idxmap, sha[0]);
		if (hi > nelements)
			hi = nelements;
		found = -1;
		while (lo < hi) {
			mid = lo + ((hi - lo) / 2);
			cmp = memcmp(names + (mid * HASH_BIN_SIZE), sha,
			    HASH_BIN_SIZE);
			if (cmp == 0) {
				found = mid;
				break;
			}
			if (cmp < 0)
				lo = mid + 1;
			else
				hi = mid;
		}
	}

	if (found == -1)
		return (-1);

	// Skip the names and the CRCs to the 32-bit offsets
	idx_offset += (nelements * HASH_BIN_SIZE) + (nelements * 4);
	off32 = be32dec(idxmap + idx_offset + ((size_t)found * 4));
	if (!(off32 & 0x80000000))
		return ((off_t)off32);

	/* A large offset: an index into the 64-bit offset table */
	large_table = idx_offset + (nelements * 4);
	off32 &= 0x7fffffff;
	if (large_table + (((size_t)off32 + 1) * 8) > idxsize - 40) {
		fprintf(stderr, "fatal: index file is corrupt (large offset)\n");
		common_exit(128);
	}
	memcpy(&off64, idxmap + large_table + ((size_t)off32 * 8), 8);
	off64 = be64toh(off64);
	if (off64 > INT64_MAX) {
		fprintf(stderr, "fatal: index file is corrupt (large offset)\n");
		common_exit(128);
	}
	return ((off_t)off64);
}

/*
 * Provides a generic way to parse loose content
 * After getting the correct packfile fd and information, it will pass on
 * this information to 'packhandler' to be handled per the specific needs.
 * This is done because multiple functions will parse pack file data.
 */
void
pack_content_handler(char *sha, packhandler packhandler, void *parg)
{
	struct pack_cache *pc;
	off_t offset;
	struct objectinfo objectinfo;

	// Not strictly required, but needed to suppress a warning
	bzero(&objectinfo, sizeof(struct objectinfo));

	/* The pack stays open: see pack_cache */
	offset = pack_lookup(sha, &pc);
	if (offset == -1) {
		fprintf(stderr, "fatal: ogit: Cannot retrieve %s\n", sha);
		common_exit(128);
	}
	/* Also resolves the delta chain, see pack_object_header */
	pack_object_header(pc->map, offset, &objectinfo, NULL,
	    pack_cache_ref_lookup, pc);
	if (objectinfo.missing_base) {
		char base[41];

		sha_bin_to_str(objectinfo.missing_sha, base);
		base[40] = '\0';
		fprintf(stderr, "fatal: corrupt pack: delta base %s is not in "
		    "the pack: %s\n", base, pc->idxpath);
		common_exit(128);
	}

	packhandler(&objectinfo, parg);
}

/*
 * Description: Captures the buffer from a pack, stores content is a
 * decompressed_object struct. Handler for pack_object_handler
 * Arguments: pargs is a pointer to a decompressed_object
 */
void
pack_buffer_cb(struct objectinfo *objectinfo, void *pargs)
{
	struct decompressed_object *decompressed_object = pargs;

	if (!pack_is_delta(objectinfo->ptype))
		pack_inflate_alloc(objectinfo->pack,
		    objectinfo->offset + objectinfo->used, NULL, NULL,
		    decompressed_object, objectinfo->psize);
	else {
		pack_delta_content(objectinfo, NULL);
		free(objectinfo->deltas);
		decompressed_object->data = objectinfo->data;
		decompressed_object->size = objectinfo->isize;
	}
}
