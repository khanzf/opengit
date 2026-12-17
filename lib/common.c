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


#include <sys/stat.h>
#include <unistd.h>
#include <limits.h>
#include <libgen.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdbool.h>

#include "common.h"
#include "pack.h"
#include "loose.h"
#include "zlib-handler.h"

/*
	Gets the path of the .git directory
	If found, returns 0 and sets dotgitpath
	If not found, returns 1
	If errors, returns -1
*/

char repodir[PATH_MAX];
char dotgitpath[PATH_MAX];

const char *object_name[] = {
	NULL,
	"commit",
	"tree",
	"blob",
	"tag",
	NULL,
	"obj_ofs_delta",
	"obj_ref_delta"
};

/*
 * Description: Recovers a tree object and iterates through it. It will also
 * identify the object type.
 * Arguments: 1) treesha is a char[HASH_SIZE]
 * 2) tree_handler is what the function should do with the resultant data
 */
void
iterate_tree(struct decompressed_object *decompressed_object, tree_handler tree_handler, void *args)
{
	unsigned char *data = decompressed_object->data;
	unsigned long size = decompressed_object->size;
	unsigned long offset = 0;
	unsigned char *sp, *nul;
	size_t modelen;
	uint8_t *shabin;
	char shastr[HASH_SIZE+1], mode[7];
	char *filename;
	uint8_t type;

	/* Each entry is "<mode> <filename>\0<20-byte binary sha>" */
	while (data != NULL && offset < size) {
		/* Get the file mode */
		sp = memchr(data + offset, ' ', size - offset);
		if (sp == NULL || (size_t)(sp - (data + offset)) >= sizeof(mode)) {
			fprintf(stderr, "Malformed tree object\n");
			break;
		}
		modelen = sp - (data + offset);
		memcpy(mode, data + offset, modelen);
		mode[modelen] = '\0';
		offset = offset + modelen + 1;

		/* Get the file name */
		nul = memchr(data + offset, '\0', size - offset);
		if (nul == NULL || size - (nul - data + 1) < HASH_BIN_SIZE) {
			fprintf(stderr, "Malformed tree object\n");
			break;
		}
		filename = (char *)data + offset;
		offset = nul - data + 1;

		/* Get the SHA, convert it to a string */
		shabin = data + offset;
		sha_bin_to_str(shabin, shastr);
		shastr[HASH_SIZE] = '\0';

		/* A gitlink's commit is in another repository */
		type = OBJ_UNKNOWN;
		if (strcmp(mode, "160000") == 0)
			type = OBJ_COMMIT;
		else
			CONTENT_HANDLER(shastr, get_type_loose_cb, get_type_pack_cb, &type);

		if (tree_handler)
			tree_handler(mode, type, shastr, filename, args);

		/* Skip over the binary sha */
		offset = offset + HASH_BIN_SIZE;
	}

	free(decompressed_object->data);
}

int
git_repository_path()
{
	char cwd[PATH_MAX];
	char *dir;
	int statret;
	char path[PATH_MAX];
	struct stat sb;
	int ret = 1;

	dir = getcwd(cwd, sizeof(cwd));
	if (dir == NULL) {
		fprintf(stderr, "Unable to get current directory: %s\n",
		    common_strerror(errno));
		common_exit(errno);
	}

	/* XXX Is there a better way to do this? */

	while (strncmp(dir, "/\0", 2) != 0) {
		snprintf(path, sizeof(path), "%s/.git", dir);
		statret = stat(path, &sb);
		if (statret == -1) {
			dir = dirname(dir);
			if (dir == NULL) {
				ret = -1;
				break;
			}
			continue;
		}
		else if (statret == 0) {
			ret = 0;
			strlcpy(dotgitpath, path, sizeof(dotgitpath));
			break;
		}
	};

	return (ret);
}

void
update_branch_pointer(char repodir, char *ref, char *sha)
{
	FILE *reffile;

	reffile = fopen(ref, "w");
	if (reffile == NULL) {
		common_exit(-1);
	}
	fclose(reffile);
}

/*
 * Description: Converts a SHA in binary format to a string
 * Arguments: 1) pointer to the SHA, 2) str is a char[HASH_SIZE + 1]
 * which stores the NUL-terminated output string
 */
