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
 * Read .gitattributes for what git does with line endings: which files are
 * text, and whether the work tree gets CRLF. Only the text, eol and crlf
 * attributes, and macros such as binary that set them, are read. Files come
 * from the work tree, never through a symlink, and from .git/info/attributes.
 */

#include <sys/stat.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "common.h"
#include "commit.h"
#include "ref.h"
#include "worktree.h"
#include "attr.h"

/* Longer lines and larger files are skipped, as git does */
#define ATTR_MAX_LINE		2048
#define ATTR_MAX_FILE		(100 * 1024 * 1024)

/* The attributes read here */
enum {
	ATTR_TEXT,
	ATTR_CRLF,
	ATTR_EOLATTR,
	ATTR_COUNT
};

/* What a line says about one attribute */
enum attr_state {
	ATTR_UNTOUCHED = 0,	/* Nothing, an earlier line still counts */
	ATTR_SET,
	ATTR_UNSET,
	ATTR_UNSPECIFIED,	/* "!name" */
	ATTR_VALUE_AUTO,
	ATTR_VALUE_INPUT,
	ATTR_VALUE_LF,
	ATTR_VALUE_CRLF,
	ATTR_VALUE_OTHER
};

/* What git makes of the text and crlf attributes */
enum attr_text {
	ATTR_TEXT_UNDEFINED,
	ATTR_TEXT_BINARY,
	ATTR_TEXT_TEXT,
	ATTR_TEXT_INPUT,
	ATTR_TEXT_AUTO
};

/* One line: a pattern and what it says */
struct attr_rule {
	char		*pattern;
	bool		 basename;	/* No '/', so it matches the name */
	enum attr_state	 state[ATTR_COUNT];
};

/* The rules of one .gitattributes, for the paths under dir */
struct attr_file {
	char		*dir;		/* "" at the top */
	struct attr_rule *rule;
	size_t		 n;
};

/* A macro from an "[attr]" line */
struct attr_macro {
	char		*name;
	enum attr_state	 state[ATTR_COUNT];
};

/* Files read so far, by directory, open addressing */
static struct attr_file	**attr_cache;
static size_t		  attr_ncache, attr_capcache;
static struct attr_file	 *attr_info;	/* .git/info/attributes */
static struct attr_macro *attr_macros;
static size_t		  attr_nmacros;
static bool		  attr_ready;
/* Held to read or change any of the above, so threads may share them */
static pthread_mutex_t	  attr_lock = PTHREAD_MUTEX_INITIALIZER;

static void *
attr_alloc(void *ptr, size_t count, size_t size)
{
	return (commit_alloc(ptr, count, size));
}

static char *
attr_strndup(const char *str, size_t len)
{
	char *copy;

	copy = strndup(str, len);
	if (copy == NULL) {
		fprintf(stderr, "Unable to allocate memory\n");
		common_exit(ENOMEM);
	}
	return (copy);
}

