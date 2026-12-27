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
#include <assert.h>
#include <stdio.h>
#include <errno.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <zlib.h>
#include <unistd.h>
#include <stdint.h>
#include <string.h>
#include "common.h"
#include "zlib-handler.h"

unsigned char *
buffer_cb(unsigned char *buf, int size, int deflated_size, void *arg)
{
	struct decompressed_object *decompressed_object = arg;

	unsigned char *grown;

	/* Objects are held whole: refuse to grow one past the limit */
	if (size < 0 ||
	    (unsigned long)size > OGIT_MAX_OBJECT_SIZE - decompressed_object->size) {
		fprintf(stderr, "fatal: object larger than 1 GiB, which ogit does "
		    "not support\n");
		common_exit(128);
	}
	grown = realloc(decompressed_object->data, decompressed_object->size + size);
	if (grown == NULL) {
		fprintf(stderr, "Unable to allocate memory\n");
		common_exit(ENOMEM);
	}
	decompressed_object->data = grown;
	memcpy(decompressed_object->data + decompressed_object->size, buf, size);
	decompressed_object->size += size;
	decompressed_object->deflated_size += deflated_size;

	return (buf);
}

static int
zlib_update_sha(unsigned char *data, int use, void *darg)
{
	SHA1_CTX *ctxv = darg;
	if (ctxv)
		SHA1_Update(ctxv, data, use);
	return (0);
}

static int
zlib_update_crc(unsigned char *data, int use, void *darg)
{
	uLong *crcv = darg;
	if (crcv)
		*crcv = crc32(*crcv, data, use);
	return (0);
}

int
zlib_update_crc_sha(unsigned char *data, int use, void *darg)
{
        struct two_darg *two_darg = darg;

	zlib_update_crc(data, use, two_darg->crc);
	zlib_update_sha(data, use, two_darg->sha);

	return (0);
}


unsigned char *
write_cb(unsigned char *buf, int size, int __unused deflate_bytes, void *arg)
{
	struct writer_args *writer_args = arg;

	writer_args->sent += write(writer_args->fd, buf, size);

	return (buf);
}

/*
 * This function's objective is to deflate arbitrary data. It takes five
 * arguments:
 * - sourcefd: The file descriptor of the source
 * - deflated handler and darg: Used to process the deflated bytes beyond
 *   deflating. The darg variable is the argument for the handler function.
 *   This is used when calculating the checksum of the packfile.
 * - inflated handler and iarg: Similar to deflated handler, this processes
 *   the inflated bytes with iarg as the variable.
 *   This is used to know where to store the inflated data, whether in a
 *   buffer, calculate a value with them or write them somewhere
 */
static _Noreturn void
zlib_inflate_corrupt(const char *what)
{
	fprintf(stderr, "fatal: corrupt object in pack: %s\n", what);
	common_exit(128);
}

/* With strict, the stream must inflate to exactly expected bytes */
static int
zlib_inflate_stream(int sourcefd, deflated_handler deflated_handler, void *darg,
    inflated_handler inflated_handler, void *arg, unsigned long expected,
    bool strict) {
	unsigned long total = 0;
	Bytef in[CHUNK];
	Bytef out[CHUNK];
	unsigned have;
	z_stream strm;
	int ret;
	int input_len;
	int use;
	int burn;
	
	strm.zalloc = Z_NULL;
	strm.zfree = Z_NULL;
	strm.opaque = Z_NULL;
	strm.avail_in = 0;
	strm.next_in = Z_NULL;
	ret = inflateInit(&strm);
	if (ret != Z_OK)
		return (ret);

	do {
		burn = 0;
		strm.avail_in = input_len = read(sourcefd, in, CHUNK);
		if (input_len == -1) {
			(void)inflateEnd(&strm);
			perror("read from source file");
			if (strict)
				common_exit(128);
			return (Z_ERRNO);
		}
		if (strm.avail_in == 0)
			break;
		strm.next_in = in;

		do {
			strm.avail_out = CHUNK;
			strm.next_out = out;
			ret = inflate(&strm, Z_NO_FLUSH);

			switch (ret) {
			case Z_NEED_DICT:
				ret = Z_DATA_ERROR;
			case Z_DATA_ERROR:
			case Z_MEM_ERROR:
				(void)inflateEnd(&strm);
				if (strict)
					zlib_inflate_corrupt("inflate failed");
				return (ret);
			}
			have = CHUNK - strm.avail_out;
			if (strict && have > expected - total)
				zlib_inflate_corrupt(
				    "larger than its declared size");
			total += have;

			// Return value of 0 code means exit
			use = input_len - strm.avail_in;
			if (deflated_handler)
				deflated_handler(in+burn, use, darg);
			burn+=use;
			input_len -= use;
			if (inflated_handler(out, have, use, arg) == NULL) {
				/* The handler has what it needs: no checks on the rest */
				strict = false;
				goto end_inflation;
			}

		} while (strm.avail_out == 0);
	} while (ret != Z_STREAM_END);

end_inflation:
	(void)inflateEnd(&strm);
	if (strict && ret != Z_STREAM_END)
		zlib_inflate_corrupt("truncated");
	if (strict && total != expected)
		zlib_inflate_corrupt("smaller than its declared size");
	return (ret == Z_STREAM_END ? Z_OK : Z_DATA_ERROR);
}

