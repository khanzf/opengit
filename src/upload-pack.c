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
 * ogit-upload-pack: serve a repository's objects to a client on stdin and
 * stdout, as git-upload-pack does. Started under that name, not as an ogit
 * command.
 */

#include <stdbool.h>
#include <stdio.h>
#include "lib/common.h"
#include "upload-pack.h"

/* Open the repository at path, refusing what is not one */
static bool
upload_pack_open(const char *path)
{
	return (true);
}

/* Send each ref and its object, the capabilities on the first */
static bool
upload_pack_advertise(struct upload_pack_refs *refs)
{
	return (true);
}

/* Read the wants up to a flush, each one an object advertised */
static bool
upload_pack_read_wants(const struct upload_pack_refs *refs,
    struct upload_pack_shas *wants)
{
	return (true);
}

/* Read the haves up to done, answering NAK or ACK */
static bool
upload_pack_negotiate(struct upload_pack_shas *haves)
{
	return (true);
}

/* Find the objects the wants need that the haves do not reach */
static bool
upload_pack_collect(const struct upload_pack_shas *wants,
    const struct upload_pack_shas *haves)
{
	return (true);
}

int
upload_pack_main(int argc, char *argv[])
{
	struct upload_pack_refs refs = { 0 };
	struct upload_pack_shas wants = { 0 }, haves = { 0 };

	if (argc != 2) {
		fprintf(stderr, "usage: ogit-upload-pack <directory>\n");
		return (129);
	}
	if (!upload_pack_open(argv[1]) || !upload_pack_advertise(&refs) ||
	    !upload_pack_read_wants(&refs, &wants) ||
	    !upload_pack_negotiate(&haves) ||
	    !upload_pack_collect(&wants, &haves))
		return (128);

	/* Send the objects as a pack here, once there is a writer */
	fprintf(stderr, "fatal: upload-pack is not implemented yet\n");
	return (128);
}
