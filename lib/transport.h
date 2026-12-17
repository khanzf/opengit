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

#ifndef __TRANSPORT_H__
#define __TRANSPORT_H__

/* Flags for transport_receive_pack */
#define TRANSPORT_PROGRESS	0x01	/* The remote's progress */
#define TRANSPORT_METERS	0x02	/* Our own meters */
#define TRANSPORT_CLONE		0x04	/* A clone: as git, no bytes if small */

/* Seconds without data before a transfer gives up */
#ifndef TRANSPORT_STALL_TIMEOUT
#define TRANSPORT_STALL_TIMEOUT	300
#endif

#include <sys/queue.h>
#include <stdbool.h>
#include <stdint.h>
#include "common.h"
#include "protocol.h"

struct transport_handler;

/* uri, destdir, smart_head */
typedef int (*transport_uri_scheme)(struct transport_handler *, char *);
typedef FILE *(*transport_run_service)(struct transport_handler *, char *);
typedef FILE *(*transport_get_pack_stream)(struct transport_handler *,
    char *);

struct transport_handler {
	transport_uri_scheme		  matcher;
	transport_run_service		  run_service;
	transport_get_pack_stream	  get_pack_stream;

	void				 *conn_data;
	uint32_t			  cap;	/* The remote's, PACKPROTO_* */

	char				**path;
#ifdef NDEBUG
	char				*name;
#endif
};

/* HTTP and HTTPS handler functions */
int	 http_match(struct transport_handler *chandler, char *uri);
FILE	*http_run_service(struct transport_handler *chandler, char *service);
FILE	*http_get_pack_stream(struct transport_handler *chandler,
	    char *content);

/* ssh handler functions */
int	 ssh_match(struct transport_handler *chandler, char *uri);
FILE	*ssh_run_service(struct transport_handler *chandler, char *service);
FILE	*ssh_get_pack_stream(struct transport_handler *chandler,
	    char *content);

struct transport_handler	*transport_find_handler(char *uri);
int				 transport_read_refs(
				     struct transport_handler *chandler,
				     struct smart_head *smart_head);
int				 transport_receive_pack(
				     struct transport_handler *chandler,
				     const char **want, int nwant,
				     const char **have, int nhave,
				     unsigned char **objects, int flags);

#endif
