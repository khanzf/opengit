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
#include <sys/mman.h>
#include <dirent.h>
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

/*
 * This function is a wrapper for write(1) and also updates
 * a SHA context the data
 */
ssize_t
sha_write(int fd, const void *buf, size_t nbytes, SHA1_CTX *idxctx)
{
	SHA1_Update(idxctx, buf, nbytes);
	return (write(fd, buf, nbytes));
}

void
write_pack_cb(int packfd, struct objectinfo *objectinfo, void *pargs)
{
	struct writer_args *writer_args = pargs;
	if (objectinfo->ptype != OBJ_OFS_DELTA) {
		lseek(packfd, objectinfo->offset + objectinfo->used, SEEK_SET);
		deflate_caller_sized(packfd, NULL, NULL, write_cb, writer_args,
		    objectinfo->psize);
	}
	else {
		pack_delta_content(packfd, objectinfo, NULL);
		write(writer_args->fd, objectinfo->data, objectinfo->isize);
		free(objectinfo->data);
		free(objectinfo->deltas);
	}
}

void
get_type_pack_cb(int packfd, struct objectinfo *objectinfo, void *pargs)
{
	uint8_t *type = pargs;
	*type = objectinfo->ftype;
}


int
read_sha_update(void *buf, size_t count, void *arg)
{
	if (!arg)
		return (1);
	SHA1_CTX *context = arg;
	SHA1_Update(context, buf, count);

	return (0);
}

int
sortindexentry(const void *a, const void *b)
{
	struct index_entry *x = (struct index_entry *)a;
	struct index_entry *y = (struct index_entry *)b;
	return (memcmp(x->digest, y->digest, 20));
}

unsigned long
readvint(unsigned char **datap, unsigned char *top)
{
	unsigned char *data = *datap;
	unsigned long opcode, size = 0;
	int i = 0;

	while (data < top && i < 64) {
		opcode = *data++;
		size |= (opcode & 0x7f) << i;
		i += 7;
		if (!(opcode & BIT(7)))
			break;
	}
	*datap = data;
	return (size);
}

static void
applypatch_corrupt(const char *what)
{
	fprintf(stderr, "fatal: corrupt delta in pack file: %s\n", what);
	exit(128);
}

/*
 * Applies a delta to base, the result goes in objectinfo->data. Every read
 * from the delta and every write to the result is bounds checked, as the
 * pack comes from the remote.
 */
void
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
		applypatch_corrupt("base size does not match");

	size = readvint(&data, top);

	objectinfo->data = malloc(size > 0 ? size : 1);
	if (objectinfo->data == NULL) {
		fprintf(stderr, "Unable to allocate memory\n");
		exit(ENOMEM);
	}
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
						applypatch_corrupt("truncated copy");
					cp_off |= (unsigned long)*data++ << (bit * 8);
				}
			}

			/* Length to copy: bits 4-6 */
			for (bit = 0; bit < 3; bit++) {
				if (opcode & BIT(bit + 4)) {
					if (data >= top)
						applypatch_corrupt("truncated copy");
					cp_size |= (unsigned long)*data++ << (bit * 8);
				}
			}

			if (cp_size == 0)
				cp_size = 0x10000;

			if (cp_off > base->size || cp_size > base->size - cp_off)
				applypatch_corrupt("copy outside the base object");
			if (cp_size > (unsigned long)(outend - out))
				applypatch_corrupt("copy past the end of the result");
			memcpy(out, (char *) base->data + cp_off, cp_size);
			out += cp_size;
		} else if (opcode) {
			if (opcode > (unsigned long)(top - data))
				applypatch_corrupt("truncated insert");
			if (opcode > (unsigned long)(outend - out))
				applypatch_corrupt("insert past the end of the result");
			memcpy(out, data, opcode);
			out += opcode;
			data += opcode;
		} else
			applypatch_corrupt("unexpected opcode 0x00");
	}

	if (out != outend)
		applypatch_corrupt("result size does not match");
}

/*
 * Identifies the header information of each object in the pack file.
 * If will identify the following:
 * - The object type in objectinfo.ptype
 * - If its an OBJ_OFS_DELTA:
 *   - The real objectype in objectinfo.ftype
 *   - The delta offsets to reconstruct the object
 * - The start of the objects offset (not the header)
 */

