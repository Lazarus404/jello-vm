// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) Jahred Love. All rights reserved.

/** @file
 * jlo_tool's init, get-deps and install-package commands; create a project, fetch its
 * dependencies into the package store, linked from packages/ and pinned by jello.lock, and install
 * a package from a directory into the store. */

#include "deps.h"
#include "project.h"

#include <jello/internal/platform.h>

#include <dirent.h>
#include <errno.h>
#include <limits.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#ifdef _WIN32
#include <winioctl.h>
#else
#include <unistd.h>
#endif

#define LOCK_VERSION 2

typedef enum dep_kind { DEP_ARCHIVE, DEP_PATH } dep_kind;

typedef struct dep {
  char* name;
  dep_kind kind;
  char* source;  //< The archive's URL, or the path from the project's root.
  char* version; //< The version the archive must hold, or NULL.
  char* by;      //< Who asked for it; "jello.json" or a package's name.
} dep;

typedef struct deps {
  dep* items;
  size_t count;
} deps;

static void deps_free(deps* d) {
  for(size_t i = 0; i < d->count; i++) {
    free(d->items[i].name);
    free(d->items[i].source);
    free(d->items[i].version);
    free(d->items[i].by);
  }
  free(d->items);
  d->items = NULL;
  d->count = 0;
}

static int valid_repo(const char* repo) {
  const char* slash = strchr(repo, '/');
  if(!slash || slash == repo || strchr(slash + 1, '/')) return 0;
  char* owner = path_of("%.*s", (int)(slash - repo), repo);
  int ok = valid_name(owner) && valid_name(slash + 1);
  free(owner);
  return ok;
}

static int by_name(const void* a, const void* b) {
  return strcmp(((const dep*)a)->name, ((const dep*)b)->name);
}

static int deps_in(const json* manifest, const char* key, const char* path, const char* by,
                   int root, deps* out) {
  const json* list = json_get(manifest, key);
  if(!list || list->kind == JSON_NULL) return 1;
  if(list->kind != JSON_OBJECT) {
    fprintf(stderr, "jlo_tool: %s: \"%s\" must be an object\n", path, key);
    return 0;
  }
  const char* org = getenv("JELLO_DEPS_GITHUB_ORG");
  const char* registry = getenv("JELLO_REGISTRY_URL");
  if(!org || !*org) org = "Lazarus404";
  size_t first = out->count;
  for(size_t i = 0; i < list->count; i++) {
    const char* name = list->keys[i];
    const json* spec = list->items[i];
    if(!valid_name(name)) {
      fprintf(stderr, "jlo_tool: %s: bad dependency name \"%s\"\n", path, name);
      return 0;
    }
    dep d = {xstrdup(name), DEP_ARCHIVE, NULL, NULL, xstrdup(by)};
    const char *repo = json_string_at(spec, "github"), *tag = json_string_at(spec, "tag");
    const char *commit = json_string_at(spec, "commit"), *local = json_string_at(spec, "path");
    if(spec->kind == JSON_STRING && valid_ref(spec->string)) {
      d.source = registry && *registry
                     ? path_of("%s/packages/%s/%s/artifact", registry, name, spec->string)
                     : path_of("https://github.com/%s/%s/archive/refs/tags/%s.zip", org, name,
                               spec->string);
      d.version = xstrdup(spec->string);
    } else if(repo && (!tag != !commit) && valid_repo(repo) && valid_ref(tag ? tag : commit)) {
      d.source = tag ? path_of("https://github.com/%s/archive/refs/tags/%s.zip", repo, tag)
                     : path_of("https://github.com/%s/archive/%s.zip", repo, commit);
    } else if(local && *local && root) {
      d.kind = DEP_PATH;
      d.source = xstrdup(local);
    } else {
      fprintf(stderr,
              "jlo_tool: %s: dependency \"%s\" takes a version, {\"github\": \"owner/repo\", "
              "\"tag\" or \"commit\"}%s\n",
              path, name,
              root ? " or {\"path\"}" : "; only the project's own jello.json names a path");
      free(d.name);
      free(d.by);
      return 0;
    }
    out->items = xrealloc(out->items, (out->count + 1) * sizeof *out->items);
    out->items[out->count++] = d;
  }
  qsort(out->items + first, out->count - first, sizeof *out->items, by_name);
  return 1;
}