/*
 * Inflates the stream at the start of src, which must be exactly expected
 * bytes, or dies. Returns how many bytes of src the stream took. When it
 * reaches srclen, more, if set, waits for more of src and gives its new
 * length.
 */
unsigned long
zlib_inflate_buf(const unsigned char *src, size_t srclen, zlib_more *more,
    void *marg, deflated_handler deflated_handler, void *darg,
    inflated_handler inflated_handler, void *arg, unsigned long expected)
{
	unsigned long total = 0;
	Bytef out[CHUNK];
	const unsigned char *in;
	z_stream strm;
	unsigned have, use, avail;
	int ret = Z_BUF_ERROR;

	memset(&strm, 0, sizeof(strm));
	if (inflateInit(&strm) != Z_OK)
		zlib_inflate_corrupt("inflateInit failed");

	in = src;
	do {
		/* Fed in CHUNK pieces, so the handlers see what they saw before */
		if ((size_t)(in - src) == srclen && more != NULL)
			srclen = more(srclen, marg);
		avail = srclen - (in - src) < CHUNK ? srclen - (in - src) : CHUNK;
		if (avail == 0)
			break;
		strm.next_in = (Bytef *)(uintptr_t)in;
		strm.avail_in = avail;

		do {
			strm.avail_out = CHUNK;
			strm.next_out = out;
			ret = inflate(&strm, Z_NO_FLUSH);

			switch (ret) {
			case Z_NEED_DICT:
			case Z_DATA_ERROR:
			case Z_MEM_ERROR:
				(void)inflateEnd(&strm);
				zlib_inflate_corrupt("inflate failed");
			}
			have = CHUNK - strm.avail_out;
			if (have > expected - total)
				zlib_inflate_corrupt(
				    "larger than its declared size");
			total += have;

			use = (const unsigned char *)strm.next_in - in;
			if (deflated_handler)
				deflated_handler((unsigned char *)(uintptr_t)in,
				    use, darg);
			in += use;
			if (inflated_handler(out, have, use, arg) == NULL) {
				/* The handler has what it needs: no checks on the rest */
				(void)inflateEnd(&strm);
				return (in - src);
			}
		} while (strm.avail_out == 0 && ret != Z_STREAM_END);
	} while (ret != Z_STREAM_END);

	(void)inflateEnd(&strm);
	if (ret != Z_STREAM_END)
		zlib_inflate_corrupt("truncated");
	if (total != expected)
		zlib_inflate_corrupt("smaller than its declared size");
	return (in - src);
}

/*
 * Inflate the stream at the start of src as zlib_inflate_buf does, but
 * straight into a new buffer of expected bytes with a NUL after them.
 * Return it, and in *used how many bytes of src the stream took.
 */