int
pack_get_object_meta(int packfd, int offset, struct packfileinfo *packfileinfo,
    struct index_entry *index_entry,
    SHA1_CTX *packctx, SHA1_CTX *idxctx)
{
	int x;
	struct objectinfo objectinfo;
	struct index_generate_arg index_generate_arg;
	char hdr[32];
	int hdrlen;
//	Bytef tmpref[2];
	struct two_darg two_darg;

	for (x = 0; x < packfileinfo->nobjects; x++) {
		objectinfo.crc = 0x00;
		lseek(packfd, offset, SEEK_SET);
		pack_object_header(packfd, offset, &objectinfo, packctx);

		switch (objectinfo.ptype) {
		case OBJ_REF_DELTA:
			fprintf(stderr, "OBJ_REF_DELTA: currently not implemented. Exiting.\n");
			exit(128);
//			offset += objectinfo.used;
//			lseek(packfd, offset, SEEK_SET);
//			buf_read(packfd, tmpref, 2, read_sha_update, packctx);
//			objectinfo.crc = crc32(objectinfo.crc, tmpref, 2);
//			buf_read(packfd, index_entry[x].digest, 20,
//			    read_sha_update, packctx);
//			offset += 22; /* 20 bytes + 2 for the header */
//			break;
		case OBJ_OFS_DELTA:
			SHA1_Init(&index_generate_arg.shactx);
			pack_delta_content(packfd, &objectinfo, packctx);
			hdrlen = snprintf(hdr, sizeof(hdr), "%s %lu",
			    object_type_name(objectinfo.ftype),
			    objectinfo.isize) + 1;
			SHA1_Update(&index_generate_arg.shactx, hdr, hdrlen);
			SHA1_Update(&index_generate_arg.shactx,
			    objectinfo.data, objectinfo.isize);
			SHA1_Final(index_entry[x].digest,
			    &index_generate_arg.shactx);
			/* The next two are allocated in pack_delta_content */
			free(objectinfo.data);
			free(objectinfo.deltas);

			offset = objectinfo.offset + objectinfo.used +
			    objectinfo.ofshdrsize + objectinfo.deflated_size;
			break;
		case OBJ_COMMIT:
		case OBJ_TREE:
		case OBJ_BLOB:
		case OBJ_TAG:
		default:
			offset += objectinfo.used;
			lseek(packfd, offset, SEEK_SET);
			index_generate_arg.bytes = 0;
			SHA1_Init(&index_generate_arg.shactx);

			hdrlen = snprintf(hdr, sizeof(hdr), "%s %lu",
			    object_type_name(objectinfo.ftype),
			    objectinfo.psize) + 1;
			SHA1_Update(&index_generate_arg.shactx, hdr, hdrlen);
			two_darg.crc = &objectinfo.crc;
			two_darg.sha = packctx;
			deflate_caller_sized(packfd, zlib_update_crc_sha, &two_darg,
			    pack_get_index_bytes_cb, &index_generate_arg,
			    objectinfo.psize);

			SHA1_Final(index_entry[x].digest,
			    &index_generate_arg.shactx);
			offset += index_generate_arg.bytes;
			break;
		}

		index_entry[x].crc = objectinfo.crc;
		index_entry[x].offset = objectinfo.offset;
	}

	return (offset);
}

/*
 * Writes the header of the index file.
 */
inline void
write_index_header(int idxfd, SHA1_CTX *idxctx)
{
	sha_write(idxfd, "\377tOc", 4, idxctx);
	sha_write(idxfd, "\x00\x00\x00\x02", 4, idxctx);
}

inline void
write_hash_count(int idxfd, struct packfileinfo *packfileinfo,
    struct index_entry *index_entry, SHA1_CTX *idxctx)
{
	int hashnum;
	int reversed;
	int x;

	hashnum = 0;

	/*
	 * Fan-out table: entry x is the number of objects whose first
	 * digest byte is <= x. Never read past the last index entry.
	 */
	for (x=0;x<256;x++) {
		while (hashnum < packfileinfo->nobjects &&
		    index_entry[hashnum].digest[0] == x)
			hashnum++;
		reversed = htonl(hashnum);
		sha_write(idxfd, &reversed, 4, idxctx);
	}
}

inline void
write_hashes(int idxfd, struct packfileinfo *packfileinfo,
    struct index_entry *index_entry, SHA1_CTX *idxctx)
{
	int x;

	for (x=0;x<packfileinfo->nobjects; x++)
		sha_write(idxfd, index_entry[x].digest, 20, idxctx);
}

inline void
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

inline void
write_32bit_table(int idxfd, struct packfileinfo *packfileinfo,
    struct index_entry *index_entry, SHA1_CTX *idxctx)
{
	uint64_t offsettmp;
	int x;

	for (x = 0; x < packfileinfo->nobjects; x++) {
		offsettmp = htonl(index_entry[x].offset);
		sha_write(idxfd, &offsettmp, 4, idxctx);
	}
}

inline void
write_checksums(int idxfd, struct packfileinfo *packfileinfo, SHA1_CTX *idxctx)
{
	sha_write(idxfd, packfileinfo->sha, 20, idxctx);
	SHA1_Final(packfileinfo->ctx, idxctx);
	sha_write(idxfd, packfileinfo->ctx, 20, idxctx);
}

/*
 * Builds the idx file, combines the functions above.
 */
void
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
	/* Currently does not write large files */
	/* Write the SHA1 checksum of the corresponding packfile */
	write_checksums(idxfd, packfileinfo, idxctx);
}

/*
 * Delta base cache. A deltified object is built by inflating its chain's
 * base and applying each delta in turn; objects in the same chain share
 * that work, so the results (base, each intermediate and the final object)
 * are kept, keyed by the pack and the offset of their data. Like git's
 * core.deltaBaseCacheLimit, the cache holds at most 96 MiB, dropping the
 * least recently used entries first. Packs are told apart by device,
 * inode, size and modification time, as their descriptors get reused.
 */
#ifndef DCACHE_LIMIT
#define DCACHE_LIMIT	(96UL * 1024 * 1024)
#endif
#define DCACHE_BUCKETS	4096

struct dcache_pack {
	dev_t		 dev;
	ino_t		 ino;
	off_t		 size;
	struct timespec	 mtime;
};

