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

#include <sys/param.h>
#include <assert.h>
#include <ctype.h>
#include <stdbool.h>
#include <regex.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>
#include <stdlib.h>
#include <limits.h>
#include <fcntl.h>
#include <errno.h>
#include <inttypes.h>

#include "common.h"
#include "ini.h"

static void	ini_init_regex();
static void	ini_parse_workers(struct section *, char *);

static regex_t re_core_header;
static regex_t re_remote_header;
static regex_t re_branch_header;
static regex_t re_checkout_header;
static regex_t re_variable;

struct section *sections = NULL;

/* The units a number may end in, each a power of 1024 */
static const struct {
	char	letter;
	int	shift;
} ini_units[] = {
	{ 'k', 10 },
	{ 'm', 20 },
	{ 'g', 30 },
};

/*
 * Keep checkout.workers as git reads it: blanks, a sign and a C integer in
 * any base, then at most one k, m or g. It must fit an int once scaled. A
 * bad value is kept with why, for the command that needs it to refuse.
 */
static void
ini_parse_workers(struct section *section, char *value)
{
	const char *why = NULL;
	intmax_t number, scaled = 0;
	char *rest;
	int shift = -1;

	free(section->workers_value);
	section->workers_value = value;
	section->workers_set = true;

	errno = 0;
	number = strtoimax(value, &rest, 0);
	if (rest == value)
		shift = -1;
	else if (*rest == '\0')
		shift = 0;
	else if (rest[1] == '\0')
		for (size_t i = 0; i < nitems(ini_units); i++)
			if (tolower((unsigned char)*rest) ==
			    ini_units[i].letter)
				shift = ini_units[i].shift;

	/* Too big to read wins over a bad unit, as in git */
	if (errno == ERANGE)
		why = "out of range";
	else if (shift == -1)
		why = "invalid unit";
	else {
		/* In an int's range first, so scaling cannot overflow */
		if (number >= INT_MIN && number <= INT_MAX)
			scaled = number * ((intmax_t)1 << shift);
		if (number < INT_MIN || number > INT_MAX ||
		    scaled < INT_MIN || scaled > INT_MAX)
			why = "out of range";
	}

	section->workers_error = why;
	if (why == NULL)
		section->workers = (int)scaled;
}