static bool
attr_blank(char ch)
{
	return (ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n');
}

/* Whether name is a valid attribute name, as git allows */
static bool
attr_name_valid(const char *name, size_t len)
{
	if (len == 0 || name[0] == '-')
		return (false);
	for (size_t i = 0; i < len; i++)
		if (!isalnum((unsigned char)name[i]) && name[i] != '-' &&
		    name[i] != '_' && name[i] != '.')
			return (false);
	return (true);
}

/* Which attribute name is, or -1 for one not read here */
static int
attr_which(const char *name, size_t len)
{
	if (len == 4 && strncmp(name, "text", 4) == 0)
		return (ATTR_TEXT);
	if (len == 4 && strncmp(name, "crlf", 4) == 0)
		return (ATTR_CRLF);
	if (len == 3 && strncmp(name, "eol", 3) == 0)
		return (ATTR_EOLATTR);
	return (-1);
}

static enum attr_state
attr_value(const char *value, size_t len)
{
	if (len == 4 && strncmp(value, "auto", 4) == 0)
		return (ATTR_VALUE_AUTO);
	if (len == 5 && strncmp(value, "input", 5) == 0)
		return (ATTR_VALUE_INPUT);
	if (len == 2 && strncmp(value, "lf", 2) == 0)
		return (ATTR_VALUE_LF);
	if (len == 4 && strncmp(value, "crlf", 4) == 0)
		return (ATTR_VALUE_CRLF);
	return (ATTR_VALUE_OTHER);
}

/* Apply a set macro's attributes to state */
static void
attr_apply_macro(const char *name, size_t len, enum attr_state *state)
{
	for (size_t i = attr_nmacros; i > 0; i--) {
		struct attr_macro *macro = &attr_macros[i - 1];

		if (strlen(macro->name) != len ||
		    strncmp(macro->name, name, len) != 0)
			continue;
		for (int j = 0; j < ATTR_COUNT; j++)
			if (macro->state[j] != ATTR_UNTOUCHED)
				state[j] = macro->state[j];
		return;
	}
	/* binary is built in: -diff -merge -text */
	if (len == 6 && strncmp(name, "binary", 6) == 0)
		state[ATTR_TEXT] = ATTR_UNSET;
}

/*
 * Read the attributes in line, from cursor on, into state. Return false if
 * one is not valid, as git then skips the line.
 */
static bool
attr_parse_states(const char *cursor, const char *end, enum attr_state *state)
{
	const char *name, *eq;
	enum attr_state value;
	size_t len;
	int which;

	for (;;) {
		while (cursor < end && attr_blank(*cursor))
			cursor++;
		if (cursor == end)
			return (true);
		name = cursor;
		while (cursor < end && !attr_blank(*cursor))
			cursor++;
		len = cursor - name;
		if (name[0] == '-' || name[0] == '!') {
			value = name[0] == '-' ? ATTR_UNSET : ATTR_UNSPECIFIED;
			name++;
			len--;
		} else if ((eq = memchr(name, '=', len)) != NULL) {
			value = attr_value(eq + 1, cursor - eq - 1);
			len = eq - name;
		} else
			value = ATTR_SET;
		if (!attr_name_valid(name, len))
			return (false);
		which = attr_which(name, len);
		if (which != -1)
			state[which] = value;
		else if (value == ATTR_SET)
			attr_apply_macro(name, len, state);
	}
}

/* Add one line of a file read for the directory dir */
static void
attr_parse_line(struct attr_file *file, const char *line, size_t len,
    bool toplevel)
{
	const char *end = line + len, *pattern;
	struct attr_rule rule;
	struct attr_macro macro;
	size_t plen;

	while (line < end && attr_blank(*line))
		line++;
	if (line == end || *line == '#')
		return;
	memset(&rule, 0, sizeof(rule));
	if ((size_t)(end - line) > 6 && strncmp(line, "[attr]", 6) == 0) {
		/* Macros count only at the top, as in git */
		if (!toplevel)
			return;
		pattern = line + 6;
		for (line = pattern; line < end && !attr_blank(*line); line++)
			;
		if (!attr_name_valid(pattern, line - pattern) ||
		    !attr_parse_states(line, end, rule.state))
			return;
		macro.name = attr_strndup(pattern, line - pattern);
		memcpy(macro.state, rule.state, sizeof(macro.state));
		attr_macros = attr_alloc(attr_macros, attr_nmacros + 1,
		    sizeof(*attr_macros));
		attr_macros[attr_nmacros++] = macro;
		return;
	}

	/* Quoted patterns and negated ones are not taken */
	if (*line == '"' || *line == '!')
		return;
	pattern = line;
	while (line < end && !attr_blank(*line))
		line++;
	plen = line - pattern;
	if (!attr_parse_states(line, end, rule.state))
		return;
	/* "dir/" matches only directories, never a file */
	if (pattern[plen - 1] == '/')
		return;
	if (pattern[0] == '/') {
		pattern++;
		plen--;
		if (plen == 0)
			return;
	} else
		rule.basename = memchr(pattern, '/', plen) == NULL;
	rule.pattern = attr_strndup(pattern, plen);
	file->rule = attr_alloc(file->rule, file->n + 1, sizeof(*file->rule));
	file->rule[file->n++] = rule;
}

/* Read the rules in data, the content of an attributes file */
static void
attr_parse(struct attr_file *file, const char *data, size_t size,
    bool toplevel)
{
	const char *line, *nl, *end = data + size;

	for (line = data; line < end; line = nl + 1) {
		nl = memchr(line, '\n', end - line);
		if (nl == NULL)
			nl = end;
		if ((size_t)(nl - line) <= ATTR_MAX_LINE)
			attr_parse_line(file, line, nl - line, toplevel);
	}
}

static size_t
attr_hash(const char *dir, size_t cap)
{
	uint32_t hash = 2166136261u;

	for (; *dir != '\0'; dir++)
		hash = (hash ^ (unsigned char)*dir) * 16777619u;
	return (hash % cap);
}

static void
attr_cache_put(struct attr_file *file)
{
	struct attr_file **old = attr_cache;
	size_t oldcap = attr_capcache, i;

	if ((attr_ncache + 1) * 2 > attr_capcache) {
		attr_capcache = attr_capcache > 0 ? attr_capcache * 2 : 256;
		attr_cache = calloc(attr_capcache, sizeof(*attr_cache));
		if (attr_cache == NULL) {
			fprintf(stderr, "Unable to allocate memory\n");
			common_exit(ENOMEM);
		}
		attr_ncache = 0;
		for (i = 0; i < oldcap; i++)
			if (old[i] != NULL)
				attr_cache_put(old[i]);
		free(old);
	}
	for (i = attr_hash(file->dir, attr_capcache); attr_cache[i] != NULL;
	    i = (i + 1) % attr_capcache)
		;
	attr_cache[i] = file;
	attr_ncache++;
}

static struct attr_file *
attr_cache_get(const char *dir)
{
	size_t i;

	if (attr_capcache == 0)
		return (NULL);
	for (i = attr_hash(dir, attr_capcache); attr_cache[i] != NULL;
	    i = (i + 1) % attr_capcache)
		if (strcmp(attr_cache[i]->dir, dir) == 0)
			return (attr_cache[i]);
	return (NULL);
}

/* The rules of dir's .gitattributes in the work tree, read once */
static struct attr_file *
attr_load(const char *dir)
{
	struct attr_file *file;
	struct worktree_file wf;
	char path[PATH_MAX];

	if ((file = attr_cache_get(dir)) != NULL)
		return (file);
	file = calloc(1, sizeof(*file));
	if (file == NULL) {
		fprintf(stderr, "Unable to allocate memory\n");
		common_exit(ENOMEM);
	}
	file->dir = attr_strndup(dir, strlen(dir));
	if ((size_t)snprintf(path, sizeof(path), "%s%s.gitattributes", dir,
	    dir[0] != '\0' ? "/" : "") < sizeof(path) &&
	    worktree_read_raw(path, ATTR_MAX_FILE, &wf) == WORKTREE_PRESENT) {
		/* A symlink is not followed, as git does not */
		if (S_ISREG(wf.st.st_mode) && wf.data != NULL)
			attr_parse(file, wf.data, wf.size, dir[0] == '\0');
		free(wf.data);
	}
	attr_cache_put(file);
	return (file);
}

/* Read .git/info/attributes, which overrides all others */
static void
attr_load_info(void)
{
	char path[PATH_MAX], *data;
	struct stat st;
	ssize_t nread;
	size_t total = 0;
	int fd;

	attr_info = calloc(1, sizeof(*attr_info));
	if (attr_info == NULL) {
		fprintf(stderr, "Unable to allocate memory\n");
		common_exit(ENOMEM);
	}
	attr_info->dir = attr_strndup("", 0);
	snprintf(path, sizeof(path), "%s/info/attributes", dotgitpath);
	fd = open(path, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
	if (fd == -1)
		return;
	if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) ||
	    st.st_size > ATTR_MAX_FILE) {
		close(fd);
		return;
	}
	data = malloc(st.st_size + 1);
	if (data == NULL) {
		fprintf(stderr, "Unable to allocate memory\n");
		common_exit(ENOMEM);
	}
	while (total < (size_t)st.st_size && (nread = read(fd, data + total,
	    st.st_size - total)) > 0)
		total += nread;
	close(fd);
	attr_parse(attr_info, data, total, true);
	free(data);
}