struct dcache_entry {
	struct dcache_pack		 pack;
	unsigned long			 offset;
	unsigned char			*data;
	unsigned long			 size;
	unsigned long			 deflated_size;
	struct dcache_entry		*hnext;
	TAILQ_ENTRY(dcache_entry)	 lru;
};

static struct dcache_entry *dcache[DCACHE_BUCKETS];
static TAILQ_HEAD(dcache_lru_head, dcache_entry) dcache_lru = TAILQ_HEAD_INITIALIZER(dcache_lru);
static unsigned long dcache_bytes;

static bool
dcache_pack_id(int packfd, struct dcache_pack *pack)
{
	struct stat sb;

	if (fstat(packfd, &sb) != 0)
		return (false);
	pack->dev = sb.st_dev;
	pack->ino = sb.st_ino;
	pack->size = sb.st_size;
	pack->mtime = sb.st_mtim;
	return (true);
}

static bool
dcache_same_pack(const struct dcache_pack *a, const struct dcache_pack *b)
{
	return (a->dev == b->dev && a->ino == b->ino && a->size == b->size &&
	    a->mtime.tv_sec == b->mtime.tv_sec &&
	    a->mtime.tv_nsec == b->mtime.tv_nsec);
}

static unsigned
dcache_hash(const struct dcache_pack *pack, unsigned long offset)
{
	return ((unsigned)(((unsigned long)pack->ino * 31 + offset) *
	    2654435761UL) % DCACHE_BUCKETS);
}

static struct dcache_entry **
dcache_find(const struct dcache_pack *pack, unsigned long offset)
{
	struct dcache_entry **ep;

	for (ep = &dcache[dcache_hash(pack, offset)]; *ep; ep = &(*ep)->hnext)
		if ((*ep)->offset == offset && dcache_same_pack(&(*ep)->pack, pack))
			return (ep);
	return (NULL);
}

static void
dcache_remove(struct dcache_entry **ep)
{
	struct dcache_entry *e = *ep;

	*ep = e->hnext;
	TAILQ_REMOVE(&dcache_lru, e, lru);
	dcache_bytes -= e->size;
	free(e->data);
	free(e);
}

/* On a hit, obj gets a copy of the cached object, for the caller to free */
static bool
dcache_get(const struct dcache_pack *pack, unsigned long offset,
    struct decompressed_object *obj)
{
	struct dcache_entry **ep, *e;

	ep = dcache_find(pack, offset);
	if (ep == NULL)
		return (false);
	e = *ep;
	obj->data = malloc(e->size > 0 ? e->size : 1);
	if (obj->data == NULL) {
		fprintf(stderr, "Unable to allocate memory\n");
		exit(ENOMEM);
	}
	memcpy(obj->data, e->data, e->size);
	obj->size = e->size;
	obj->deflated_size = e->deflated_size;
	TAILQ_REMOVE(&dcache_lru, e, lru);
	TAILQ_INSERT_HEAD(&dcache_lru, e, lru);
	return (true);
}

/* Caches a copy of obj */
static void
dcache_put(const struct dcache_pack *pack, unsigned long offset,
    const struct decompressed_object *obj)
{
	struct dcache_entry **ep, *e;
	unsigned h;

	if (obj->size > DCACHE_LIMIT / 4)
		return;		/* Would push out too much else */
	if ((ep = dcache_find(pack, offset)) != NULL)
		dcache_remove(ep);
	while (dcache_bytes + obj->size > DCACHE_LIMIT &&
	    !TAILQ_EMPTY(&dcache_lru)) {
		e = TAILQ_LAST(&dcache_lru, dcache_lru_head);
		dcache_remove(dcache_find(&e->pack, e->offset));
	}

	e = malloc(sizeof(*e));
	if (e == NULL || (e->data = malloc(obj->size > 0 ? obj->size : 1)) == NULL) {
		free(e);
		return;		/* Only a cache */
	}
	memcpy(e->data, obj->data, obj->size);
	e->pack = *pack;
	e->offset = offset;
	e->size = obj->size;
	e->deflated_size = obj->deflated_size;
	h = dcache_hash(pack, offset);
	e->hnext = dcache[h];
	dcache[h] = e;
	TAILQ_INSERT_HEAD(&dcache_lru, e, lru);
	dcache_bytes += e->size;
}

/*
 * This function reassembles an OBJ_OFS_DELTA object. It requires that the
 * objectinfo variable has already passed through pack_object_header.
 * It starts from the object nearest the end of the chain that is in the
 * delta base cache, or else by inflating the base object. Then, it loops
 * through each remaining delta by offset, inflates the contents and applies
 * the patch.
 *
 * Note: This is a memory-extensive function, as it requires a copy of the base
 * object and fully patched object in memory at once and I cannot think of any
 * way to only have one object in memory at once.
 *
 * This function also calculates the crc32 value. The code is not as clean as
 * it should be, but this is the best approach I had without using a file-scope
 * variable, which is GPL git's approach.
 */