static int manifest_deps(const json* manifest, const char* path, const char* by, int root,
                         deps* out) {
  return deps_in(manifest, "dependencies", path, by, root, out) &&
         (!root || deps_in(manifest, "dev_dependencies", path, by, root, out));
}

static int package_is(const char* dir, const char* from, const char* name, const char* version,
                      json** manifest) {
  char* path = path_of("%s/jello.json", dir);
  json* m = NULL;
  int ok = 0;
  if(!is_file(path)) {
    if(from) fprintf(stderr, "jlo_tool: %s has no jello.json\n", from);
  } else if((m = json_parse(path, from != NULL))) {
    const char *got = json_string_at(m, "name"), *have = json_string_at(m, "version");
    if(!got || strcmp(got, name) != 0) {
      if(from)
        fprintf(stderr, "jlo_tool: %s holds package \"%s\", not \"%s\"\n", from, got ? got : "",
                name);
    } else if(!have || !*have) {
      if(from) fprintf(stderr, "jlo_tool: %s holds %s with no version\n", from, name);
    } else if(version && strcmp(have, version) != 0) {
      if(from)
        fprintf(stderr, "jlo_tool: %s holds %s version %s, not %s\n", from, name, have, version);
    } else {
      ok = 1;
    }
  }
  free(path);
  if(ok && manifest) *manifest = m;
  else json_free(m);
  return ok;
}

typedef struct locked {
  char* name;
  char* version;
  char* url;
  char* sha256;
} locked;

typedef struct lock {
  locked* items;
  size_t count;
} lock;

static locked* lock_find(lock* l, const char* name) {
  for(size_t i = 0; i < l->count; i++)
    if(strcmp(l->items[i].name, name) == 0) return &l->items[i];
  return NULL;
}

static locked locked_new(const char* name, const char* version, const char* url,
                         const char* sha256) {
  return (locked){xstrdup(name), xstrdup(version), xstrdup(url), xstrdup(sha256)};
}

static void locked_free(locked* e) {
  free(e->name);
  free(e->version);
  free(e->url);
  free(e->sha256);
}

static void lock_free(lock* l) {
  for(size_t i = 0; i < l->count; i++) locked_free(&l->items[i]);
  free(l->items);
}

static int lock_read(const char* path, lock* l) {
  if(!is_file(path)) return 1;
  json* j = json_read(path);
  if(!j) return 0;
  const json* packages = json_get(j, "packages");
  int ok = packages && packages->kind == JSON_OBJECT;
  for(size_t i = 0; ok && i < packages->count; i++) {
    const json* p = packages->items[i];
    const json* source = json_get(p, "source");
    if(!source) source = p;
    const char *version = json_string_at(p, "version"), *url = json_string_at(source, "url");
    const char* sha = json_string_at(source, "sha256");
    if(!version || !valid_ref(version) || !url || !sha) {
      ok = 0;
      break;
    }
    l->items = xrealloc(l->items, (l->count + 1) * sizeof *l->items);
    l->items[l->count++] = locked_new(packages->keys[i], version, url, sha);
  }
  if(!ok)
    fprintf(stderr,
            "jlo_tool: %s: not a jello.lock (a \"packages\" object of a version, a url and a "
            "sha256 each)\n",
            path);
  json_free(j);
  return ok;
}

static int by_locked_name(const void* a, const void* b) {
  return strcmp(((const locked*)a)->name, ((const locked*)b)->name);
}

static void lock_text(lock* l, text* t) {
  qsort(l->items, l->count, sizeof *l->items, by_locked_name);
  text_printf(t, "{\n  \"version\": %d,\n  \"packages\": {", LOCK_VERSION);
  for(size_t i = 0; i < l->count; i++) {
    const locked* e = &l->items[i];
    text_puts(t, i ? ",\n    " : "\n    ");
    json_quote(t, e->name);
    text_puts(t, ": {\n      \"version\": ");
    json_quote(t, e->version);
    text_puts(t, ",\n      \"source\": {\n        \"url\": ");
    json_quote(t, e->url);
    text_puts(t, ",\n        \"sha256\": ");
    json_quote(t, e->sha256);
    text_puts(t, "\n      }\n    }");
  }
  text_puts(t, l->count ? "\n  }\n}\n" : "}\n}\n");
}