/* Match one character of a pattern at *pat against ch, moving *pat on */
static bool
attr_match_char(const char **pat, const char *end, char ch)
{
	const char *cursor = *pat;
	bool negate = false, found = false;
	unsigned char low, high;

	if (*cursor == '?') {
		*pat = cursor + 1;
		return (true);
	}
	if (*cursor == '\\' && cursor + 1 < end) {
		*pat = cursor + 2;
		return (cursor[1] == ch);
	}
	if (*cursor != '[') {
		*pat = cursor + 1;
		return (*cursor == ch);
	}
	/* A bracket: [abc], [a-z], [!a] or [^a], ']' first is literal */
	cursor++;
	if (cursor < end && (*cursor == '!' || *cursor == '^')) {
		negate = true;
		cursor++;
	}
	for (bool first = true; cursor < end && (first || *cursor != ']');
	    first = false) {
		if (*cursor == '\\' && cursor + 1 < end)
			cursor++;
		low = high = *cursor++;
		if (cursor + 1 < end && *cursor == '-' && cursor[1] != ']') {
			cursor++;
			if (*cursor == '\\' && cursor + 1 < end)
				cursor++;
			high = *cursor++;
		}
		if ((unsigned char)ch >= low && (unsigned char)ch <= high)
			found = true;
	}
	if (cursor >= end) {
		/* No closing ']': the '[' is a plain character */
		*pat = *pat + 1;
		return (ch == '[');
	}
	*pat = cursor + 1;
	return (found != negate);
}

