// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) Jahred Love. All rights reserved.

/** @file
 * What jlo_tool's project commands (deps.c, release.c) share, in project.c. Each failure that can
 * be reported is, on stderr, as "jlo_tool: ..."; running out of memory exits. */

#ifndef JELLO_TOOLS_PROJECT_H
#define JELLO_TOOLS_PROJECT_H

#include <stddef.h>

/** Text that grows, always NUL-terminated once anything is added. */
typedef struct text {
  char* data;
  size_t len, cap;
} text;

typedef enum json_kind {
  JSON_NULL,
  JSON_BOOL,
  JSON_NUMBER,
  JSON_STRING,
  JSON_ARRAY,
  JSON_OBJECT
} json_kind;

typedef struct json {
  json_kind kind;
  char* string; /**< A string's value, a number's text, "true" or "false". */
  size_t count;
  char** keys; /**< An object's keys, parallel to `items`; NULL for an array. */
  struct json** items;
} json;

void* xrealloc(void* p, size_t n);
char* xstrdup(const char* s);
void text_add(text* t, const char* s, size_t n);
void text_puts(text* t, const char* s);
void text_printf(text* t, const char* format, ...);
/** Returns a new string, formatted as printf does. */
char* path_of(const char* format, ...);

/** Returns the whole of file `path`, NUL-terminated, its length in `*len`; NULL, with errno set,
 * when it cannot be read. */
char* read_file(const char* path, size_t* len);
int write_file(const char* path, const char* data, size_t len);
int is_file(const char* path);

void json_free(json* j);
/** Returns the JSON in file `path`, or NULL, saying why when `loud`. */
json* json_parse(const char* path, int loud);
json* json_read(const char* path);
json* json_get(const json* j, const char* key);
const char* json_string_at(const json* j, const char* key);
void json_quote(text* t, const char* s);

/** Whether `name` can name a package: letters, digits, '.', '_' and '-', from a letter or digit. */
int valid_name(const char* name);
/** Whether `ref` can be a version: as a name, and '+'. */
int valid_ref(const char* ref);

/** Whether manifest `manifest`, read from `path`, names a package and its version, which it sets
 * `*name` and `*version` to; when not, it says why. */
int package_identity(const json* manifest, const char* path, const char** name,
                     const char** version);

void sha256_hex(const unsigned char* data, size_t len, char hex[65]);
/** Sets `hex` to the SHA-256 of file `path`, or says why it cannot be read. */
int file_sha256(const char* path, char hex[65]);

/** Runs program `argv[0]`, found on PATH, and waits for it.
 * @return whether it ran and exited 0, saying why when it could not run */
int run(char* const argv[]);
/** As run, in directory `dir`, which a program named by a relative path is found from. */
int run_in(char* const argv[], const char* dir);
/** Returns what `path` is, unfollowed: 'd' for a directory, 'l' for a link, 'f' for anything else,
 * or 0 when there is nothing there. */
int kind_of(const char* path);
/** Calls `visit` on everything under `path`, then on `path`, until one returns nonzero. */
int walk(const char* path, int (*visit)(const char* path, int kind));
/** Removes `path` and everything under it; nothing there is no failure. */
int remove_tree(const char* path);
/** Makes a new directory from `template`, which ends `XXXXXX`, in place. */
int make_temp_dir(char* template);
int make_dir(const char* path);
int make_path(const char* path);
int copy_entry(const char* src, const char* dst);
int copy_tree(const char* from, const char* to, const char* const* skip);

#endif