unsigned char *
zlib_inflate_alloc(const unsigned char *src, size_t srclen, zlib_more *more,
    void *marg, deflated_handler deflated_handler, void *darg,
    unsigned long expected, unsigned long *used)
{
	const unsigned char *in;
	unsigned char *buf;
	z_stream strm;
	unsigned avail, use;
	int ret = Z_BUF_ERROR;

	if (expected > OGIT_MAX_OBJECT_SIZE) {
		fprintf(stderr, "fatal: object larger than 1 GiB, which ogit "
		    "does not support\n");
		common_exit(128);
	}
	/* One byte more shows a stream longer than it said */
	buf = malloc(expected + 1);
	if (buf == NULL) {
		fprintf(stderr, "Unable to allocate memory\n");
		common_exit(ENOMEM);
	}
	memset(&strm, 0, sizeof(strm));
	if (inflateInit(&strm) != Z_OK)
		zlib_inflate_corrupt("inflateInit failed");
	strm.next_out = buf;
	strm.avail_out = expected + 1;

	in = src;
	do {
		if ((size_t)(in - src) == srclen && more != NULL)
			srclen = more(srclen, marg);
		avail = srclen - (in - src) < CHUNK ? srclen - (in - src) : CHUNK;
		if (avail == 0)
			break;
		strm.next_in = (Bytef *)(uintptr_t)in;
		strm.avail_in = avail;
		ret = inflate(&strm, Z_NO_FLUSH);
		if (ret == Z_NEED_DICT || ret == Z_DATA_ERROR ||
		    ret == Z_MEM_ERROR) {
			(void)inflateEnd(&strm);
			zlib_inflate_corrupt("inflate failed");
		}
		if (strm.avail_out == 0)
			zlib_inflate_corrupt("larger than its declared size");
		use = (const unsigned char *)strm.next_in - in;
		if (deflated_handler)
			deflated_handler((unsigned char *)(uintptr_t)in, use,
			    darg);
		in += use;
	} while (ret != Z_STREAM_END);

	(void)inflateEnd(&strm);
	if (ret != Z_STREAM_END)
		zlib_inflate_corrupt("truncated");
	if (strm.total_out != expected)
		zlib_inflate_corrupt("smaller than its declared size");
	buf[expected] = '\0';
	*used = in - src;
	return (buf);
}

static int
zlib_write_all(int fd, const unsigned char *buf, size_t len)
{
	ssize_t nwritten;

	while (len > 0) {
		nwritten = write(fd, buf, len);
		if (nwritten == -1 && errno == EINTR)
			continue;
		if (nwritten == -1)
			return (-1);
		buf += nwritten;
		len -= nwritten;
	}
	return (0);
}

int
zlib_deflate(z_stream *strm, int fd, const void *buf, size_t len, int flush)
{
	unsigned char out[CHUNK];
	int ret;

	strm->next_in = (Bytef *)(uintptr_t)buf;
	strm->avail_in = len;
	do {
		strm->next_out = out;
		strm->avail_out = sizeof(out);
		ret = deflate(strm, flush);
		assert(ret != Z_STREAM_ERROR);
		if (zlib_write_all(fd, out, sizeof(out) - strm->avail_out) != 0)
			return (-1);
	} while (strm->avail_out == 0);
	assert(flush != Z_FINISH || ret == Z_STREAM_END);
	return (0);
}

int
deflate_caller(int sourcefd, deflated_handler deflated_handler, void *darg,
    inflated_handler inflated_handler, void *arg)
{
	return (zlib_inflate_stream(sourcefd, deflated_handler, darg,
	    inflated_handler, arg, 0, false));
}

int
zlib_deliver_loose_object_content(unsigned char *buf, int size, void *data)
{
	return (0);
}

int
inflate_caller(int sourcefd, deflated_handler deflated_handler, void *darg,
    inflated_handler inflated_handler, void *arg) {
	unsigned char in[CHUNK];
	unsigned char out[CHUNK];
	unsigned have;
	z_stream strm;
	int ret;
	int input_len;
	int use;
	int burn;
	
	strm.zalloc = Z_NULL;
	strm.zfree = Z_NULL;
	strm.opaque = Z_NULL;
	strm.avail_in = 0;
	strm.next_in = Z_NULL;
	ret = inflateInit(&strm);
	if (ret != Z_OK)
		return (ret);

	do {
		burn = 0;
		strm.avail_in = input_len = read(sourcefd, in, CHUNK);
		if (strm.avail_in == -1) {
			(void)inflateEnd(&strm);
			perror("read from source file");
			return (Z_ERRNO);
		}
		if (strm.avail_in == 0)
			break;
		strm.next_in = in;

		do {
			strm.avail_out = CHUNK;
			strm.next_out = out;
			ret = inflate(&strm, Z_NO_FLUSH);

			switch (ret) {
			case Z_NEED_DICT:
				ret = Z_DATA_ERROR;
			case Z_DATA_ERROR:
			case Z_MEM_ERROR:
				(void)inflateEnd(&strm);
				return (ret);
			}
			have = CHUNK - strm.avail_out;

			// Return value of 0 code means exit
			use = input_len - strm.avail_in;
			if (deflated_handler)
				deflated_handler(in+burn, use, darg);
			burn+=use;
			input_len -= use;
			if (inflated_handler(out, have, use, arg) == NULL)
				goto end_inflation;

		} while (strm.avail_out == 0);
	} while (ret != Z_STREAM_END);

end_inflation:
	(void)inflateEnd(&strm);
	return (ret == Z_STREAM_END ? Z_OK : Z_DATA_ERROR);
}