void
sha_bin_to_str(uint8_t *bin, char *str)
{
	static const char digits[] = "0123456789abcdef";

	for (int x = 0; x < HASH_BIN_SIZE; x++) {
		str[x * 2] = digits[bin[x] >> 4];
		str[(x * 2) + 1] = digits[bin[x] & 0x0f];
	}
	str[HASH_SIZE] = '\0';
}

/*
 * Description: Converts a hex hash to binary, the 20 bytes in order, as
 * git stores hashes in objects and the index
 * Arguments: 1) char[HASH_SIZE] source, 2) Pointer to SHA output
 * which stores the output binary hash
 */
void
sha_str_to_bin_network(char *str, uint8_t *bin)
{
	for(int x=0;x<HASH_SIZE;x=x+2) {
		if (str[x] >= '0' && str[x] <= '9')
			bin[x/2] = ((str[x] - '0') << 4) & 0xf0;
		else if (str[x] >= 'a' && str[x] <= 'f')
			bin[x/2] = ((str[x] - 'a' + 10) << 4) & 0xf0;

		if (str[x+1] >= '0' && str[x+1] <= '9')
			bin[x/2] |= (str[x+1] - '0') & 0x0f;
		else if (str[x+1] >= 'a' && str[x+1] <= 'f')
			bin[x/2] |= (str[x+1] - 'a' + 10) & 0x0f;
	}
}


/*
 * Splits "Name <email> time tz", the value of an author or committer
 * header, as git does (split_ident_line): the name ends at the first '<'
 * (trailing whitespace dropped), the email at the next '>', and the date
 * follows the last '>'. Returns false if there is no <email>.
 * ToFree: Run the free_commitcontent() function
 *
 */
static bool
common_parse_ident(const char *ident, char **name, char **email, time_t *when,
    char **tz)
{
	const char *lt, *gt, *last_gt, *end, *p, *q;

	lt = strchr(ident, '<');
	if (lt == NULL)
		return (false);
	gt = strchr(lt + 1, '>');
	if (gt == NULL)
		return (false);
	last_gt = strrchr(gt, '>');

	p = ident;
	for (end = lt; end > p && isspace((unsigned char)end[-1]); end--)
		;
	*name = strndup(p, end - p);
	*email = strndup(lt + 1, gt - lt - 1);

	/* Date and zone, missing or bad ones read as 0 +0000 as in git */
	*when = 0;
	*tz = NULL;
	for (p = last_gt + 1; isspace((unsigned char)*p); p++)
		;
	for (q = p; *q >= '0' && *q <= '9'; q++)
		;
	if (q > p) {
		time_t stamp = strtoll(p, NULL, 10);
		for (p = q; isspace((unsigned char)*p); p++)
			;
		for (q = p + 1; *p != '\0' && (*p == '+' || *p == '-') &&
		    *q >= '0' && *q <= '9'; q++)
			;
		/* Without a valid zone the date counts as missing */
		if (q > p + 1 && (*p == '+' || *p == '-')) {
			*when = stamp;
			*tz = strndup(p, q - p);
		}
	}
	if (*tz == NULL)
		*tz = strdup("+0000");
	return (true);
}