static int refuse_link(const char* path, int kind) { return kind == 'l'; }

static char* unpacked_root(const char* tmp) {
  char* manifest = path_of("%s/jello.json", tmp);
  int top = is_file(manifest);
  free(manifest);
  if(top) return xstrdup(tmp);
  DIR* d = opendir(tmp);
  if(!d) return NULL;
  char* found = NULL;
  int entries = 0;
  struct dirent* e;
  while((e = readdir(d))) {
    if(strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0) continue;
    entries++;
    free(found);
    found = path_of("%s/%s", tmp, e->d_name);
  }
  closedir(d);
  if(entries != 1 || kind_of(found) != 'd') {
    free(found);
    return NULL;
  }
  return found;
}

/** Returns the package store, `packages/` in JELLO_HOME, else in where the installer puts Jello by
 * default (`~/.jello`, or `%LOCALAPPDATA%\jello` on Windows), or NULL, saying so, when neither is
 * set. Each package is in it as `<name>/<version>/`. */
static char* store_dir(void) {
  const char* home = getenv("JELLO_HOME");
  if(home && *home) return path_of("%s/packages", home);
#ifdef _WIN32
  home = getenv("LOCALAPPDATA");
  if(home && *home) return path_of("%s/jello/packages", home);
#else
  home = getenv("HOME");
  if(home && *home) return path_of("%s/.jello/packages", home);
#endif
  fputs("jlo_tool: set JELLO_HOME, the directory that holds the package store\n", stderr);
  return NULL;
}

/** Where the store's copy of a package came from, as `<version>.json` beside it records: the
 * archive `url` with SHA-256 `sha256`, or the directory `path` it was installed from. */
typedef struct origin {
  char *url, *sha256, *path;
} origin;

static void origin_free(origin* o) {
  free(o->url);
  free(o->sha256);
  free(o->path);
}

// Reads the origin of the store's copy `stored`; a field it does not record is left NULL.
static void origin_read(const char* stored, origin* o) {
  char* path = path_of("%s.json", stored);
  json* j = is_file(path) ? json_parse(path, 0) : NULL;
  const char *url = json_string_at(j, "url"), *sha = json_string_at(j, "sha256");
  const char* from = json_string_at(j, "path");
  o->url = url ? xstrdup(url) : NULL;
  o->sha256 = sha ? xstrdup(sha) : NULL;
  o->path = from ? xstrdup(from) : NULL;
  json_free(j);
  free(path);
}

// Records origin `o` of the store's copy `stored`, each of its fields that is set.
static int origin_write(const char* stored, const origin* o) {
  const char* const keys[] = {"url", "sha256", "path"};
  const char* const values[] = {o->url, o->sha256, o->path};
  text t = {0};
  text_puts(&t, "{");
  for(size_t i = 0; i < sizeof keys / sizeof *keys; i++) {
    if(!values[i]) continue;
    if(t.len > 1) text_puts(&t, ", ");
    json_quote(&t, keys[i]);
    text_puts(&t, ": ");
    json_quote(&t, values[i]);
  }
  text_puts(&t, "}\n");
  char* path = path_of("%s.json", stored);
  int ok = write_file(path, t.data, t.len);
  free(path);
  free(t.data);
  return ok;
}

/** Returns a new directory in `dir`, a package's directory of the store, named after `kind`, for a
 * copy to be made in before store_put publishes it; or NULL, saying why. */
static char* store_temp(const char* dir, const char* kind) {
  char* tmp = path_of("%s/.%s.XXXXXX", dir, kind);
  if(make_temp_dir(tmp)) return tmp;
  fprintf(stderr, "jlo_tool: cannot make %s: %s\n", tmp, strerror(errno));
  free(tmp);
  return NULL;
}

