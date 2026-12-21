// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) Jahred Love. All rights reserved.

/** @file
 * jlo_tool's release command; makes a project's release, a folder that runs without Jello
 * installed, named `<name>-<version>-<os>-<arch>`: the project's program as a sealed boot image,
 * the libraries it loads in `jdll/` beside it, the assets jello.json's `release` lists, the
 * licences of Jello, the project and the packages it is given in `licenses/`, and `release.json`,
 * which names every file with its SHA-256, archived, with the archive's SHA-256 beside it, unless
 * jello.json says not. It is made and archived beside where it goes, and moved there only once its
 * program loads and the archive is made. */

#include "deps.h"
#include "jello_version.h"
#include "project.h"

#include <jello/internal.h>
#include <jello/internal/platform.h>

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#if defined(__APPLE__)
#define RELEASE_OS "macos"
#elif defined(_WIN32)
#define RELEASE_OS "windows"
#elif defined(__linux__)
#define RELEASE_OS "linux"
#else
#error "jlo_tool does not know this system"
#endif

#if defined(__aarch64__) || defined(_M_ARM64)
#define RELEASE_ARCH "arm64"
#elif defined(__x86_64__) || defined(_M_X64)
#define RELEASE_ARCH "x64"
#else
#error "jlo_tool does not know this processor"
#endif

#ifdef _WIN32
#define DEFAULT_ARCHIVE "zip"
#else
#define DEFAULT_ARCHIVE "tar.gz"
#endif

typedef struct release {
  const char* manifest_path;
  const json* manifest;
  char* dir; /**< The folder the release is made in, in a hidden folder beside where it goes. */
} release;

/** Returns the jello that makes the release: JELLO_VM, else the one beside this jlo_tool, else the
 * one on PATH. */
static char* find_vm(void) {
  const char* named = getenv("JELLO_VM");
  if(named && *named) return xstrdup(named);
  char self[PATH_MAX], dir[PATH_MAX];
  if(jello_self_path(self, sizeof self) && jello_directory_of(self, dir)) {
    char* beside = path_of("%s/jello%s", dir, JELLO_EXE_SUFFIX);
    if(is_file(beside)) return beside;
    free(beside);
  }
  return xstrdup("jello" JELLO_EXE_SUFFIX);
}

// Whether `path` is relative and stays where it starts, with no `..`.
static int stays_inside(const char* path) {
  if(!*path || jello_path_root_len(path) > 0 || jello_is_slash(*path)) return 0;
  for(const char* at = path; *at;) {
    const char* end = at;
    while(*end && !jello_is_slash(*end)) end++;
    if(end - at == 2 && at[0] == '.' && at[1] == '.') return 0;
    at = *end ? end + 1 : end;
  }
  return 1;
}

// Whether the release does not have `to` yet; when it does, it says so.
static int free_in(const release* r, const char* to) {
  char* dest = path_of("%s/%s", r->dir, to);
  int taken = kind_of(dest) != 0;
  if(taken) fprintf(stderr, "jlo_tool: %s: the release already has %s\n", r->manifest_path, to);
  free(dest);
  return !taken;
}

/** Copies `from`, a file or a directory, to `to` in the release, which must not have it yet. */
static int add(const release* r, const char* from, const char* to) {
  char* dest = path_of("%s/%s", r->dir, to);
  char parent[PATH_MAX];
  int ok = free_in(r, to) && jello_directory_of(dest, parent) && make_path(parent) &&
           copy_entry(from, dest);
  free(dest);
  return ok;
}

static int add_assets(const release* r, const char* root) {
  const json* assets = json_get(json_get(r->manifest, "release"), "assets");
  if(!assets) return 1;
  if(assets->kind != JSON_ARRAY) {
    fprintf(stderr, "jlo_tool: %s: \"assets\" must be a list\n", r->manifest_path);
    return 0;
  }
  for(size_t i = 0; i < assets->count; i++) {
    const json* asset = assets->items[i];
    const char *from = asset->kind == JSON_STRING ? asset->string : json_string_at(asset, "from"),
               *to = asset->kind == JSON_STRING ? asset->string : json_string_at(asset, "to");
    if(!to) to = from;
    if(!from || !stays_inside(from) || !stays_inside(to)) {
      fprintf(stderr,
              "jlo_tool: %s: an asset is a path in the project, or {\"from\", \"to\"} with \"to\" "
              "a path in the release; each relative and without \"..\"\n",
              r->manifest_path);
      return 0;
    }
    char* src = path_of("%s/%s", root, from);
    int ok = kind_of(src) != 0;
    if(!ok) fprintf(stderr, "jlo_tool: %s: asset %s is not there\n", r->manifest_path, src);
    ok = ok && add(r, src, to);
    free(src);
    if(!ok) return 0;
  }
  return 1;
}