void
parse_commitcontent(struct commitcontent *commitcontent, char *header, long len)
{
	char *token, *tofree, *string;
	int type = COMMITCONTENT_BLANK;
	int size;
	/* Every field this function may leave unset starts empty */
	commitcontent->treesha[0] = '\0';
	commitcontent->author_name = NULL;
	commitcontent->author_email = NULL;
	commitcontent->author_time = 0;
	commitcontent->author_tz = NULL;
	commitcontent->committer_name = NULL;
	commitcontent->committer_email = NULL;
	commitcontent->committer_time = 0;
	commitcontent->committer_tz = NULL;
	commitcontent->gpgsig = NULL;
	commitcontent->numparent = 0;
	commitcontent->parent = NULL;
	commitcontent->message = NULL;
	commitcontent->lines = 0;

	tofree = string = strndup(header, len);

	while((token = strsep(&string, "\n")) != NULL) {
		/* gpgsig continues while lines start with a space */
		if (type == COMMITCONTENT_GPGSIG) {
			if (token[0] == ' ') {
				size_t tlen = strlen(token + 1);
				char *sig;

				sig = realloc(commitcontent->gpgsig, size + 1 + tlen + 1);
				if (sig == NULL) {
					fprintf(stderr, "Unable to allocate memory\n");
					common_exit(ENOMEM);
				}
				commitcontent->gpgsig = sig;
				sig[size] = '\n';
				memcpy(sig + size + 1, token + 1, tlen + 1);
				size += 1 + tlen;
				continue;
			}
			type = COMMITCONTENT_BLANK;
		}

		/* Single line */
		if (type == COMMITCONTENT_BLANK && token[0] != ' ') {
			/* Anything but 40 hex digits is corrupt, as in git */
			if (!strncmp(token, "tree ", 5)) {
				if (!common_sha_hex_valid(token + 5)) {
					fprintf(stderr, "fatal: bad tree pointer in commit\n");
					common_exit(128);
				}
				strlcpy(commitcontent->treesha, token + 5, HASH_SIZE+1);
			}
			else if (!strncmp(token, "parent ", 7)) {
				char **parents;

				if (!common_sha_hex_valid(token + 7)) {
					fprintf(stderr, "fatal: bad parent in commit\n");
					common_exit(128);
				}
				parents = realloc(commitcontent->parent,
				    sizeof(char *) * (commitcontent->numparent+1));
				if (parents == NULL) {
					fprintf(stderr, "Unable to allocate memory\n");
					common_exit(ENOMEM);
				}
				commitcontent->parent = parents;
				commitcontent->parent[commitcontent->numparent] = strdup(token + 7);
				if (commitcontent->parent[commitcontent->numparent] == NULL) {
					fprintf(stderr, "Unable to allocate memory\n");
					common_exit(ENOMEM);
				}
				commitcontent->numparent++;
			}
			else if (!strncmp(token, "author ", 7)) {
				if (!common_parse_ident(token + 7,
				    &commitcontent->author_name,
				    &commitcontent->author_email,
				    &commitcontent->author_time,
				    &commitcontent->author_tz)) {
					fprintf(stderr, "Author not matched\n");
					common_exit(128);
				}
			}
			else if (!strncmp(token, "committer ", 10)) {
				if (!common_parse_ident(token + 10,
				    &commitcontent->committer_name,
				    &commitcontent->committer_email,
				    &commitcontent->committer_time,
				    &commitcontent->committer_tz)) {
					fprintf(stderr, "Committer not matched\n");
					common_exit(128);
				}
			}
			else if (!strncmp(token, "gpgsig ", 7)) {
				type = COMMITCONTENT_GPGSIG;
				commitcontent->gpgsig = strdup(token + 7);
				size = strlen(token + 7);
			}
			else if (token[0] == '\0')
				type = COMMITCONTENT_MESSAGE;
		}
		else if (type == COMMITCONTENT_MESSAGE) {
			commitcontent->message = realloc(commitcontent->message,
			    sizeof(char *) * (commitcontent->lines+1));
			commitcontent->message[commitcontent->lines] = strdup(token);
			commitcontent->lines++;
		}
	}

	free(tofree);
}

/* Free a commitcontent struct */
void
free_commitcontent(struct commitcontent *commitcontent)
{
	/* Reset each pointer so a second call is safe */
	free(commitcontent->author_name);
	free(commitcontent->author_email);
	free(commitcontent->author_tz);
	commitcontent->author_name = NULL;
	commitcontent->author_email = NULL;
	commitcontent->author_tz = NULL;

	free(commitcontent->committer_name);
	free(commitcontent->committer_email);
	free(commitcontent->committer_tz);
	commitcontent->committer_name = NULL;
	commitcontent->committer_email = NULL;
	commitcontent->committer_tz = NULL;

	if (commitcontent->parent) {
		for(int x=0;x<commitcontent->numparent;x++)
			free(commitcontent->parent[x]);
		free(commitcontent->parent);
	}
	commitcontent->parent = NULL;
	commitcontent->numparent = 0;

	if (commitcontent->message) {
		for(int x=0;x<commitcontent->lines;x++)
			free(commitcontent->message[x]);
		free(commitcontent->message);
	}
	commitcontent->message = NULL;
	commitcontent->lines = 0;

	free(commitcontent->gpgsig);
	commitcontent->gpgsig = NULL;
}

/* Name of an object type, or "unknown" for anything that is not one */
const char *
common_object_type_name(int type)
{
	if (type < 0 || type >= (int)nitems(object_name) ||
	    object_name[type] == NULL)
		return ("unknown");
	return (object_name[type]);
}