void
pack_delta_content(int packfd, struct objectinfo *objectinfo, SHA1_CTX *packctx)
{
	struct decompressed_object base_object, delta_object;
	struct dcache_pack pack;
	bool cacheable;
	int q, start = -1;

	base_object.data = NULL;
	base_object.size = 0;
	base_object.deflated_size = 0;

	/*
	 * Prevent a potential condition where this
	 * value is assigned without being used.
	 */
	delta_object.deflated_size = 0;

	/*
	 * Start from the cached object nearest the end of the chain. With a
	 * packctx (index-pack) the object's own delta must still be read, as
	 * it goes into the crc32 and SHA.
	 */
	cacheable = dcache_pack_id(packfd, &pack);
	for (q = (packctx ? 1 : 0); cacheable && q < objectinfo->ndeltas; q++) {
		if (dcache_get(&pack, objectinfo->deltas[q], &base_object)) {
			start = q;
			break;
		}
	}
	if (start == 0) {
		objectinfo->data = base_object.data;
		objectinfo->isize = base_object.size;
		objectinfo->deflated_size = base_object.deflated_size;
		return;
	}

	if (start == -1) {
		if (!cacheable ||
		    !dcache_get(&pack, objectinfo->ofsbase, &base_object)) {
			lseek(packfd, objectinfo->ofsbase, SEEK_SET);
			deflate_caller_sized(packfd, NULL, NULL, buffer_cb,
			    &base_object, objectinfo->basesize);
			if (cacheable)
				dcache_put(&pack, objectinfo->ofsbase, &base_object);
		}
		q = objectinfo->ndeltas - 1;
	} else
		q = start - 1;
	objectinfo->deflated_size = base_object.deflated_size;

	for (;q>=0;q--) {
		lseek(packfd, objectinfo->deltas[q], SEEK_SET);

		delta_object.data = NULL;
		delta_object.size = 0;
		delta_object.deflated_size = 0;
		/* Only calculate the crc32 for the first iteration */
		if (q == 0) {
			struct two_darg two_darg;
			two_darg.crc =  &objectinfo->crc;
			two_darg.sha = packctx;
			deflate_caller_sized(packfd, zlib_update_crc_sha, &two_darg,
			    buffer_cb, &delta_object, objectinfo->deltasizes[q]);
		}
		else
			deflate_caller_sized(packfd, NULL, NULL, buffer_cb,
			    &delta_object, objectinfo->deltasizes[q]);


		applypatch(&base_object, &delta_object, objectinfo);
		free(base_object.data);
		free(delta_object.data);
		base_object.data = objectinfo->data;
		base_object.size = objectinfo->isize;
		base_object.deflated_size = delta_object.deflated_size;
		if (cacheable)
			dcache_put(&pack, objectinfo->deltas[q], &base_object);
	}

	/*
	 * This instance of deflated_size is the 0th in the list which
	 * means it is the deflated_size of the current OBJ_OFS_DELTA,
	 * not of the parent deltas.
	 */
	objectinfo->deflated_size = delta_object.deflated_size;

}

/* Used by index-pack to compute SHA and get offset bytes */
unsigned char *
pack_get_index_bytes_cb(unsigned char *buf, int size, int deflated_bytes, void *arg)
{
	struct index_generate_arg *index_generate_arg = arg;
	SHA1_Update(&index_generate_arg->shactx, buf, size);
	index_generate_arg->bytes += deflated_bytes;
	return (buf);
}

/*
 * Packs opened by object lookups. Each .idx stays mapped and each .pack
 * open for the life of the process, so reading an object no longer scans
 * the pack directory, maps the index and opens and checks the pack again.
 * A lookup that finds nothing rescans the directory once for packs added
 * since (clone and index-pack create them while running).
 */
struct pack_cache {
	char		 idxpath[PATH_MAX];
	unsigned char	*idxmap;
	size_t		 idxsize;
	int		 packfd;
	off_t		 packsize;
};

static struct pack_cache *pack_cache;
static int pack_cache_count;
static char pack_cache_dir[PATH_MAX];

static bool
pack_cache_has(const char *idxpath)
{
	for (int i = 0; i < pack_cache_count; i++)
		if (strcmp(pack_cache[i].idxpath, idxpath) == 0)
			return (true);
	return (false);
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
	if (fstat(fd, &sb) != 0 || sb.st_size < 8 + (off_t)sizeof(struct fan)) {
		close(fd);
		return (false);
	}
	pc->idxsize = sb.st_size;
	pc->idxmap = mmap(NULL, pc->idxsize, PROT_READ, MAP_PRIVATE, fd, 0);
	close(fd);
	if (pc->idxmap == MAP_FAILED) {
		fprintf(stderr, "mmap(2) error on %s, exiting.\n", idxpath);
		exit(128);
	}

	/*
	 * Header, fan-out, then 20-byte names, 4-byte CRCs, 4-byte offsets
	 * and two 20-byte checksums: the file must hold all of them.
	 */
	nobjects = ntohl(((struct fan *)(pc->idxmap + 8))->count[255]);
	if (pc->idxsize < 8 + sizeof(struct fan) + nobjects * 28 + 40) {
		fprintf(stderr, "error: index file %s is too small\n", idxpath);
		munmap(pc->idxmap, pc->idxsize);
		return (false);
	}

	/* A .idx without its .pack is ignored, as git does */
	strlcpy(packpath, idxpath, sizeof(packpath));
	strlcpy(packpath + strlen(packpath) - 4, ".pack", 6);
	pc->packfd = open(packpath, O_RDONLY | O_CLOEXEC);
	if (pc->packfd == -1) {
		munmap(pc->idxmap, pc->idxsize);
		return (false);
	}
	/* Checks the header once, not on every read */
	pack_parse_header(pc->packfd, &packfileinfo, NULL);
	if (fstat(pc->packfd, &sb) != 0) {
		close(pc->packfd);
		munmap(pc->idxmap, pc->idxsize);
		return (false);
	}
	pc->packsize = sb.st_size;

	strlcpy(pc->idxpath, idxpath, sizeof(pc->idxpath));
	return (true);
}