/** Returns where the store keeps the copy of version `version` of a package fetched from `url`,
 * in `dir`, the package's directory of the store: `<version>+<hash of url>`, so that copies of one
 * version from different archives, and a copy installed from a directory, as `<version>`, never
 * replace one another. */
static char* archive_copy(const char* dir, const char* version, const char* url) {
  char hex[65];
  sha256_hex((const unsigned char*)url, strlen(url), hex);
  return path_of("%s/%s+%.12s", dir, version, hex);
}

/** Moves directory `from` to `dest` in the store, replacing any copy there, and records its origin
 * `o` beside it, as `<dest>.json`; a copy whose record could not be written has none.
 * @return whether it did, saying why when not */
static int store_put(const char* dest, const char* from, const origin* o) {
  char* record = path_of("%s.json", dest);
  int ok = remove_tree(dest) && remove_tree(record);
  free(record);
  if(ok && rename(from, dest) != 0) {
    fprintf(stderr, "jlo_tool: cannot move %s to %s: %s\n", from, dest, strerror(errno));
    ok = 0;
  }
  return ok && origin_write(dest, o);
}

/** Fetches archive dependency `d` into `dir`, its directory of the package store, as archive_copy
 * names it, which `*stored` is then set to, recording where it came from beside it; the archive
 * must have SHA-256 `pinned` when that is not NULL. */
static int fetch(const dep* d, const char* dir, const char* pinned, locked* entry, json** manifest,
                 char** stored) {
  char *tmp = NULL, *zip = NULL, *root = NULL;
  const char* version = NULL;
  int ok = 0;
  char sha[65];
  char* curl[] = {"curl", "-fsSL", "--retry", "2", "-o", NULL, d->source, NULL};
#ifdef _WIN32
  char system_tar[MAX_PATH];
  UINT dir_len = GetSystemDirectoryA(system_tar, MAX_PATH);
  char* tar = "tar";
  if(dir_len > 0 && dir_len + sizeof "\\tar.exe" <= MAX_PATH) {
    strcat(system_tar, "\\tar.exe");
    tar = system_tar;
  }
  char* unzip[] = {tar, "-xf", NULL, "-C", NULL, NULL};
#else
  char* unzip[] = {"unzip", "-q", NULL, "-d", NULL, NULL};
#endif
  if(!(tmp = store_temp(dir, "fetch"))) goto done;
  // The archive and where it unpacks are named after the new directory.
  unzip[4] = tmp;
  curl[5] = unzip[2] = zip = path_of("%s.zip", tmp);
  // curl can report success without writing anything, as for a file:// URL with --retry.
  if(!run(curl) || !is_file(zip)) {
    fprintf(stderr, "jlo_tool: cannot fetch %s for %s\n", d->source, d->name);
    goto done;
  }
  if(!file_sha256(zip, sha)) goto done;
  if(pinned && strcmp(sha, pinned) != 0) {
    fprintf(stderr, "jlo_tool: %s has SHA-256 %s, but jello.lock pins %s for %s\n", d->source, sha,
            pinned, d->name);
    goto done;
  }
  if(!run(unzip)) {
    fprintf(stderr, "jlo_tool: cannot unpack %s for %s\n", d->source, d->name);
    goto done;
  }
  if(walk(tmp, refuse_link) != 0) {
    fprintf(stderr, "jlo_tool: %s holds a symbolic link; packages may not\n", d->source);
    goto done;
  }
  if(!(root = unpacked_root(tmp))) {
    fprintf(stderr, "jlo_tool: %s holds no package (one directory, with jello.json)\n", d->source);
    goto done;
  }
  if(!package_is(root, d->source, d->name, d->version, manifest)) goto done;
  version = json_string_at(*manifest, "version");
  if(!valid_ref(version)) {
    fprintf(stderr, "jlo_tool: %s holds %s with a bad version \"%s\"\n", d->source, d->name,
            version);
    goto done;
  }
  *stored = archive_copy(dir, version, d->source);
  if(!store_put(*stored, root, &(origin){.url = d->source, .sha256 = sha})) {
    free(*stored);
    *stored = NULL;
    goto done;
  }
  *entry = locked_new(d->name, version, d->source, sha);
  fprintf(stderr, "fetched %s %s\n", d->name, entry->version);
  ok = 1;
done:
  if(!ok && *manifest) {
    json_free(*manifest);
    *manifest = NULL;
  }
  if(tmp) remove_tree(tmp);
  if(zip) remove_tree(zip);
  free(root);
  free(tmp);
  free(zip);
  return ok;
}