// How long the licence prefix of file name `name` is, LICENSE, LICENCE or COPYING in any case.
static size_t licence_prefix(const char* name) {
  static const char* const prefixes[] = {"license", "licence", "copying"};
  for(size_t i = 0; i < sizeof prefixes / sizeof *prefixes; i++) {
    size_t n = strlen(prefixes[i]), at = 0;
    while(at < n && tolower((unsigned char)name[at]) == prefixes[i][at]) at++;
    if(at == n) return n;
  }
  return 0;
}

static int by_string(const void* a, const void* b) {
  return strcmp(*(char* const*)a, *(char* const*)b);
}

/** Returns the names in directory `dir`, but for `.` and `..`, in order, counted in `*count`, or
 * NULL, saying why, when it cannot be read. */
static char** sorted_names(const char* dir, size_t* count) {
  DIR* d = opendir(dir);
  if(!d) {
    fprintf(stderr, "jlo_tool: cannot read %s: %s\n", dir, strerror(errno));
    return NULL;
  }
  char** names = xrealloc(NULL, sizeof *names);
  struct dirent* e;
  *count = 0;
  while((e = readdir(d))) {
    if(strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0) continue;
    names = xrealloc(names, (*count + 1) * sizeof *names);
    names[(*count)++] = xstrdup(e->d_name);
  }
  closedir(d);
  qsort(names, *count, sizeof *names, by_string);
  return names;
}

static void free_names(char** names, size_t count) {
  for(size_t i = 0; i < count; i++) free(names[i]);
  free(names);
}

/** Copies the licence files at the top of directory `dir` into `licenses/` of the release, each
 * named `owner` and what follows its prefix, as `LICENSE.md` of `quiver` becomes `quiver.md`, or,
 * when another licence has that name, `owner` and its whole name, as `quiver-COPYING`; warns when
 * there is none. */
static int add_licences(const release* r, const char* dir, const char* owner) {
  size_t count = 0;
  char** names = sorted_names(dir, &count);
  int found = 0, ok = names != NULL;
  for(size_t i = 0; ok && i < count; i++) {
    size_t prefix = licence_prefix(names[i]);
    char* path = path_of("%s/%s", dir, names[i]);
    if(prefix && kind_of(path) == 'f') {
      char* to = path_of("licenses/%s%s", owner, names[i] + prefix);
      char* dest = path_of("%s/%s", r->dir, to);
      if(kind_of(dest) != 0) {
        free(to);
        to = path_of("licenses/%s-%s", owner, names[i]);
      }
      free(dest);
      ok = add(r, path, to);
      found++;
      free(to);
    }
    free(path);
  }
  if(names) free_names(names, count);
  if(ok && !found)
    fprintf(stderr,
            "jlo_tool: warning: %s has no licence file (LICENSE, LICENCE or COPYING) for the "
            "release\n",
            owner);
  return ok;
}

/** Adds the licences of Jello, from `licenses/` beside the directory of `vm`, of the project, and
 * of each package in `packages`, named by its directory. */
static int add_all_licences(const release* r, const char* root, const char* vm, const char* name,
                            char* const* packages, int npackages) {
  char dir[PATH_MAX];
  char* sdk =
      jello_last_slash(vm) && jello_directory_of(vm, dir) ? path_of("%s/../licenses", dir) : NULL;
  char* to = path_of("%s/licenses", r->dir);
  int ok = make_dir(to);
  if(ok && sdk && kind_of(sdk) == 'd') ok = copy_tree(sdk, to, NULL);
  else if(ok)
    fprintf(stderr,
            "jlo_tool: warning: %s has no licenses/ beside its directory, so the release has "
            "none of Jello's\n",
            vm);
  free(sdk);
  free(to);
  ok = ok && add_licences(r, root, name);
  for(int i = 0; ok && i < npackages; i++) {
    const char* slash = jello_last_slash(packages[i]);
    ok = add_licences(r, packages[i], slash ? slash + 1 : packages[i]);
  }
  return ok;
}

/** Adds to `t` each file under `dir`, in order, as `"<path from the release>": "<SHA-256>"`,
 * counting them in `*listed`, so that the first is the one listed when it is 0. */