/*
 * Match a pattern against a name, neither with '/'. A '*' goes back only to
 * the last '*', so the time is at most the product of the lengths.
 */
static bool
attr_glob(const char *pat, size_t plen, const char *str, size_t slen)
{
	const char *pend = pat + plen, *star = NULL, *next;
	size_t si = 0, starsi = 0;

	while (si < slen) {
		if (pat < pend && *pat == '*') {
			while (pat < pend && *pat == '*')
				pat++;
			star = pat;
			starsi = si;
			continue;
		}
		next = pat;
		if (pat < pend && attr_match_char(&next, pend, str[si])) {
			pat = next;
			si++;
		} else if (star != NULL) {
			pat = star;
			si = ++starsi;
		} else
			return (false);
	}
	while (pat < pend && *pat == '*')
		pat++;
	return (pat == pend);
}

/* Split str at '/' into parts, up to max. Return how many, -1 if more */
static int
attr_split(const char *str, const char **part, size_t *len, int max)
{
	int n = 0;
	const char *slash;

	for (;;) {
		if (n == max)
			return (-1);
		slash = strchr(str, '/');
		part[n] = str;
		len[n] = slash != NULL ? (size_t)(slash - str) : strlen(str);
		n++;
		if (slash == NULL)
			return (n);
		str = slash + 1;
	}
}

/*
 * Match a pattern with '/' against a path, as git does: '*' stays within a
 * part, and a "**" part matches any number of parts, a last one at least
 * one. Each pair of positions is tried once.
 */