static void
pack_cache_flush(void)
{
	for (int i = 0; i < pack_cache_count; i++) {
		munmap(pack_cache[i].idxmap, pack_cache[i].idxsize);
		close(pack_cache[i].packfd);
	}
	free(pack_cache);
	pack_cache = NULL;
	pack_cache_count = 0;
}

/* Drops the cache if dotgitpath now names a different repository */
static void
pack_cache_check_repo(void)
{
	char packdir[PATH_MAX];

	snprintf(packdir, sizeof(packdir), "%s/objects/pack", dotgitpath);
	if (strcmp(packdir, pack_cache_dir) != 0) {
		pack_cache_flush();
		strlcpy(pack_cache_dir, packdir, sizeof(pack_cache_dir));
	}
}

/* Adds the packs in objects/pack that are not cached yet */
static void
pack_cache_scan(void)
{
	char packdir[PATH_MAX], idxpath[PATH_MAX];
	struct pack_cache pc, *n;
	struct dirent *dir;
	char *file_ext;
	DIR *d;

	pack_cache_check_repo();
	strlcpy(packdir, pack_cache_dir, sizeof(packdir));

	d = opendir(packdir);
	if (d == NULL)
		return;
	while ((dir = readdir(d)) != NULL) {
		file_ext = strrchr(dir->d_name, '.');
		if (!file_ext || strcmp(file_ext, ".idx"))
			continue;
		if (snprintf(idxpath, sizeof(idxpath), "%s/%s", packdir,
		    dir->d_name) >= (int)sizeof(idxpath))
			continue;
		if (pack_cache_has(idxpath) || !pack_cache_open(idxpath, &pc))
			continue;

		n = realloc(pack_cache, sizeof(*pack_cache) * (pack_cache_count + 1));
		if (n == NULL) {
			fprintf(stderr, "Unable to allocate memory\n");
			exit(ENOMEM);
		}
		pack_cache = n;
		pack_cache[pack_cache_count++] = pc;
	}
	closedir(d);
}

/* Finds sha in the cached packs; returns its offset or -1 */
static off_t
pack_cache_find(const uint8_t *sha_bin, struct pack_cache **found)
{
	off_t offset;

	for (int i = 0; i < pack_cache_count; i++) {
		offset = pack_find_sha_offset((unsigned char *)sha_bin,
		    pack_cache[i].idxmap, pack_cache[i].idxsize);
		if (offset != -1) {
			/* Between the 12-byte header and the 20-byte trailer */
			if (offset < 12 || offset > pack_cache[i].packsize - 20 - 2) {
				fprintf(stderr, "fatal: index points outside its "
				    "pack: %s\n", pack_cache[i].idxpath);
				exit(128);
			}
			*found = &pack_cache[i];
			return (offset);
		}
	}
	return (-1);
}