static int list_files(const char* dir, const char* from, text* t, int* listed) {
  size_t count = 0;
  char** names = sorted_names(dir, &count);
  if(!names) return 0;
  int ok = 1;
  for(size_t i = 0; i < count; i++) {
    char* path = path_of("%s/%s", dir, names[i]);
    char* name = path_of("%s%s%s", from, *from ? "/" : "", names[i]);
    char hex[65];
    if(ok && kind_of(path) == 'd') ok = list_files(path, name, t, listed);
    else if(ok && (ok = file_sha256(path, hex))) {
      text_puts(t, (*listed)++ ? ",\n    " : "\n    ");
      json_quote(t, name);
      text_printf(t, ": \"%s\"", hex);
    }
    free(path);
    free(name);
  }
  free_names(names, count);
  return ok;
}

static int write_record(const release* r, const char* name, const char* version) {
  text t = {0};
  text_puts(&t, "{\n  \"name\": ");
  json_quote(&t, name);
  text_puts(&t, ",\n  \"version\": ");
  json_quote(&t, version);
  text_puts(&t, ",\n  \"os\": \"" RELEASE_OS "\",\n  \"arch\": \"" RELEASE_ARCH
                "\",\n  \"jello\": \"" JELLO_VERSION "\",\n  \"files\": {");
  int listed = 0;
  int ok = list_files(r->dir, "", &t, &listed);
  /* The program is always there, so the list is never empty. */
  text_puts(&t, "\n  }\n}\n");
  char* path = path_of("%s/release.json", r->dir);
  ok = ok && write_file(path, t.data, t.len);
  free(path);
  free(t.data);
  return ok;
}

/** Removes the archives of release `name` in `out`, of each kind, with their SHA-256 files. */
static int remove_archives(const char* out, const char* name) {
  static const char* const kinds[] = {"tar.gz", "zip"};
  int ok = 1;
  for(size_t i = 0; i < sizeof kinds / sizeof *kinds; i++) {
    char* path = path_of("%s/%s.%s", out, name, kinds[i]);
    char* sum = path_of("%s.sha256", path);
    ok = remove_tree(path) && remove_tree(sum) && ok;
    free(path);
    free(sum);
  }
  return ok;
}

/** Archives release `name` in `out` as `file`, `<name>.tar.gz` or `<name>.zip`, which tar tells
 * apart by their ends, with `<file>.sha256` beside it, as sha256sum writes it. */
static int archive(const char* out, const char* name, const char* file) {
#if defined(__APPLE__)
  /* No AppleDouble `._` files for extended attributes. */
  char* argv[] = {"tar", "--no-mac-metadata", "-acf", (char*)file, (char*)name, NULL};
#else
  char* argv[] = {"tar", "-acf", (char*)file, (char*)name, NULL};
#endif
#ifdef __linux__
  /* GNU tar writes no zip. */
  char* zip[] = {"zip", "-qry", (char*)file, (char*)name, NULL};
  char** command = strcmp(file + strlen(file) - 4, ".zip") == 0 ? zip : argv;
#else
  char** command = argv;
#endif
  char* path = path_of("%s/%s", out, file);
  char hex[65];
  int ok = run_in(command, out) && file_sha256(path, hex);
  if(ok) {
    char* sum = path_of("%s.sha256", path);
    char* line = path_of("%s  %s\n", hex, file);
    ok = write_file(sum, line, strlen(line));
    free(line);
    free(sum);
  }
  free(path);
  return ok;
}

// Removes `name` from directory `dir`, when it is there.
static int remove_tree_in(const char* dir, const char* name) {
  char* path = path_of("%s/%s", dir, name);
  int ok = remove_tree(path);
  free(path);
  return ok;
}

// Moves `name` from directory `stage` into directory `out`.
static int move_out(const char* stage, const char* out, const char* name) {
  char* from = path_of("%s/%s", stage, name);
  char* to = path_of("%s/%s", out, name);
  int ok = rename(from, to) == 0;
  if(!ok) fprintf(stderr, "jlo_tool: cannot move %s to %s: %s\n", from, to, strerror(errno));
  free(from);
  free(to);
  return ok;
}