static bool
attr_match_path(const char *pattern, const char *path)
{
	const char *ppart[PATH_MAX / 2], *spart[PATH_MAX / 2];
	size_t plen[PATH_MAX / 2], slen[PATH_MAX / 2];
	int np, ns;
	bool *can, ok;

	np = attr_split(pattern, ppart, plen, PATH_MAX / 2);
	ns = attr_split(path, spart, slen, PATH_MAX / 2);
	if (np == -1 || ns == -1)
		return (false);
	/* can[i * (ns + 1) + j]: parts i on match parts j on */
	can = calloc((size_t)(np + 1) * (ns + 1), sizeof(*can));
	if (can == NULL) {
		fprintf(stderr, "Unable to allocate memory\n");
		common_exit(ENOMEM);
	}
	can[(np * (ns + 1)) + ns] = true;
	for (int i = np - 1; i >= 0; i--)
		for (int j = ns; j >= 0; j--) {
			bool *cell = &can[(i * (ns + 1)) + j];

			if (plen[i] == 2 && ppart[i][0] == '*' &&
			    ppart[i][1] == '*') {
				/* Zero parts, unless last, or one more */
				*cell = (i < np - 1 &&
				    can[((i + 1) * (ns + 1)) + j]) ||
				    (j < ns &&
				    (can[((i + 1) * (ns + 1)) + j + 1] ||
				    can[(i * (ns + 1)) + j + 1]));
			} else
				*cell = j < ns &&
				    can[((i + 1) * (ns + 1)) + j + 1] &&
				    attr_glob(ppart[i], plen[i], spart[j],
				    slen[j]);
		}
	ok = can[0];
	free(can);
	return (ok);
}

/* Apply the rules in file that match path to state */
static void
attr_apply(const struct attr_file *file, const char *path,
    enum attr_state *state)
{
	const char *rel = path, *name;
	size_t dlen = strlen(file->dir);

	if (dlen > 0)
		rel = path + dlen + 1;
	name = strrchr(rel, '/');
	name = name != NULL ? name + 1 : rel;
	for (size_t i = 0; i < file->n; i++) {
		const struct attr_rule *rule = &file->rule[i];

		if (rule->basename ? !attr_glob(rule->pattern,
		    strlen(rule->pattern), name, strlen(name)) :
		    !attr_match_path(rule->pattern, rel))
			continue;
		for (int j = 0; j < ATTR_COUNT; j++)
			if (rule->state[j] != ATTR_UNTOUCHED)
				state[j] = rule->state[j];
	}
}

/* What the text, or else crlf, attribute says */
static enum attr_text
attr_text(enum attr_state state)
{
	switch (state) {
	case ATTR_SET:
		return (ATTR_TEXT_TEXT);
	case ATTR_UNSET:
		return (ATTR_TEXT_BINARY);
	case ATTR_VALUE_INPUT:
		return (ATTR_TEXT_INPUT);
	case ATTR_VALUE_AUTO:
		return (ATTR_TEXT_AUTO);
	default:
		return (ATTR_TEXT_UNDEFINED);
	}
}

/* attr_eol, holding attr_lock */
static enum attr_eol
attr_eol_locked(const char *path)
{
	enum attr_state state[ATTR_COUNT] = { ATTR_UNTOUCHED };
	char dir[PATH_MAX];
	const char *slash;
	enum attr_text text;

	if (!attr_ready) {
		attr_ready = true;
		/* The top's macros are known before anything is read */
		attr_load("");
		attr_load_info();
	}
	/* From the top down, then info, each overriding the one before */
	attr_apply(attr_load(""), path, state);
	for (slash = strchr(path, '/'); slash != NULL;
	    slash = strchr(slash + 1, '/')) {
		if ((size_t)(slash - path) >= sizeof(dir))
			break;
		memcpy(dir, path, slash - path);
		dir[slash - path] = '\0';
		attr_apply(attr_load(dir), path, state);
	}
	attr_apply(attr_info, path, state);

	text = attr_text(state[ATTR_TEXT]);
	if (text == ATTR_TEXT_UNDEFINED)
		text = attr_text(state[ATTR_CRLF]);
	if (text == ATTR_TEXT_BINARY)
		return (ATTR_EOL_NONE);
	if (state[ATTR_EOLATTR] == ATTR_VALUE_LF)
		return (text == ATTR_TEXT_AUTO ? ATTR_EOL_AUTO_INPUT :
		    ATTR_EOL_INPUT);
	if (state[ATTR_EOLATTR] == ATTR_VALUE_CRLF)
		return (text == ATTR_TEXT_AUTO ? ATTR_EOL_AUTO_CRLF :
		    ATTR_EOL_CRLF);
	switch (text) {
	case ATTR_TEXT_TEXT:
	case ATTR_TEXT_INPUT:
		return (ATTR_EOL_INPUT);
	case ATTR_TEXT_AUTO:
		return (ATTR_EOL_AUTO_INPUT);
	default:
		return (ATTR_EOL_NONE);
	}
}