#ifdef _WIN32
typedef struct mount_point {
  DWORD tag;
  WORD data_len, reserved;
  WORD substitute_at, substitute_len, print_at, print_len;
  WCHAR names[1];
} mount_point;
#endif

static int read_link(const char* path, char* out, size_t cap) {
#ifdef _WIN32
  if(kind_of(path) != 'l') return 0;
  HANDLE h = CreateFileA(path, 0, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
                         OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL);
  if(h == INVALID_HANDLE_VALUE) return 0;
  DWORD n = GetFinalPathNameByHandleA(h, out, (DWORD)cap, FILE_NAME_NORMALIZED);
  CloseHandle(h);
  if(n == 0 || n >= cap) return 0;
  if(strncmp(out, "\\\\?\\", 4) == 0) memmove(out, out + 4, n - 3);
  jello_slashes_forward(out);
  return 1;
#else
  ssize_t n = readlink(path, out, cap - 1);
  if(n < 0) return 0;
  out[n] = '\0';
  return 1;
#endif
}

static int make_link(const char* dest, const char* target, const char* link_text) {
#ifdef _WIN32
  char full[PATH_MAX];
  WCHAR wide[PATH_MAX];
  int n = jello_real_path(target, full, sizeof full)
              ? MultiByteToWideChar(CP_UTF8, 0, full, -1, wide, PATH_MAX) - 1
              : -1;
  if(n <= 0) return errno = ENOENT, -1;
  for(int i = 0; i < n; i++)
    if(wide[i] == L'/') wide[i] = L'\\';
  size_t substitute = (size_t)(n + 4) * sizeof(WCHAR), print = (size_t)n * sizeof(WCHAR);
  size_t data = 8 + substitute + sizeof(WCHAR) + print + sizeof(WCHAR);
  mount_point* m = (mount_point*)calloc(1, 8 + data);
  if(!m) return errno = ENOMEM, -1;
  m->tag = IO_REPARSE_TAG_MOUNT_POINT;
  m->data_len = (WORD)data;
  m->substitute_len = (WORD)substitute;
  m->print_at = (WORD)(substitute + sizeof(WCHAR));
  m->print_len = (WORD)print;
  memcpy(m->names, L"\\??\\", 4 * sizeof(WCHAR));
  memcpy(m->names + 4, wide, print);
  memcpy((char*)m->names + m->print_at, wide, print);
  int ok = CreateDirectoryA(dest, NULL) != 0;
  HANDLE h = ok ? CreateFileA(dest, GENERIC_WRITE, 0, NULL, OPEN_EXISTING,
                              FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, NULL)
                : INVALID_HANDLE_VALUE;
  DWORD bytes = 0;
  ok = h != INVALID_HANDLE_VALUE &&
       DeviceIoControl(h, FSCTL_SET_REPARSE_POINT, m, (DWORD)(8 + data), NULL, 0, &bytes, NULL);
  DWORD why = ok ? 0 : GetLastError();
  if(h != INVALID_HANDLE_VALUE) CloseHandle(h);
  if(!ok) RemoveDirectoryA(dest);
  free(m);
  (void)link_text;
  if(ok) return 0;
  errno = why == ERROR_NOT_SUPPORTED || why == ERROR_INVALID_FUNCTION ? ENOTSUP : EACCES;
  return -1;
#else
  (void)target;
  return symlink(link_text, dest);
#endif
}

/** Makes `dest` a link to directory `target`, written as `link_text`, unless it is one already,
 * replacing whatever was there.
 * @return 1 when it makes the link, 0 when it was there already, or -1, saying why, on failure */