static int release_project(const char* root, const char* module, const char* dirs,
                           const char* out_dir, char* const* packages, int npackages) {
  char* manifest_path = path_of("%s/jello.json", root);
  char* out = out_dir ? xstrdup(out_dir) : path_of("%s/build/release", root);
  json* manifest = NULL;
  char *vm = NULL, *name_full = NULL, *stage = NULL, *program = NULL, *exe = NULL, *file = NULL,
       *sum = NULL;
  release r = {manifest_path, NULL, NULL};
  const char *name, *version;
  int ok = 0;
  if(!(manifest = json_read(manifest_path)) ||
     !package_identity(manifest, manifest_path, &name, &version))
    goto done;
  r.manifest = manifest;
  const json* section = json_get(manifest, "release");
  const json* kind_value = json_get(section, "archive");
  const char* kind =
      kind_value ? (kind_value->kind == JSON_STRING ? kind_value->string : "") : DEFAULT_ARCHIVE;
  if(section && section->kind != JSON_OBJECT) {
    fprintf(stderr, "jlo_tool: %s: \"release\" must be an object\n", manifest_path);
    goto done;
  }
  if(strcmp(kind, "tar.gz") != 0 && strcmp(kind, "zip") != 0 && strcmp(kind, "none") != 0) {
    fprintf(stderr, "jlo_tool: %s: \"archive\" must be \"tar.gz\", \"zip\" or \"none\"\n",
            manifest_path);
    goto done;
  }
  name_full = path_of("%s-%s-" RELEASE_OS "-" RELEASE_ARCH, name, version);
  if(!make_path(out)) goto done;
  stage = path_of("%s/.%s.XXXXXX", out, name_full);
  if(!make_temp_dir(stage)) {
    fprintf(stderr, "jlo_tool: cannot make %s: %s\n", stage, strerror(errno));
    free(stage);
    stage = NULL;
    goto done;
  }
  r.dir = path_of("%s/%s", stage, name_full);
  if(!make_dir(r.dir)) goto done;
  vm = find_vm();
  /* What the manifest names, which may be wrong, before the program, which takes longest. */
  program = path_of("%s%s", name, JELLO_EXE_SUFFIX);
  if(!add_all_licences(&r, root, vm, name, packages, npackages) || !add_assets(&r, root) ||
     !free_in(&r, program) || !free_in(&r, "jdll") || !free_in(&r, "release.json"))
    goto done;
  exe = path_of("%s/%s", r.dir, program);
  char* boot[10] = {vm, "--boot", "--bundle", "--sealed"};
  int at = 4;
  if(dirs) {
    boot[at++] = "--jdll-path";
    boot[at++] = (char*)dirs;
  }
  boot[at++] = "-o";
  boot[at++] = exe;
  boot[at] = (char*)module;
  if(!run(boot)) goto done;
  /* The program must load as it will where it is sent: from its own folder alone. */
  if(!run((char*[]){vm, "--check-boot", exe, NULL})) {
    fprintf(stderr, "jlo_tool: %s does not load from its release, so nothing was released\n",
            module);
    goto done;
  }
  if(!write_record(&r, name, version)) goto done;
  int archived = strcmp(kind, "none") != 0;
  if(archived) {
    file = path_of("%s.%s", name_full, kind);
    sum = path_of("%s.sha256", file);
    if(!archive(stage, name_full, file)) goto done;
  }
  /* Only now is the last release replaced: the folder, then its archive and SHA-256. */
  if(!remove_tree_in(out, name_full) || !remove_archives(out, name_full) ||
     !move_out(stage, out, name_full) ||
     (archived && (!move_out(stage, out, file) || !move_out(stage, out, sum))))
    goto done;
  fprintf(stderr, "released %s in %s%s%s\n", name_full, out, archived ? ", archived as " : "",
          archived ? file : "");
  ok = 1;
done:
  if(stage) remove_tree(stage);
  free(stage);
  free(r.dir);
  json_free(manifest);
  free(manifest_path);
  free(out);
  free(vm);
  free(name_full);
  free(program);
  free(exe);
  free(file);
  free(sum);
  return ok ? 0 : 1;
}

int jlo_release_main(int argc, char** argv) {
  const char *root = NULL, *module = NULL, *dirs = NULL, *out = NULL;
  char** packages = xrealloc(NULL, (size_t)argc * sizeof *packages);
  int npackages = 0, bad = 0;
  for(int i = 0; i < argc && !bad; i++) {
    if(strcmp(argv[i], "--jdll-path") == 0 && i + 1 < argc) dirs = argv[++i];
    else if(strcmp(argv[i], "--out") == 0 && i + 1 < argc) out = argv[++i];
    else if(strcmp(argv[i], "--package") == 0 && i + 1 < argc) packages[npackages++] = argv[++i];
    else if(argv[i][0] != '-' && !root) root = argv[i];
    else if(argv[i][0] != '-' && !module) module = argv[i];
    else bad = 1;
  }
  int status = 2;
  if(bad || !module)
    fputs("usage: jlo_tool release ROOT MODULE [--jdll-path DIRS] [--package DIR]... "
          "[--out DIR]\n",
          stderr);
  else status = release_project(root, module, dirs, out, packages, npackages);
  free(packages);
  return status;
}