/*
 * What git does with the line endings of path, a file from the top of the
 * work tree. core.autocrlf and core.eol are taken as unset: LF is native.
 */
enum attr_eol
attr_eol(const char *path)
{
	enum attr_eol eol;

	pthread_mutex_lock(&attr_lock);
	eol = attr_eol_locked(path);
	pthread_mutex_unlock(&attr_lock);
	return (eol);
}

static void
attr_file_free(struct attr_file *file)
{
	if (file == NULL)
		return;
	for (size_t i = 0; i < file->n; i++)
		free(file->rule[i].pattern);
	free(file->rule);
	free(file->dir);
	free(file);
}

/* Forget what was read, after a .gitattributes changed */
void
attr_reset(void)
{
	pthread_mutex_lock(&attr_lock);
	for (size_t i = 0; i < attr_capcache; i++)
		attr_file_free(attr_cache[i]);
	free(attr_cache);
	attr_cache = NULL;
	attr_ncache = attr_capcache = 0;
	attr_file_free(attr_info);
	attr_info = NULL;
	for (size_t i = 0; i < attr_nmacros; i++)
		free(attr_macros[i].name);
	free(attr_macros);
	attr_macros = NULL;
	attr_nmacros = 0;
	attr_ready = false;
	pthread_mutex_unlock(&attr_lock);
}

/* Count what buf holds, one chunk of a file after another */
void
attr_stats_add(struct attr_stats *stats, const char *buf, size_t len)
{
	unsigned char ch;

	for (size_t i = 0; i < len; i++) {
		ch = buf[i];
		if (stats->held_cr) {
			stats->held_cr = false;
			if (ch == '\n') {
				stats->crlf++;
				stats->last = ch;
				continue;
			}
			stats->lonecr++;
		}
		stats->any = true;
		stats->last = ch;
		if (ch == '\r')
			stats->held_cr = true;
		else if (ch == '\n')
			stats->lonelf++;
		else if (ch == 127)
			stats->nonprintable++;
		else if (ch >= 32 || ch == '\b' || ch == '\t' ||
		    ch == '\033' || ch == '\f')
			stats->printable++;
		else {
			if (ch == '\0')
				stats->nul++;
			stats->nonprintable++;
		}
	}
}

/* Finish counting: a CR at the end is alone, a final Ctrl-Z is text */
void
attr_stats_end(struct attr_stats *stats)
{
	if (stats->held_cr) {
		stats->held_cr = false;
		stats->lonecr++;
	}
	if (stats->any && stats->last == '\032' && stats->nonprintable > 0) {
		stats->nonprintable--;
		stats->printable++;
	}
}

/* Whether content with these counts looks binary to git */
static bool
attr_binary(const struct attr_stats *stats)
{
	return (stats->lonecr > 0 || stats->nul > 0 ||
	    (stats->printable >> 7) < stats->nonprintable);
}

/* Whether the blob sha holds a CRLF */
static bool
attr_blob_has_crlf(const uint8_t *sha)
{
	char hex[HASH_SIZE + 1], *content;
	size_t size;
	bool found;

	sha_bin_to_str((uint8_t *)sha, hex);
	hex[HASH_SIZE] = '\0';
	if (!ref_object_exists(hex) || ref_object_type(hex) != OBJ_BLOB)
		return (false);
	content = ref_object_content(hex, &size);
	found = content != NULL && size > 1 &&
	    memmem(content, size, "\r\n", 2) != NULL;
	free(content);
	return (found);
}