/* Offset of an object and the pack holding it, or -1 if it is not packed */
static off_t
pack_lookup(const char *sha_str, struct pack_cache **found)
{
	uint8_t sha_bin[20];
	off_t offset;

	if (!sha_hex_valid(sha_str))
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

int
pack_parse_header(int packfd, struct packfileinfo *packfileinfo, SHA1_CTX *packctx)
{
	uint32_t version;
	uint32_t nobjects;
	unsigned char buf[4];
	struct stat sb;

	if (buf_read(packfd, buf, 4, read_sha_update, packctx) != 4 ||
	    memcmp(buf, "PACK", 4)) {
		fprintf(stderr, "error: bad object header. Git repository may be corrupt.\n");
		exit(128);
	}

	if (buf_read(packfd, &version, 4, read_sha_update, packctx) != 4) {
		fprintf(stderr, "fatal: pack file truncated\n");
		exit(128);
	}
	packfileinfo->version = ntohl(version);
	if (packfileinfo->version != 2) {
		fprintf(stderr, "error: unsupported version: %d\n",
		    packfileinfo->version);
		exit(128);
	}

	if (buf_read(packfd, &nobjects, 4, read_sha_update, packctx) != 4) {
		fprintf(stderr, "fatal: pack file truncated\n");
		exit(128);
	}
	nobjects = ntohl(nobjects);
	/*
	 * The count comes from the pack and sizes allocations: each object
	 * takes at least 2 bytes between the 12-byte header and the 20-byte
	 * trailer, so a larger count is a lie.
	 */
	if (fstat(packfd, &sb) != 0 || nobjects > INT_MAX ||
	    (off_t)nobjects > (sb.st_size >= 32 ? (sb.st_size - 32) / 2 : 0)) {
		fprintf(stderr, "fatal: pack claims more objects than it can hold\n");
		exit(128);
	}
	packfileinfo->nobjects = nobjects;

	/* This hardcoded value is because we read 4*3 bytes from the header */
	return (12);
}

/*
 * Reads every object of a pack to build its index entries, as clone and
 * index-pack do, and checks the pack against its trailing checksum. The
 * index ogit writes holds 32-bit offsets only, so larger packs are refused.
 * The caller frees the result.
 */
struct index_entry *
pack_index_objects(int packfd, struct packfileinfo *packfileinfo,
    SHA1_CTX *packctx, SHA1_CTX *idxctx)
{
	struct index_entry *index_entry;
	unsigned char trailer[20];
	struct stat sb;
	int offset;

	if (fstat(packfd, &sb) != 0) {
		fprintf(stderr, "fatal: cannot stat pack file: %s\n",
		    strerror(errno));
		exit(128);
	}
	if (sb.st_size > INT_MAX) {
		fprintf(stderr, "fatal: ogit does not support packs larger than "
		    "2 GiB yet\n");
		exit(128);
	}
	if (sb.st_size < 32) {
		fprintf(stderr, "fatal: pack file truncated\n");
		exit(128);
	}

	offset = pack_parse_header(packfd, packfileinfo, packctx);
	index_entry = calloc(packfileinfo->nobjects > 0 ?
	    packfileinfo->nobjects : 1, sizeof(struct index_entry));
	if (index_entry == NULL) {
		fprintf(stderr, "Unable to allocate memory\n");
		exit(ENOMEM);
	}
	offset = pack_get_object_meta(packfd, offset, packfileinfo, index_entry,
	    packctx, idxctx);
	SHA1_Final(packfileinfo->sha, packctx);

	/* The objects end where the trailer starts, and nothing follows it */
	if ((off_t)offset + 20 != sb.st_size ||
	    pread(packfd, trailer, 20, offset) != 20 ||
	    memcmp(trailer, packfileinfo->sha, 20) != 0) {
		fprintf(stderr, "fatal: pack is corrupted (SHA1 mismatch)\n");
		exit(128);
	}
	return (index_entry);
}

/*
 * The function pack_object_header checks the object type of the current object.
 * If the type is not deltified, it will immediately return and the variable
 * objectinfo will contain the type as objectinfo->ftype. Additionally, we will
 * have the objectinfo->isize.
 *
 * If the object is deltified, it walks the chain of OBJ_OFS_DELTA objects to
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
	exit(128);
}

/* Reads one byte of an object header; a short read is a corrupt pack */
static uint8_t
pack_header_byte(int packfd, SHA1_CTX *packctx, uLong *crc)
{
	uint8_t c;

	if (buf_read(packfd, &c, 1, read_sha_update, packctx) != 1)
		pack_corrupt("truncated object header");
	if (crc != NULL)
		*crc = crc32(*crc, &c, 1);
	return (c);
}

/*
 * Reads a type and size header at the current position. Returns the number
 * of bytes it used. Types 0 and 5 are invalid, and OBJ_REF_DELTA is not
 * supported yet: both end the program rather than be misread.
 */
static unsigned long
pack_read_type_size(int packfd, unsigned *type, unsigned long *size,
    SHA1_CTX *packctx, uLong *crc)
{
	unsigned long used = 1;
	unsigned shift = 4;
	uint8_t c;

	c = pack_header_byte(packfd, packctx, crc);
	*type = (c >> 4) & 7;
	*size = c & 15;
	while (c & 0x80) {
		/* 60 bits of size is plenty: more would overflow the shift */
		if (shift > 56)
			pack_corrupt("object size too large");
		c = pack_header_byte(packfd, packctx, crc);
		*size += (unsigned long)(c & 0x7f) << shift;
		shift += 7;
		used++;
	}

	switch (*type) {
	case OBJ_COMMIT:
	case OBJ_TREE:
	case OBJ_BLOB:
	case OBJ_TAG:
	case OBJ_OFS_DELTA:
		break;
	case OBJ_REF_DELTA:
		fprintf(stderr, "fatal: ogit: OBJ_REF_DELTA objects are not "
		    "supported yet\n");
		exit(128);
	default:
		pack_corrupt("invalid object type");
	}
	return (used);
}

/*
 * Reads the negative offset of an OBJ_OFS_DELTA's base, for the object at
 * offset. The base must lie after the pack header and before the object.
 * Returns the base's offset; *hdrsize gets the bytes used.
 */
static unsigned long
pack_read_ofs_base(int packfd, unsigned long offset, unsigned long *hdrsize,
    SHA1_CTX *packctx, uLong *crc)
{
	unsigned long delta;
	uint8_t c;

	*hdrsize = 1;
	c = pack_header_byte(packfd, packctx, crc);
	delta = c & 0x7f;
	while (c & 0x80) {
		if (delta >= (ULONG_MAX >> 7) - 1)
			pack_corrupt("delta base offset too large");
		delta += 1;
		c = pack_header_byte(packfd, packctx, crc);
		delta = (delta << 7) + (c & 0x7f);
		(*hdrsize)++;
	}
	if (delta == 0 || offset < 12 || delta > offset - 12)
		pack_corrupt("delta base offset out of bounds");
	return (offset - delta);
}

/*
 * Headers already read, by pack and offset. Walking a delta chain reads the
 * header of every object down to the base, and index-pack walks the chain
 * of every delta in turn: re-reading them from the pack made a crafted pack
 * of long chains take time quadratic in its size. Only checked values are
 * stored. Packs are told apart as in the delta base cache.
 */
#define HMEMO_BUCKETS	65536
#define HMEMO_LIMIT	(1 << 20)	/* Entries; the table starts over then */

struct hmemo {
	struct dcache_pack	 pack;
	unsigned long		 offset;	/* Of the object header */
	unsigned		 type;
	unsigned long		 size;		/* Declared size */
	unsigned long		 data;		/* Where its data starts */
	unsigned long		 base;		/* OBJ_OFS_DELTA: base's offset */
	struct hmemo		*next;
};

static struct hmemo *hmemo[HMEMO_BUCKETS];
static size_t hmemo_count;

static unsigned
hmemo_hash(const struct dcache_pack *pack, unsigned long offset)
{
	return ((unsigned)((((unsigned long)pack->ino * 31 + offset) *
	    0x9E3779B97F4A7C15UL) >> 40) % HMEMO_BUCKETS);
}

static struct hmemo *
hmemo_find(const struct dcache_pack *pack, unsigned long offset)
{
	struct hmemo *m;

	for (m = hmemo[hmemo_hash(pack, offset)]; m; m = m->next)
		if (m->offset == offset && dcache_same_pack(&m->pack, pack))
			return (m);
	return (NULL);
}

static void
hmemo_flush(void)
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

/* Reads, checks and remembers the header at offset */
static struct hmemo *
hmemo_read(int packfd, const struct dcache_pack *pack, bool have_pack,
    unsigned long offset)
{
	static struct hmemo scratch;
	struct hmemo *m;
	unsigned long used, ofshdr = 0;

	if (have_pack && (m = hmemo_find(pack, offset)) != NULL)
		return (m);

	if (have_pack && hmemo_count >= HMEMO_LIMIT)
		hmemo_flush();
	m = have_pack ? malloc(sizeof(*m)) : &scratch;
	if (m == NULL) {
		fprintf(stderr, "Unable to allocate memory\n");
		exit(ENOMEM);
	}

	if (lseek(packfd, offset, SEEK_SET) == -1)
		pack_corrupt("bad delta base offset");
	used = pack_read_type_size(packfd, &m->type, &m->size, NULL, NULL);
	m->base = 0;
	if (m->type == OBJ_OFS_DELTA)
		m->base = pack_read_ofs_base(packfd, offset, &ofshdr, NULL, NULL);
	m->data = offset + used + ofshdr;
	m->offset = offset;

	if (have_pack) {
		unsigned h = hmemo_hash(pack, offset);

		m->pack = *pack;
		m->next = hmemo[h];
		hmemo[h] = m;
		hmemo_count++;
	}
	return (m);
}

/*
 * Walks an OBJ_OFS_DELTA chain from the base of the object whose own delta
 * data starts at first_delta. A loop, not recursion, so that a long chain
 * cannot exhaust the stack.
 */
static void
pack_walk_delta_chain(int packfd, unsigned long base, unsigned long first_delta,
    unsigned long first_size, struct objectinfo *objectinfo)
{
	unsigned long *offsets = NULL, *sizes = NULL, *grown;
	struct dcache_pack pack;
	struct hmemo *m;
	bool have_pack;
	int n = 0, cap = 0;

	have_pack = dcache_pack_id(packfd, &pack);

	for (;;) {
		if (n == cap) {
			cap = cap ? cap * 2 : 16;
			if ((grown = realloc(offsets, cap * sizeof(*offsets))) == NULL)
				goto nomem;
			offsets = grown;
			if ((grown = realloc(sizes, cap * sizeof(*sizes))) == NULL)
				goto nomem;
			sizes = grown;
		}
		if (n == 0) {
			offsets[0] = first_delta;
			sizes[0] = first_size;
			n = 1;
			continue;
		}

		m = hmemo_read(packfd, &pack, have_pack, base);
		if (m->type != OBJ_OFS_DELTA) {
			objectinfo->ftype = m->type;
			objectinfo->ofsbase = m->data;
			objectinfo->basesize = m->size;
			break;
		}
		if (n >= PACK_MAX_DELTA_DEPTH)
			pack_corrupt("delta chain too long");
		offsets[n] = m->data;
		sizes[n] = m->size;
		n++;
		base = m->base;
	}

	/* One allocation, so that callers' free(objectinfo->deltas) frees both */
	objectinfo->deltas = malloc(sizeof(unsigned long) * 2 * n);
	if (objectinfo->deltas == NULL)
		goto nomem;
	memcpy(objectinfo->deltas, offsets, sizeof(unsigned long) * n);
	objectinfo->deltasizes = objectinfo->deltas + n;
	memcpy(objectinfo->deltasizes, sizes, sizeof(unsigned long) * n);
	objectinfo->ndeltas = n;
	free(offsets);
	free(sizes);
	return;
nomem:
	fprintf(stderr, "Unable to allocate memory\n");
	exit(ENOMEM);
}

void
pack_object_header(int packfd, unsigned long offset,
    struct objectinfo *objectinfo, SHA1_CTX *packctx)
{
	unsigned type;

	if (lseek(packfd, offset, SEEK_SET) == -1)
		pack_corrupt("bad object offset");

	objectinfo->offset = offset;
	objectinfo->deltas = NULL;
	objectinfo->deltasizes = NULL;
	objectinfo->used = pack_read_type_size(packfd, &type, &objectinfo->psize,
	    packctx, &objectinfo->crc);
	objectinfo->ptype = type;

	if (objectinfo->ptype != OBJ_OFS_DELTA) {
		objectinfo->ftype = objectinfo->ptype;
		objectinfo->ndeltas = 0;
	}
	else {
		unsigned long base, ofshdrsize;

		base = pack_read_ofs_base(packfd, offset, &ofshdrsize, packctx,
		    &objectinfo->crc);
		objectinfo->ofshdrsize = ofshdrsize;
		pack_walk_delta_chain(packfd, base,
		    offset + objectinfo->used + ofshdrsize, objectinfo->psize,
		    objectinfo);
	}
}

/*
 * Returns the pack offset of sha from a version 2 index of idxsize bytes,
 * or -1 if it is not there. Offsets with the top bit set index the table
 * of 64-bit offsets that packs over 2 GiB use; every read is bounds checked.
 */
off_t
pack_find_sha_offset(unsigned char *sha, unsigned char *idxmap, size_t idxsize)
{
	struct fan *fans;
	struct entry *entries;
	struct offset *offsets;
	size_t idx_offset, large_table, nelements;
	uint32_t off32;
	uint64_t off64;
	int n;

	if (idxsize < 8 + sizeof(struct fan) + 40 ||
	    memcmp(idxmap, "\xff\x74\x4f\x63", 4)) {
		fprintf(stderr, "Header signature does not match index version 2.\n");
		exit(128);
	}
	if (idxmap[7] != 2 || idxmap[4] || idxmap[5] || idxmap[6]) {
		fprintf(stderr, "opengit currently only supports version 2. Exiting.\n");
		exit(128);
	}
	idx_offset = 8;

	// Get the fan table and capture last element
	fans = (struct fan *)(idxmap + idx_offset);
	nelements = ntohl(fans->count[255]);
	// Names, CRCs and offsets, then the two checksums, must all be there
	if (nelements > (idxsize - idx_offset - sizeof(struct fan) - 40) / 28) {
		fprintf(stderr, "fatal: index file is too small\n");
		exit(128);
	}
	// Move to SHA entries
	idx_offset += sizeof(struct fan);
	// Point to SHA entries
	entries = (struct entry *)(idxmap + idx_offset);

	/*
	 * The entries are sorted, and the fan-out table gives the range that
	 * starts with the same first byte: binary search within it.
	 */
	{
		size_t lo, hi, mid;
		int c;

		lo = (sha[0] == 0) ? 0 : ntohl(fans->count[sha[0] - 1]);
		hi = ntohl(fans->count[sha[0]]);
		if (hi > nelements)
			hi = nelements;
		n = -1;
		while (lo < hi) {
			mid = lo + (hi - lo) / 2;
			c = memcmp(entries[mid].sha, sha, 20);
			if (c == 0) {
				n = mid;
				break;
			}
			if (c < 0)
				lo = mid + 1;
			else
				hi = mid;
		}
	}

	if (n == -1)
		return (-1);

	// Skip the names and the CRCs to the 32-bit offsets
	idx_offset += (sizeof(struct entry) * nelements) + (nelements * 4);
	offsets = (struct offset *)(idxmap + idx_offset);
	off32 = ntohl(offsets[n].addr);
	if (!(off32 & 0x80000000))
		return ((off_t)off32);

	/* A large offset: an index into the 64-bit offset table */
	large_table = idx_offset + nelements * 4;
	off32 &= 0x7fffffff;
	if (large_table + ((size_t)off32 + 1) * 8 > idxsize - 40) {
		fprintf(stderr, "fatal: index file is corrupt (large offset)\n");
		exit(128);
	}
	memcpy(&off64, idxmap + large_table + (size_t)off32 * 8, 8);
	off64 = be64toh(off64);
	if (off64 > INT64_MAX) {
		fprintf(stderr, "fatal: index file is corrupt (large offset)\n");
		exit(128);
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
	int packfd;
	struct objectinfo objectinfo;

	// Not strictly required, but needed to suppress a warning
	bzero(&objectinfo, sizeof(struct objectinfo));

	/* The pack stays open: see pack_cache */
	offset = pack_lookup(sha, &pc);
	if (offset == -1) {
		fprintf(stderr, "fatal: ogit: Cannot retrieve %s\n", sha);
		exit(128);
	}
	packfd = pc->packfd;

	/* Also resolves the delta chain, see pack_object_header */
	pack_object_header(packfd, offset, &objectinfo, NULL);

	packhandler(packfd, &objectinfo, parg);
}

/*
 * Description: Captures the buffer from a pack, stores content is a
 * decompressed_object struct. Handler for pack_object_handler
 * Arguments: pargs is a pointer to a decompressed_object
 */
void
pack_buffer_cb(int packfd, struct objectinfo *objectinfo, void *pargs)
{
	struct decompressed_object *decompressed_object = pargs;

	if (objectinfo->ptype != OBJ_OFS_DELTA) {
		decompressed_object->size = 0;
		decompressed_object->data = NULL;
		decompressed_object->deflated_size = 0;
		lseek(packfd, objectinfo->offset + objectinfo->used, SEEK_SET);
		deflate_caller_sized(packfd, NULL, NULL, buffer_cb,
		    decompressed_object, objectinfo->psize);
	}
	else {
		pack_delta_content(packfd, objectinfo, NULL);
		free(objectinfo->deltas);
		decompressed_object->data = objectinfo->data;
		decompressed_object->size = objectinfo->isize;
	}
}
