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

#ifndef __FETCH_H__
#define __FETCH_H__

/* Seconds without data before a transfer gives up */
#ifndef FETCH_STALL_TIMEOUT
#define FETCH_STALL_TIMEOUT	300
#endif

#include <sys/queue.h>
#include "lib/common.h"
#include "lib/protocol.h"

struct fetch_handler;

/* uri, destdir, smart_head */
typedef int (*fetch_uri_scheme)(struct fetch_handler *, char *);
typedef FILE *(*fetch_run_service)(struct fetch_handler *, char *);
typedef FILE *(*fetch_get_pack_stream)(struct fetch_handler *, char *);

struct fetch_handler {
	fetch_uri_scheme	  matcher;
	fetch_run_service	  run_service;
	fetch_get_pack_stream	  get_pack_stream;

	void			 *conn_data;

	char			**path;
#ifdef NDEBUG
	char			*name;
#endif
};

/* Holds ssh connection data */
struct conn_ssh {
	int		  fdout;
	int		  fdin;
	int		  fderr;

	char		 *ssh_user;
	char		 *ssh_host;
	char		 *ssh_port;	// NULL: ssh picks the port
	char		 *ssh_path;
	int		  in;
	int		  out;
	int		  err;

	char		**path;

	int		  bsize;
	char		 *buf;
	int		  bpos;
};

/* Holds http connection data */
struct conn_http {
	struct url	 *fetchurl;
};

/* HTTP and HTTPS handler functions */
int	 match_http(struct fetch_handler *chandler, char *uri);
FILE	*http_run_service(struct fetch_handler *chandler, char *service);
FILE	*http_get_pack_stream(struct fetch_handler *chandler, char *content);

/* ssh handler functions */
int	 match_ssh(struct fetch_handler *chandler, char *uri);
FILE	*ssh_run_service(struct fetch_handler *chandler, char *service);
FILE	*ssh_get_pack_stream(struct fetch_handler *chandler, char *content);

struct fetch_handler	*fetch_find_handler(char *uri);
int			 fetch_read_refs(struct fetch_handler *chandler,
			     struct smart_head *smart_head);
void			 fetch_receive_pack(struct fetch_handler *chandler,
			     const char **want, int nwant);

#endif