static int link_dir(const char* dest, const char* target, const char* link_text) {
  char now[PATH_MAX];
#ifdef _WIN32
  char want[PATH_MAX];
  int same = read_link(dest, now, sizeof now) && jello_real_path(target, want, sizeof want) &&
             _stricmp(now, want) == 0;
#else
  int same = read_link(dest, now, sizeof now) && strcmp(now, link_text) == 0;
#endif
  if(same) return 0;
  if(!remove_tree(dest)) return -1;
  if(make_link(dest, target, link_text) != 0) {
    fprintf(stderr, "jlo_tool: cannot link %s: %s\n", dest, strerror(errno));
    return -1;
  }
  return 1;
}

static int link_path(const dep* d, const char* root, const char* dest, json** manifest,
                     int* changed) {
  int absolute = jello_path_root_len(d->source) > 0;
  char* target = absolute ? xstrdup(d->source) : path_of("%s/%s", root, d->source);
  char* link = absolute ? xstrdup(d->source) : path_of("../%s", d->source);
  int made =
      package_is(target, d->source, d->name, NULL, manifest) ? link_dir(dest, target, link) : -1;
  int ok = made >= 0;
  if(made > 0) {
    fprintf(stderr, "linked %s to %s\n", d->name, d->source);
    *changed = 1;
  }
  free(target);
  free(link);
  return ok;
}

/** Links `dest` to the package store's copy of archive dependency `d`, and adds its lock entry
 * to `now`. A version that `pin` pins is the archive it pins, fetched from `d`'s URL with its
 * SHA-256; a version nothing pins is the copy installed from a directory, if any, which has no
 * archive to pin, and else the archive. The store's copy of the archive is used as it is when it
 * matches; otherwise `d` is fetched into the store first. */
static int from_store(const dep* d, const char* store, const locked* pin, const char* dest,
                      json** manifest, lock* now, int* changed) {
  const char* version = d->version ? d->version : pin ? pin->version : NULL;
  char* dir = path_of("%s/%s", store, d->name);
  char* installed = version ? path_of("%s/%s", dir, version) : NULL;
  char* stored = NULL;
  origin local = {0}, o = {0};
  locked entry = {0};
  int ok = 0, reused = 0;
  if(installed && package_is(installed, NULL, d->name, version, NULL))
    origin_read(installed, &local);
  if(local.path && !pin) {
    fprintf(stderr, "using %s %s installed from %s\n", d->name, version, local.path);
    stored = installed;
    installed = NULL;
    ok = package_is(stored, NULL, d->name, version, manifest);
  } else {
    if(local.path)
      fprintf(stderr, "jello.lock pins %s %s, so the copy installed from %s is not used\n", d->name,
              version, local.path);
    stored = version ? archive_copy(dir, version, d->source) : NULL;
    if(stored && package_is(stored, NULL, d->name, version, manifest)) origin_read(stored, &o);
    if(o.url && o.sha256 && strcmp(o.url, d->source) == 0 &&
       (!pin || strcmp(pin->sha256, o.sha256) == 0)) {
      entry = locked_new(d->name, version, d->source, o.sha256);
      ok = reused = 1;
    } else {
      json_free(*manifest);
      *manifest = NULL;
      free(stored);
      stored = NULL;
      ok = make_path(dir) && fetch(d, dir, pin ? pin->sha256 : NULL, &entry, manifest, &stored);
      *changed |= ok;
    }
  }
  int made = ok ? link_dir(dest, stored, stored) : -1;
  ok = made >= 0;
  if(made > 0) {
    if(reused) fprintf(stderr, "linked %s %s\n", d->name, version);
    *changed = 1;
  }
  if(ok && entry.name) {
    now->items = xrealloc(now->items, (now->count + 1) * sizeof *now->items);
    now->items[now->count++] = entry;
  } else if(entry.name) {
    locked_free(&entry);
  }
  origin_free(&local);
  origin_free(&o);
  free(installed);
  free(stored);
  free(dir);
  return ok;
}