/*
 * Whether a work tree file with these counts is stored with LF for CRLF.
 * indexsha is the blob the index has for it, or NULL: with text=auto a
 * file the index already has with CRLF is kept as it is.
 */
bool
attr_clean_converts(enum attr_eol eol, const struct attr_stats *stats,
    const uint8_t *indexsha)
{
	if (eol == ATTR_EOL_NONE || stats->crlf == 0)
		return (false);
	if (eol == ATTR_EOL_INPUT || eol == ATTR_EOL_CRLF)
		return (true);
	if (attr_binary(stats))
		return (false);
	return (indexsha == NULL || !attr_blob_has_crlf(indexsha));
}

/*
 * Drop each CR before an LF in buf, one chunk after another, held_cr
 * carrying a CR at the end of a chunk to the next. Return the new length.
 * A held CR is put back by the caller if the file ends after it.
 */
size_t
attr_clean(char *buf, size_t len, bool *held_cr)
{
	size_t out = 0;

	for (size_t i = 0; i < len; i++) {
		if (*held_cr) {
			*held_cr = false;
			if (buf[i] != '\n')
				buf[out++] = '\r';
		}
		if (buf[i] == '\r')
			*held_cr = true;
		else
			buf[out++] = buf[i];
	}
	return (out);
}

/*
 * Warn, as git does, if storing a file with these counts and writing it back
 * would change its line endings
 */
void
attr_warn(enum attr_eol eol, const struct attr_stats *stats,
    const uint8_t *indexsha, const char *path)
{
	struct attr_stats after = *stats;
	char *quoted;

	if (eol == ATTR_EOL_NONE)
		return;
	if (attr_clean_converts(eol, stats, indexsha)) {
		after.lonelf += after.crlf;
		after.crlf = 0;
	}
	if (attr_smudge_converts(eol, &after)) {
		after.crlf += after.lonelf;
		after.lonelf = 0;
	}
	quoted = common_quote_path(path);
	if (stats->crlf > 0 && after.crlf == 0)
		fprintf(stderr, "warning: in the working copy of '%s', CRLF "
		    "will be replaced by LF the next time Git touches it\n",
		    quoted);
	else if (stats->lonelf > 0 && after.lonelf == 0)
		fprintf(stderr, "warning: in the working copy of '%s', LF "
		    "will be replaced by CRLF the next time Git touches it\n",
		    quoted);
	free(quoted);
}

/* Whether a blob with these counts gets CRLF in the work tree */
bool
attr_smudge_converts(enum attr_eol eol, const struct attr_stats *stats)
{
	if (stats->lonelf == 0)
		return (false);
	if (eol == ATTR_EOL_CRLF)
		return (true);
	if (eol != ATTR_EOL_AUTO_CRLF)
		return (false);
	return (stats->lonecr == 0 && stats->crlf == 0 && !attr_binary(stats));
}

/* buf with each LF not after a CR made CRLF. The caller frees it */
char *
attr_smudge(const char *buf, size_t len, size_t *outlen)
{
	size_t extra = 0, out = 0;
	char *result;

	for (size_t i = 0; i < len; i++)
		if (buf[i] == '\n' && (i == 0 || buf[i - 1] != '\r'))
			extra++;
	result = malloc(len + extra + 1);
	if (result == NULL) {
		fprintf(stderr, "Unable to allocate memory\n");
		common_exit(ENOMEM);
	}
	for (size_t i = 0; i < len; i++) {
		if (buf[i] == '\n' && (i == 0 || buf[i - 1] != '\r'))
			result[out++] = '\r';
		result[out++] = buf[i];
	}
	*outlen = out;
	return (result);
}
