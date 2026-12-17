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

#ifndef PACK_H
#define PACK_H

#include <sys/types.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <zlib.h>
#include "common.h"
#include "progress.h"
#include "zlib-handler.h"


/*
Header source Documentation/technical/multi-pack-index.txt
*/

/*
 * GPL git has at least 2 things called "index" in Git.
 * These are for files located in .git/objects/pack/[*].idx
*/

// idx file headers
struct offset {
	unsigned int	addr;
};

struct checksum {
	unsigned int	val;
};

struct entry {
	unsigned char	sha[HASH_BIN_SIZE];
};

struct fan {
	int		count[256];
};

// pack file headers
struct packfileinfo {
	int		version;
	int		nobjects;
	unsigned char	sha[HASH_BIN_SIZE];
	unsigned char	ctx[HASH_BIN_SIZE];
};

struct pack_map;

struct objectinfo {
	const struct pack_map *pack;	// The mapped pack it is read from
	unsigned long	offset;		// The object header from the file's start
	uLong		crc;

	unsigned long	psize;		// Size of the object content
	unsigned long	isize;		// Inflated size
	unsigned long	used;		// Bytes the header consumes
	unsigned int	ftype;		// Final type
	unsigned int	ptype;		// Pack type

	/* Values used by ofs_delta objects */
	unsigned long	deflated_size;
	unsigned long	ofsbase;	// Offset of object + object hdr
	unsigned long	ofshdrsize;	// The sizeof the ofs hdr 
	unsigned long	*deltas;	// Offset of deltas + delta hdrs
	unsigned long	*deltasizes;	// Their declared sizes, in the same block
	unsigned long	basesize;	// Declared size of the chain's base
	int		ndeltas;	// Number of deltas

	/* Set when a REF_DELTA base is not known yet: see pack_object_header */
	int		missing_base;
	unsigned char	missing_sha[HASH_BIN_SIZE];	// That base's SHA

	unsigned char	*data;		// Pointer to inflated data

};

/* Used to store object information when creating the index */
struct index_entry {
	off_t		offset;
	int		type;
	uLong		crc;
	unsigned char	digest[HASH_BIN_SIZE];
};

/* Used in the callback to get index information */
struct index_generate_arg {
	int		bytes;
	SHA1_CTX	shactx;
};

/*
 * A pack file that is still being written, by another thread. The writer
 * reports each write, so that it can be indexed as it arrives.
 */
struct pack_stream {
	pthread_mutex_t	 lock;
	pthread_cond_t	 cond;
	size_t		 written;	/* Bytes in the file so far */
	bool		 done;		/* Nothing more will be written */
	size_t		 seen;		/* What the reader last saw, its own */
};

/* Meters for indexing a pack: either may be NULL, for none */
struct pack_meters {
	struct progress	*received;	/* Objects, and the bytes read */
	struct progress	*resolved;	/* Deltas */
	size_t		 bytes_from;	/* Show bytes for a pack this big */
};

typedef void 	 packhandler(struct objectinfo *, void *);
/* Gives the offset of a REF_DELTA base in the same pack, or -1 */
typedef off_t	 pack_ref_lookup(const unsigned char *sha, void *arg);

/* OFS_DELTA and REF_DELTA objects are built from a base and a delta */
static inline int
pack_is_delta(unsigned int ptype)
{
	return (ptype == OBJ_OFS_DELTA || ptype == OBJ_REF_DELTA);
}

off_t		 pack_get_packfile_offset(char *sha_str, char *filename);
struct index_entry *pack_index_objects(int packfd, struct pack_stream *ps,
		     struct packfileinfo *packfileinfo, SHA1_CTX *packctx,
		     SHA1_CTX *idxctx, const struct pack_meters *meters);
void		 pack_stream_init(struct pack_stream *ps);
void		 pack_stream_wrote(struct pack_stream *ps, size_t nbytes);
void		 pack_stream_done(struct pack_stream *ps);
void		 pack_stream_destroy(struct pack_stream *ps);
void		 pack_delta_content(struct objectinfo *objectinfo, SHA1_CTX *packctx);
void		 pack_inflate_object(struct objectinfo *objectinfo,
		     inflated_handler inflated_handler, void *arg);
int		 pack_mkstemp(const char *path, const char *template, char *tmp,
		     size_t len, bool umasked);
void		 pack_rename(const char *from, const char *to);
void		 pack_write_index_files(struct packfileinfo *packfileinfo,
		     struct index_entry *index_entry, SHA1_CTX *idxctx,
		     const char *idxpath, const char *revpath, bool umasked);
int		 sortindexentry(const void *first, const void *second);
void		 pack_content_handler(char *sha, packhandler packhandler, void *args);
void		 pack_find_prefix(const char *hex, size_t len,
		     void (*cb)(const unsigned char *, void *), void *arg);
unsigned long	 pack_count_objects(void);
bool		 pack_object_exists(const char *sha);
void		 pack_buffer_cb(struct objectinfo *objectinfo, void *pargs);
void		 get_type_pack_cb(struct objectinfo *objectinfo, void *pargs);
void		 write_pack_cb(struct objectinfo *objectinfo, void *pargs);

#endif