int
config_parser()
{
	FILE* fp;
	/* Any length: a long line must not be split into two */
	char *line = NULL;
	size_t linecap = 0;
	regmatch_t pmatch[10];
	struct section *current_section = sections;
	struct section *new_section;
	char ini_file[PATH_MAX];
	int sz;
	bool skipping = false;

	char tmp[1000];
	char tmpvar[1000];
	char *tmpval;

	ini_init_regex();

	snprintf(ini_file, PATH_MAX, "%s/config", dotgitpath);
	fp = fopen(ini_file, "r");
	if (!fp) {
		printf("Unable to open file: %s\n", ini_file);
		return (-1);
	}

	while (getline(&line, &linecap, fp) != -1) {
		line[strcspn(line, "\n")] = '\0'; // chomp()

		if (regexec(&re_core_header, line, 2, pmatch, 0) != REG_NOMATCH ||
		    regexec(&re_remote_header, line, 4, pmatch, 0) != REG_NOMATCH ||
		    regexec(&re_branch_header, line, 4, pmatch, 0) != REG_NOMATCH ||
		    regexec(&re_checkout_header, line, 2, pmatch, 0) !=
		    REG_NOMATCH) {
			new_section = calloc(1, sizeof(struct section));
			if (new_section == NULL) {
				fprintf(stderr, "Unable to allocate memory\n");
				exit(ENOMEM);
			}
			new_section->logallrefupdates = 0xFF;
			skipping = false;

			/* strlcpy(3)'s size includes the terminating NUL */
			strlcpy(tmp, line + pmatch[1].rm_so,
			    MIN(sizeof(tmp), (size_t)(pmatch[1].rm_eo - pmatch[1].rm_so) + 1));
			if (strncmp(tmp, "core", 4) == 0) {
				new_section->type = CORE;
			}
			else if (strncmp(tmp, "remote", 6) == 0) {
				new_section->type = REMOTE;
				sz = pmatch[2].rm_eo - pmatch[2].rm_so;
				new_section->repo_name = malloc(sz + 1);
				strlcpy(new_section->repo_name, line + pmatch[2].rm_so,
				   sz + 1);
			}
			else if (strcasecmp(tmp, "checkout") == 0)
				new_section->type = CHECKOUT;
			else if (strncmp(tmp, "branch", 6) == 0) {
				new_section->type = BRANCH;
				sz = pmatch[2].rm_eo - pmatch[2].rm_so;
				new_section->repo_name = strndup(line +
				    pmatch[2].rm_so, sz);
				if (new_section->repo_name == NULL) {
					fprintf(stderr, "Unable to allocate memory\n");
					exit(ENOMEM);
				}
			}

			new_section->next = NULL;
			if (sections == NULL) {
				current_section = sections = new_section;
			} else {
				current_section->next = new_section;
				current_section = new_section;
			}

			continue;
		}
		/* Any other section ([branch], [user], ...) is not tracked */
		else if (line[strspn(line, " \t")] == '[') {
			skipping = true;
			continue;
		}
		/* Capture variables */
		else if (regexec(&re_variable, line, 3, pmatch, 0) != REG_NOMATCH) {
			size_t varlen, vallen;

			if (skipping)
				continue;
			if (current_section == NULL) {
				fprintf(stderr,
				    "Parsing error, file did not start with a "
				    "section header\n");
				exit(1);
			}

			/* strlcpy(3)'s size includes the terminating NUL */
			varlen = pmatch[1].rm_eo - pmatch[1].rm_so;
			strlcpy(tmpvar, line + pmatch[1].rm_so,
			    MIN(sizeof(tmpvar), varlen + 1));

			vallen = pmatch[2].rm_eo - pmatch[2].rm_so;
			tmpval = malloc(vallen + 1);
			if (tmpval == NULL) {
				fprintf(stderr, "Unable to allocate memory\n");
				exit(ENOMEM);
			}
			memcpy(tmpval, line + pmatch[2].rm_so, vallen);
			tmpval[vallen] = '\0';

			/* Matches for Core */
			if (!strcmp(tmpvar, "repositoryformatversion")) {
				current_section->repositoryformatversion = atoi(tmpval);
				free(tmpval);
			}
			else if (!strcmp(tmpvar, "filemode")) {
				if (!strcmp(tmpval, "true"))
					current_section->filemode = TRUE;
				else if (!strcmp(tmpval, "false"))
					current_section->filemode = FALSE;
				free(tmpval);
			}
			else if (!strcmp(tmpvar, "bare")) {
				if (!strcmp(tmpval, "true"))
					current_section->bare = TRUE;
				else if (!strcmp(tmpval, "false"))
					current_section->bare = FALSE;
				free(tmpval);
			}
			else if (!strcmp(tmpvar, "logallrefupdates")) {
				if (!strcmp(tmpval, "true"))
					current_section->logallrefupdates = TRUE;
				else if (!strcmp(tmpval, "false"))
					current_section->logallrefupdates = FALSE;
				free(tmpval);
			}
			/* checkout.workers, git's names being any case */
			else if (current_section->type == CHECKOUT &&
			    strcasecmp(tmpvar, "workers") == 0)
				ini_parse_workers(current_section, tmpval);
			/* Matches for Remote */
			else if (!strcmp(tmpvar, "url"))
				current_section->url = tmpval;
			else if (!strcmp(tmpvar, "fetch"))
				current_section->fetch = tmpval;
			/* Matches for Branch */
			else if (!strcmp(tmpvar, "remote"))
				current_section->remote = tmpval;
			else if (!strcmp(tmpvar, "merge"))
				current_section->merge = tmpval;
			else
				free(tmpval);
			continue;
		}
	}

	fclose(fp);
	free(line);
	return (0);
}