static int prune(const char* packages, const deps* wanted, int* changed) {
  DIR* dir = opendir(packages);
  if(!dir) return 1;
  int ok = 1;
  struct dirent* e;
  while(ok && (e = readdir(dir))) {
    int needed = e->d_name[0] == '.';
    for(size_t i = 0; i < wanted->count && !needed; i++)
      needed = strcmp(wanted->items[i].name, e->d_name) == 0;
    if(needed) continue;
    char* path = path_of("%s/%s", packages, e->d_name);
    ok = remove_tree(path);
    free(path);
    if(ok) {
      fprintf(stderr, "removed %s\n", e->d_name);
      *changed = 1;
    }
  }
  closedir(dir);
  return ok;
}

static int get_deps(const char* root) {
  char* manifest_path = path_of("%s/jello.json", root);
  char* lock_path = path_of("%s/jello.lock", root);
  char* packages = path_of("%s/packages", root);
  char* store = NULL;
  json* manifest = NULL;
  lock old = {0}, now = {0};
  deps queue = {0};
  int ok = 0, changed = 0;
  if(!is_file(manifest_path)) {
    fprintf(stderr, "jlo_tool: no jello.json in %s (jlo_tool init makes one)\n", root);
    goto done;
  }
  if(!(manifest = json_read(manifest_path)) || !lock_read(lock_path, &old)) goto done;
  if(!json_string_at(manifest, "name")) {
    fprintf(stderr, "jlo_tool: %s has no \"name\"\n", manifest_path);
    goto done;
  }
  if(!manifest_deps(manifest, manifest_path, "jello.json", 1, &queue) ||
     (queue.count && !make_dir(packages)))
    goto done;
  for(size_t i = 0; i < queue.count; i++) {
    const dep* d = &queue.items[i];
    const dep* first = NULL;
    for(size_t k = 0; k < i && !first; k++)
      if(strcmp(queue.items[k].name, d->name) == 0) first = &queue.items[k];
    if(first) {
      if(first->kind == d->kind && strcmp(first->source, d->source) == 0) continue;
      fprintf(
          stderr,
          "jlo_tool: %s asks for %s from %s, and %s from %s; there is one copy of each package\n",
          first->by, d->name, first->source, d->by, d->source);
      goto done;
    }
    char* dest = path_of("%s/%s", packages, d->name);
    json* pm = NULL;
    int got;
    if(d->kind == DEP_PATH) {
      got = link_path(d, root, dest, &pm, &changed);
    } else {
      locked* pin = lock_find(&old, d->name);
      if(pin && strcmp(pin->url, d->source) != 0) pin = NULL;
      got =
          (store || (store = store_dir())) && from_store(d, store, pin, dest, &pm, &now, &changed);
    }
    char* where = path_of("%s/jello.json", dest);
    got = got && manifest_deps(pm, where, d->name, 0, &queue);
    free(where);
    free(dest);
    json_free(pm);
    if(!got) goto done;
  }
  if(!prune(packages, &queue, &changed)) goto done;
  text t = {0};
  lock_text(&now, &t);
  size_t len = 0;
  char* before = read_file(lock_path, &len);
  if((now.count || before) && !(before && len == t.len && memcmp(before, t.data, len) == 0)) {
    ok = write_file(lock_path, t.data, t.len);
    changed = 1;
  } else {
    ok = 1;
  }
  free(before);
  free(t.data);
  if(ok && !changed) fputs("dependencies up to date\n", stderr);
done:
  json_free(manifest);
  lock_free(&old);
  lock_free(&now);
  deps_free(&queue);
  free(manifest_path);
  free(lock_path);
  free(packages);
  free(store);
  return ok ? 0 : 1;
}

/** Installs the package in directory `from` into the package store as its name and version,
 * replacing any copy there, so that projects that ask for that version use it; what tools make in
 * a project, `build`, `packages`, `tmp` and `log`, is left out. */