/* Returns true if str is exactly 40 lowercase hexadecimal digits */
bool
common_sha_hex_valid(const char *str)
{
	return (str != NULL && strlen(str) == HASH_SIZE &&
	    strspn(str, "0123456789abcdef") == HASH_SIZE);
}

/* Whether the 20-byte sha starts with the len lowercase hexadecimal digits */
bool
common_sha_has_prefix(const unsigned char *sha, const char *hex, size_t len)
{
	static const char digits[] = "0123456789abcdef";
	int nibble;

	for (size_t i = 0; i < len && i < HASH_SIZE; i++) {
		nibble = i % 2 == 0 ? sha[i / 2] >> 4 : sha[i / 2] & 0x0f;
		if (digits[nibble] != hex[i])
			return (false);
	}
	return (true);
}

/* Whether name is a valid ref under refs/, per git check-ref-format */
bool
common_ref_name_valid(const char *name)
{
	const char *c, *comp;
	size_t len;

	if (name == NULL || strncmp(name, "refs/", 5) != 0)
		return (false);
	len = strlen(name);
	if (len >= 1000 || name[len - 1] == '/' || name[len - 1] == '.')
		return (false);
	if (strstr(name, "..") != NULL || strstr(name, "@{") != NULL ||
	    strstr(name, "//") != NULL)
		return (false);
	for (c = name; *c != '\0'; c++) {
		if ((unsigned char)*c < 0x20 || *c == 0x7f ||
		    strchr(" ~^:?*[\\", *c) != NULL)
			return (false);
	}
	/* No component may start with '.' or end with ".lock" */
	for (comp = name; comp != NULL; comp = strchr(comp, '/')) {
		size_t clen;

		if (*comp == '/')
			comp++;
		clen = strcspn(comp, "/");
		if (clen == 0 || comp[0] == '.')
			return (false);
		if (clen >= 5 && strncmp(comp + clen - 5, ".lock", 5) == 0)
			return (false);
	}
	return (true);
}

/*
 * Returns name quoted as git prints paths (quote_c_style), so it cannot
 * send escape sequences to the terminal. The caller frees it.
 */
char *
common_quote_path(const char *name)
{
	const unsigned char *p;
	char *out, *cursor;
	bool need = false;

	for (p = (const unsigned char *)name; *p != '\0'; p++)
		if (*p < 0x20 || *p >= 0x7f || *p == '"' || *p == '\\')
			need = true;
	out = malloc(need ? (strlen(name) * 4) + 3 : strlen(name) + 1);
	if (out == NULL) {
		fprintf(stderr, "Unable to allocate memory\n");
		common_exit(ENOMEM);
	}
	if (!need)
		return (strcpy(out, name));

	cursor = out;
	*cursor++ = '"';
	for (p = (const unsigned char *)name; *p != '\0'; p++) {
		const char *esc = NULL;

		switch (*p) {
		case '\a': esc = "\\a"; break;
		case '\b': esc = "\\b"; break;
		case '\t': esc = "\\t"; break;
		case '\n': esc = "\\n"; break;
		case '\v': esc = "\\v"; break;
		case '\f': esc = "\\f"; break;
		case '\r': esc = "\\r"; break;
		case '"': esc = "\\\""; break;
		case '\\': esc = "\\\\"; break;
		}
		if (esc != NULL) {
			memcpy(cursor, esc, 2);
			cursor += 2;
		} else if (*p < 0x20 || *p >= 0x7f) {
			cursor += sprintf(cursor, "\\%03o", *p);
		} else
			*cursor++ = *p;
	}
	*cursor++ = '"';
	*cursor = '\0';
	return (out);
}

/* Held by the one thread that exits */
static pthread_mutex_t common_exit_lock = PTHREAD_MUTEX_INITIALIZER;
static _Thread_local bool common_exiting;

/*
 * exit(3), safe when several threads fail at once: the first exits, the
 * others wait for it to end the process. exit(3) from two threads at once
 * is undefined.
 */
_Noreturn void
common_exit(int status)
{
	/* An atexit handler of this thread that fails ends it at once */
	if (common_exiting)
		_exit(status);
	common_exiting = true;
	pthread_mutex_lock(&common_exit_lock);
	exit(status);
}

/* strerror(3), safe in a thread: each has its own copy of the message */
const char *
common_strerror(int error)
{
	static _Thread_local char message[128];

	if (strerror_r(error, message, sizeof(message)) != 0)
		snprintf(message, sizeof(message), "Unknown error: %d", error);
	return (message);
}