/* Writes a subsection name, escaping '"' and '\' as git does */
static void
ini_write_subsection(int fd, const char *section, const char *name)
{
	dprintf(fd, "[%s \"", section);
	for (const char *c = name; *c != '\0'; c++) {
		if (*c == '"' || *c == '\\')
			dprintf(fd, "\\");
		dprintf(fd, "%c", *c);
	}
	dprintf(fd, "\"]\n");
}

/* Writes "\t<key> = <value>\n", quoting the value as git does */
static void
ini_write_value(int fd, const char *key, const char *value)
{
	size_t len = strlen(value);
	bool quote;

	quote = strpbrk(value, "#;\"\\") != NULL || (len > 0 &&
	    (isspace((unsigned char)value[0]) ||
	    isspace((unsigned char)value[len - 1])));
	dprintf(fd, "\t%s = %s", key, quote ? "\"" : "");
	for (const char *c = value; *c != '\0'; c++) {
		if (*c == '"' || *c == '\\')
			dprintf(fd, "\\%c", *c);
		else if (*c == '\n')
			dprintf(fd, "\\n");
		else if (*c == '\t')
			dprintf(fd, "\\t");
		else
			dprintf(fd, "%c", *c);
	}
	dprintf(fd, "%s\n", quote ? "\"" : "");
}

void
ini_write_config(int fd, struct section *sections)
{
	struct section *cur_section = sections;

	while (cur_section) {
		if (cur_section->type == CORE) {
			dprintf(fd, "[core]\n");
			if (cur_section->repositoryformatversion != 0xFF)
				dprintf(fd, "\trepositoryformatversion = %d\n",
				    cur_section->repositoryformatversion);
			if (cur_section->filemode)
				dprintf(fd, "\tfilemode = %s\n",
				    (cur_section->filemode == TRUE ? "true" : "false"));
			if (cur_section->bare)
				dprintf(fd, "\tbare = %s\n",
				    (cur_section->bare == TRUE ? "true" : "false"));
			if (cur_section->logallrefupdates != 0xFF)
				dprintf(fd, "\tlogallrefupdates = %s\n",
				    (cur_section->logallrefupdates == TRUE ? "true" : "false"));
		}
		else if (cur_section->type == REMOTE) {
			ini_write_subsection(fd, "remote", cur_section->repo_name);
			if (cur_section->url)
				ini_write_value(fd, "url", cur_section->url);
			if (cur_section->fetch)
				ini_write_value(fd, "fetch", cur_section->fetch);
		}
		else if (cur_section->type == BRANCH) {
			ini_write_subsection(fd, "branch", cur_section->repo_name);
			if (cur_section->remote)
				ini_write_value(fd, "remote", cur_section->remote);
			if (cur_section->merge)
				ini_write_value(fd, "merge", cur_section->merge);
		}
	cur_section = cur_section->next;
	}
}

static void
ini_init_regex()
{
	regcomp(&re_core_header, "^\\[(core)\\]", REG_EXTENDED);
	regcomp(&re_remote_header, "^\\[(remote) \"([a-zA-Z0-9_.-]+)\"\\]", REG_EXTENDED);
	regcomp(&re_branch_header, "^\\[(branch) \"([^\"]+)\"\\]", REG_EXTENDED);
	regcomp(&re_checkout_header, "^\\[(checkout)\\]",
	    REG_EXTENDED | REG_ICASE);
	regcomp(&re_variable, "([A-Za-z0-9_]+)[\\s ]*=[\\s ]*([A-Za-z0-9_$&+,:;=?@#|'<>.^*()%!-/]+)", REG_EXTENDED);
}