static int install_package(const char* from) {
  static const char* const made[] = {"build", "packages", "tmp", "log", NULL};
  char* manifest_path = path_of("%s/jello.json", from);
  json* manifest = NULL;
  char *store = NULL, *dir = NULL, *tmp = NULL, *dest = NULL;
  char real[PATH_MAX];
  int ok = 0;
  if(!is_file(manifest_path)) {
    fprintf(stderr, "jlo_tool: %s is not a package: it has no jello.json\n", from);
    goto done;
  }
  const char *name, *version;
  if(!(manifest = json_read(manifest_path)) ||
     !package_identity(manifest, manifest_path, &name, &version))
    goto done;
  if(!jello_real_path(from, real, sizeof real)) {
    fprintf(stderr, "jlo_tool: %s: %s\n", from, strerror(errno ? errno : ENOENT));
    goto done;
  }
  if(!(store = store_dir())) goto done;
  dir = path_of("%s/%s", store, name);
  if(!make_path(dir)) goto done;
  dest = path_of("%s/%s", dir, version);
  if(!(tmp = store_temp(dir, "install")) || !copy_tree(from, tmp, made) ||
     !store_put(dest, tmp, &(origin){.path = real}))
    goto done;
  fprintf(stderr, "installed %s %s from %s\n", name, version, real);
  ok = 1;
done:
  if(tmp && !ok) remove_tree(tmp);
  json_free(manifest);
  free(manifest_path);
  free(store);
  free(dir);
  free(tmp);
  free(dest);
  return ok ? 0 : 1;
}

static int write_new(const char* path, const char* body) {
  if(kind_of(path)) return 1;
  return write_file(path, body, strlen(body));
}

static int init(const char* dir, const char* name) {
  char* manifest = path_of("%s/jello.json", dir);
  char* src = path_of("%s/src", dir);
  char* main_path = path_of("%s/src/Main.jello", dir);
  char* ignore = path_of("%s/.gitignore", dir);
  char resolved[PATH_MAX];
  text t = {0};
  int ok = 0;
  if(!make_dir(dir)) goto done;
  if(is_file(manifest)) {
    fprintf(stderr, "jlo_tool: %s is already a project: it has jello.json\n", dir);
    goto done;
  }
  if(!name) {
    if(!jello_real_path(dir, resolved, sizeof resolved)) {
      fprintf(stderr, "jlo_tool: %s: %s\n", dir, strerror(errno ? errno : ENOENT));
      goto done;
    }
    const char* slash = jello_last_slash(resolved);
    name = slash ? slash + 1 : resolved;
  }
  if(!valid_name(name)) {
    fprintf(
        stderr,
        "jlo_tool: \"%s\" cannot name a package (letters, digits, '.', '_' and '-'); give --name\n",
        name);
    goto done;
  }
  text_puts(&t, "{\n  \"name\": ");
  json_quote(&t, name);
  text_puts(&t, ",\n  \"version\": \"0.1.0\",\n  \"dependencies\": {}\n}\n");
  ok = make_dir(src) &&
       write_new(main_path, "// The program's last value is its output.\n\"Hello, world!\"\n") &&
       write_new(ignore, "/build/\n/packages/\n") && write_file(manifest, t.data, t.len);
  if(ok)
    fprintf(stderr, "made %s in %s: jlo_tool get-deps fetches what jello.json depends on\n", name,
            dir);
done:
  free(t.data);
  free(manifest);
  free(src);
  free(main_path);
  free(ignore);
  return ok ? 0 : 1;
}

int jlo_get_deps_main(int argc, char** argv) {
  if(argc > 1 || (argc == 1 && argv[0][0] == '-')) {
    fputs("usage: jlo_tool get-deps [DIR]\n", stderr);
    return 2;
  }
  return get_deps(argc ? argv[0] : ".");
}

int jlo_install_package_main(int argc, char** argv) {
  if(argc > 1 || (argc == 1 && argv[0][0] == '-')) {
    fputs("usage: jlo_tool install-package [DIR]\n", stderr);
    return 2;
  }
  return install_package(argc ? argv[0] : ".");
}

int jlo_init_main(int argc, char** argv) {
  const char* dir = NULL;
  const char* name = NULL;
  for(int i = 0; i < argc; i++) {
    if(strcmp(argv[i], "--name") == 0 && i + 1 < argc) name = argv[++i];
    else if(argv[i][0] != '-' && !dir) dir = argv[i];
    else {
      fputs("usage: jlo_tool init [DIR] [--name NAME]\n", stderr);
      return 2;
    }
  }
  return init(dir ? dir : ".", name);
}
