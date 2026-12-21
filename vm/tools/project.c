// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) Jahred Love. All rights reserved.

/** @file
 * What jlo_tool's project commands share (project.h): text, files, JSON, SHA-256 and running
 * programs. */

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

#ifndef _WIN32
#include <sys/wait.h>
#include <unistd.h>
#endif

void* xrealloc(void* p, size_t n) {
  void* q = realloc(p, n ? n : 1);
  if(!q) {
    fputs("jlo_tool: out of memory\n", stderr);
    exit(1);
  }
  return q;
}

char* xstrdup(const char* s) {
  size_t n = strlen(s) + 1;
  return memcpy(xrealloc(NULL, n), s, n);
}

void text_add(text* t, const char* s, size_t n) {
  if(t->len + n + 1 > t->cap) {
    t->cap = (t->len + n + 1) * 2;
    t->data = xrealloc(t->data, t->cap);
  }
  memcpy(t->data + t->len, s, n);
  t->len += n;
  t->data[t->len] = '\0';
}

void text_puts(text* t, const char* s) { text_add(t, s, strlen(s)); }

static char* vformat(const char* format, va_list ap) {
  va_list again;
  va_copy(again, ap);
  int n = vsnprintf(NULL, 0, format, ap);
  if(n < 0) {
    fputs("jlo_tool: cannot format text\n", stderr);
    exit(1);
  }
  char* s = xrealloc(NULL, (size_t)n + 1);
  vsnprintf(s, (size_t)n + 1, format, again);
  va_end(again);
  return s;
}

void text_printf(text* t, const char* format, ...) {
  va_list ap;
  va_start(ap, format);
  char* s = vformat(format, ap);
  va_end(ap);
  text_puts(t, s);
  free(s);
}

char* path_of(const char* format, ...) {
  va_list ap;
  va_start(ap, format);
  char* s = vformat(format, ap);
  va_end(ap);
  return s;
}

char* read_file(const char* path, size_t* len) {
  FILE* f = fopen(path, "rb");
  if(!f) return NULL;
  text t = {0};
  char buf[65536];
  size_t n;
  while((n = fread(buf, 1, sizeof buf, f)) > 0) text_add(&t, buf, n);
  int failed = ferror(f);
  fclose(f);
  if(failed) {
    free(t.data);
    errno = EIO;
    return NULL;
  }
  if(!t.data) text_add(&t, "", 0);
  if(len) *len = t.len;
  return t.data;
}

int write_file(const char* path, const char* data, size_t len) {
  FILE* f = fopen(path, "wb");
  if(!f) {
    fprintf(stderr, "jlo_tool: cannot write %s: %s\n", path, strerror(errno));
    return 0;
  }
  int ok = fwrite(data, 1, len, f) == len;
  ok = (fclose(f) == 0) && ok;
  if(!ok) fprintf(stderr, "jlo_tool: cannot write %s\n", path);
  return ok;
}

int is_file(const char* path) {
  struct stat st;
  return stat(path, &st) == 0 && S_ISREG(st.st_mode);
}

typedef struct json_parser {
  const char* s;
  size_t len, at;
  const char* error;
} json_parser;

void json_free(json* j) {
  if(!j) return;
  for(size_t i = 0; i < j->count; i++) {
    if(j->keys) free(j->keys[i]);
    json_free(j->items[i]);
  }
  free(j->keys);
  free(j->items);
  free(j->string);
  free(j);
}

static void json_space(json_parser* p) {
  while(p->at < p->len && strchr(" \t\r\n", p->s[p->at])) p->at++;
}

static char* json_string(json_parser* p) {
  if(p->at >= p->len || p->s[p->at] != '"') {
    p->error = "expected a string";
    return NULL;
  }
  p->at++;
  text t = {0};
  text_add(&t, "", 0);
  while(p->at < p->len && p->s[p->at] != '"') {
    unsigned char c = (unsigned char)p->s[p->at++];
    if(c < 0x20) {
      p->error = "control character in a string";
      free(t.data);
      return NULL;
    }
    if(c != '\\') {
      char ch = (char)c;
      text_add(&t, &ch, 1);
      continue;
    }
    if(p->at >= p->len) break;
    char e = p->s[p->at++];
    const char* plain = strchr("\"\\/bfnrt", e);
    if(plain && e != '\0') {
      char ch = "\"\\/\b\f\n\r\t"[plain - "\"\\/bfnrt"];
      text_add(&t, &ch, 1);
      continue;
    }
    if(e != 'u' || p->at + 4 > p->len) {
      p->error = "bad escape in a string";
      free(t.data);
      return NULL;
    }
    unsigned code = 0;
    for(int k = 0; k < 4; k++) {
      char h = p->s[p->at++];
      unsigned v = h >= '0' && h <= '9'   ? (unsigned)(h - '0')
                   : h >= 'a' && h <= 'f' ? (unsigned)(h - 'a' + 10)
                   : h >= 'A' && h <= 'F' ? (unsigned)(h - 'A' + 10)
                                          : 16u;
      if(v == 16) {
        p->error = "bad \\u escape in a string";
        free(t.data);
        return NULL;
      }
      code = code * 16 + v;
    }
    // Surrogates are not paired here; manifests are ASCII in practice.
    char out[3];
    size_t n;
    if(code < 0x80) {
      out[0] = (char)code;
      n = 1;
    } else if(code < 0x800) {
      out[0] = (char)(0xC0 | (code >> 6));
      out[1] = (char)(0x80 | (code & 0x3F));
      n = 2;
    } else {
      out[0] = (char)(0xE0 | (code >> 12));
      out[1] = (char)(0x80 | ((code >> 6) & 0x3F));
      out[2] = (char)(0x80 | (code & 0x3F));
      n = 3;
    }
    text_add(&t, out, n);
  }
  if(p->at >= p->len) {
    p->error = "unterminated string";
    free(t.data);
    return NULL;
  }
  p->at++;
  return t.data;
}

static json* json_new(json_kind kind) {
  json* j = xrealloc(NULL, sizeof *j);
  memset(j, 0, sizeof *j);
  j->kind = kind;
  return j;
}

static void json_push(json* j, char* key, json* item) {
  j->items = xrealloc(j->items, (j->count + 1) * sizeof *j->items);
  if(j->kind == JSON_OBJECT) j->keys = xrealloc(j->keys, (j->count + 1) * sizeof *j->keys);
  if(key) j->keys[j->count] = key;
  j->items[j->count++] = item;
}

static json* json_value(json_parser* p, int depth) {
  json_space(p);
  if(depth > 64) {
    p->error = "nested too deeply";
    return NULL;
  }
  if(p->at >= p->len) {
    p->error = "unexpected end";
    return NULL;
  }
  char c = p->s[p->at];
  if(c == '{' || c == '[') {
    p->at++;
    json* j = json_new(c == '{' ? JSON_OBJECT : JSON_ARRAY);
    char close = c == '{' ? '}' : ']';
    json_space(p);
    if(p->at < p->len && p->s[p->at] == close) {
      p->at++;
      return j;
    }
    for(;;) {
      char* key = NULL;
      json_space(p);
      if(j->kind == JSON_OBJECT) {
        if(!(key = json_string(p))) break;
        json_space(p);
        if(p->at >= p->len || p->s[p->at] != ':') {
          p->error = "expected ':'";
          free(key);
          break;
        }
        p->at++;
      }
      json* item = json_value(p, depth + 1);
      if(!item) {
        free(key);
        break;
      }
      json_push(j, key, item);
      json_space(p);
      if(p->at < p->len && p->s[p->at] == ',') {
        p->at++;
        continue;
      }
      if(p->at < p->len && p->s[p->at] == close) {
        p->at++;
        return j;
      }
      p->error = close == '}' ? "expected ',' or '}'" : "expected ',' or ']'";
      break;
    }
    json_free(j);
    return NULL;
  }
  if(c == '"') {
    char* s = json_string(p);
    if(!s) return NULL;
    json* j = json_new(JSON_STRING);
    j->string = s;
    return j;
  }
  static const char* const WORDS[] = {"null", "true", "false"};
  for(size_t w = 0; w < 3; w++) {
    size_t n = strlen(WORDS[w]);
    if(p->len - p->at >= n && memcmp(p->s + p->at, WORDS[w], n) == 0) {
      p->at += n;
      json* j = json_new(w == 0 ? JSON_NULL : JSON_BOOL);
      if(w) j->string = xstrdup(WORDS[w]);
      return j;
    }
  }
  size_t start = p->at;
  while(p->at < p->len && strchr("+-0123456789.eE", p->s[p->at])) p->at++;
  if(p->at == start) {
    p->error = "unexpected character";
    return NULL;
  }
  json* j = json_new(JSON_NUMBER);
  j->string = xrealloc(NULL, p->at - start + 1);
  memcpy(j->string, p->s + start, p->at - start);
  j->string[p->at - start] = '\0';
  return j;
}

json* json_parse(const char* path, int loud) {
  size_t len;
  char* s = read_file(path, &len);
  if(!s) {
    if(loud) fprintf(stderr, "jlo_tool: cannot read %s: %s\n", path, strerror(errno));
    return NULL;
  }
  json_parser p = {s, len, 0, NULL};
  json* j = json_value(&p, 0);
  json_space(&p);
  if(j && p.at != p.len) {
    p.error = "text after the value";
    json_free(j);
    j = NULL;
  }
  if(!j && loud)
    fprintf(stderr, "jlo_tool: %s: invalid JSON at byte %zu: %s\n", path, p.at, p.error);
  free(s);
  return j;
}

json* json_read(const char* path) { return json_parse(path, 1); }

json* json_get(const json* j, const char* key) {
  if(!j || j->kind != JSON_OBJECT) return NULL;
  for(size_t i = 0; i < j->count; i++)
    if(strcmp(j->keys[i], key) == 0) return j->items[i];
  return NULL;
}

const char* json_string_at(const json* j, const char* key) {
  const json* v = json_get(j, key);
  return v && v->kind == JSON_STRING ? v->string : NULL;
}

void json_quote(text* t, const char* s) {
  text_puts(t, "\"");
  for(; *s; s++) {
    unsigned char c = (unsigned char)*s;
    if(c == '"' || c == '\\') {
      char e[2] = {'\\', (char)c};
      text_add(t, e, 2);
    } else if(c < 0x20) text_printf(t, "\\u%04x", c);
    else text_add(t, s, 1);
  }
  text_puts(t, "\"");
}

static int alnum(char c) {
  return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9');
}

static int valid_word(const char* word, const char* others) {
  if(!alnum(*word)) return 0;
  for(const char* c = word; *c; c++)
    if(!alnum(*c) && !strchr(others, *c)) return 0;
  return 1;
}

int valid_name(const char* name) { return valid_word(name, "._-"); }

int valid_ref(const char* ref) { return valid_word(ref, "._+-"); }

int package_identity(const json* manifest, const char* path, const char** name,
                     const char** version) {
  *name = json_string_at(manifest, "name");
  *version = json_string_at(manifest, "version");
  if(!*name || !valid_name(*name)) {
    fprintf(stderr,
            "jlo_tool: %s: \"name\" must name a package (letters, digits, '.', '_' and '-')\n",
            path);
    return 0;
  }
  if(!*version || !valid_ref(*version)) {
    fprintf(stderr, "jlo_tool: %s: \"version\" must be a version, such as \"0.1.0\"\n", path);
    return 0;
  }
  return 1;
}

// SHA-256, per FIPS 180-4.

static const uint32_t SHA_K[64] = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
    0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
    0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
    0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
    0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
    0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
    0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
    0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2,
};

static uint32_t rotr(uint32_t x, unsigned n) { return (x >> n) | (x << (32 - n)); }

static void sha256_block(uint32_t h[8], const unsigned char* b) {
  uint32_t w[64];
  for(int i = 0; i < 16; i++)
    w[i] = (uint32_t)b[4 * i] << 24 | (uint32_t)b[4 * i + 1] << 16 | (uint32_t)b[4 * i + 2] << 8 |
           b[4 * i + 3];
  for(int i = 16; i < 64; i++) {
    uint32_t s0 = rotr(w[i - 15], 7) ^ rotr(w[i - 15], 18) ^ (w[i - 15] >> 3);
    uint32_t s1 = rotr(w[i - 2], 17) ^ rotr(w[i - 2], 19) ^ (w[i - 2] >> 10);
    w[i] = w[i - 16] + s0 + w[i - 7] + s1;
  }
  uint32_t a = h[0], bb = h[1], c = h[2], d = h[3], e = h[4], f = h[5], g = h[6], hh = h[7];
  for(int i = 0; i < 64; i++) {
    uint32_t t1 =
        hh + (rotr(e, 6) ^ rotr(e, 11) ^ rotr(e, 25)) + ((e & f) ^ (~e & g)) + SHA_K[i] + w[i];
    uint32_t t2 = (rotr(a, 2) ^ rotr(a, 13) ^ rotr(a, 22)) + ((a & bb) ^ (a & c) ^ (bb & c));
    hh = g;
    g = f;
    f = e;
    e = d + t1;
    d = c;
    c = bb;
    bb = a;
    a = t1 + t2;
  }
  h[0] += a;
  h[1] += bb;
  h[2] += c;
  h[3] += d;
  h[4] += e;
  h[5] += f;
  h[6] += g;
  h[7] += hh;
}

void sha256_hex(const unsigned char* data, size_t len, char hex[65]) {
  uint32_t h[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
                   0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
  size_t i = 0;
  for(; len - i >= 64; i += 64) sha256_block(h, data + i);
  unsigned char tail[128] = {0};
  size_t rest = len - i;
  memcpy(tail, data + i, rest);
  tail[rest] = 0x80;
  size_t blocks = rest + 9 > 64 ? 2 : 1;
  uint64_t bits = (uint64_t)len * 8;
  for(int k = 0; k < 8; k++) tail[blocks * 64 - 1 - (size_t)k] = (unsigned char)(bits >> (8 * k));
  for(size_t k = 0; k < blocks; k++) sha256_block(h, tail + 64 * k);
  for(int k = 0; k < 8; k++) snprintf(hex + 8 * k, 9, "%08x", h[k]);
}

int file_sha256(const char* path, char hex[65]) {
  size_t len;
  char* data = read_file(path, &len);
  if(!data) {
    fprintf(stderr, "jlo_tool: cannot read %s: %s\n", path, strerror(errno));
    return 0;
  }
  sha256_hex((const unsigned char*)data, len, hex);
  free(data);
  return 1;
}

int run_in(char* const argv[], const char* dir) {
#ifdef _WIN32
  char program[PATH_MAX];
  if(jello_find_program(argv[0], program, sizeof program) != 0) {
    fprintf(stderr, "jlo_tool: cannot run %s: %s\n", argv[0], strerror(ENOENT));
    return 0;
  }
  char* line = jello_command_line(argv);
  STARTUPINFOA info;
  PROCESS_INFORMATION made;
  memset(&info, 0, sizeof info);
  info.cb = sizeof info;
  info.dwFlags = STARTF_USESTDHANDLES;
  info.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
  info.hStdOutput = GetStdHandle(STD_OUTPUT_HANDLE);
  info.hStdError = GetStdHandle(STD_ERROR_HANDLE);
  BOOL started =
      line && CreateProcessA(program, line, NULL, NULL, TRUE, 0, NULL, dir, &info, &made);
  free(line);
  if(!started) {
    fprintf(stderr, "jlo_tool: cannot run %s: error %lu\n", argv[0], (unsigned long)GetLastError());
    return 0;
  }
  DWORD code = 1;
  WaitForSingleObject(made.hProcess, INFINITE);
  GetExitCodeProcess(made.hProcess, &code);
  CloseHandle(made.hThread);
  CloseHandle(made.hProcess);
  return code == 0;
#else
  pid_t pid = fork();
  if(pid == 0) {
    if(!dir || chdir(dir) == 0) execvp(argv[0], argv);
    fprintf(stderr, "jlo_tool: cannot run %s: %s\n", argv[0], strerror(errno));
    _exit(127);
  }
  if(pid < 0) {
    fprintf(stderr, "jlo_tool: cannot run %s: %s\n", argv[0], strerror(errno));
    return 0;
  }
  int status;
  while(waitpid(pid, &status, 0) < 0) {
    if(errno != EINTR) {
      fprintf(stderr, "jlo_tool: waiting for %s: %s\n", argv[0], strerror(errno));
      return 0;
    }
  }
  return WIFEXITED(status) && WEXITSTATUS(status) == 0;
#endif
}

int run(char* const argv[]) { return run_in(argv, NULL); }

int kind_of(const char* path) {
#ifdef _WIN32
  DWORD attrs = GetFileAttributesA(path);
  if(attrs == INVALID_FILE_ATTRIBUTES) return 0;
  if(attrs & FILE_ATTRIBUTE_REPARSE_POINT) return 'l';
  return attrs & FILE_ATTRIBUTE_DIRECTORY ? 'd' : 'f';
#else
  struct stat st;
  if(lstat(path, &st) != 0) return 0;
  return S_ISLNK(st.st_mode) ? 'l' : S_ISDIR(st.st_mode) ? 'd' : 'f';
#endif
}

int walk(const char* path, int (*visit)(const char* path, int kind)) {
  int kind = kind_of(path);
  if(kind == 'd') {
    DIR* d = opendir(path);
    if(!d) return -1;
    int r = 0;
    struct dirent* e;
    while(!r && (e = readdir(d))) {
      if(strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0) continue;
      char* child = path_of("%s/%s", path, e->d_name);
      r = walk(child, visit);
      free(child);
    }
    closedir(d);
    if(r) return r;
  }
  return visit(path, kind);
}

static int remove_entry(const char* path, int kind) {
#ifdef _WIN32
  DWORD attrs = GetFileAttributesA(path);
  SetFileAttributesA(path, FILE_ATTRIBUTE_NORMAL);
  if(attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY))
    return RemoveDirectoryA(path) ? 0 : (errno = EACCES, -1);
  return DeleteFileA(path) ? 0 : (errno = EACCES, -1);
#else
  return remove(path);
#endif
}

int remove_tree(const char* path) {
  if(!kind_of(path)) return 1;
  int ok = walk(path, remove_entry) == 0;
  if(!ok) fprintf(stderr, "jlo_tool: cannot remove %s: %s\n", path, strerror(errno));
  return ok;
}

int make_temp_dir(char* template) {
#ifdef _WIN32
  static const char digits[] = "0123456789abcdefghijklmnopqrstuvwxyz";
  char* x = template + strlen(template) - 6;
  uint64_t seed = GetTickCount64() * 1000003u + GetCurrentProcessId();
  for(int tries = 0; tries < 100; tries++) {
    uint64_t v = seed + (uint64_t)tries * 0x9E3779B97F4A7C15ull;
    for(int i = 0; i < 6; i++, v /= 36) x[i] = digits[v % 36];
    if(jello_mkdir(template) == 0) return 1;
    if(errno != EEXIST) return 0;
  }
  errno = EEXIST;
  return 0;
#else
  return mkdtemp(template) != NULL;
#endif
}

int make_dir(const char* path) {
  if(jello_mkdir(path) == 0 || errno == EEXIST) return 1;
  fprintf(stderr, "jlo_tool: cannot make %s: %s\n", path, strerror(errno));
  return 0;
}

// Makes directory `path` and any of its parents that are missing.
int make_path(const char* path) {
  char* p = xstrdup(path);
  char* c = p + jello_path_root_len(p);
  for(c += *c != '\0'; *c; c++) {
    if(!jello_is_slash(*c)) continue;
    char slash = *c;
    *c = '\0';
    int made = make_dir(p);
    *c = slash;
    if(!made) {
      free(p);
      return 0;
    }
  }
  free(p);
  return make_dir(path);
}

/** Copies `src`, a file or a directory, to `dst`, keeping a file's mode.
 * @return 0, saying why, for a symbolic link, which is not copied, or a failed copy */
int copy_entry(const char* src, const char* dst) {
  int kind = kind_of(src);
  if(kind == 'l') {
    fprintf(stderr, "jlo_tool: %s is a symbolic link, which is not copied\n", src);
    return 0;
  }
  if(kind == 'd') return make_dir(dst) && copy_tree(src, dst, NULL);
  size_t len;
  char* data = read_file(src, &len);
  if(!data)
    fprintf(stderr, "jlo_tool: cannot read %s: %s\n", src, strerror(errno ? errno : ENOENT));
  int ok = data && write_file(dst, data, len);
#ifndef _WIN32
  struct stat st;
  if(ok && stat(src, &st) == 0) chmod(dst, st.st_mode & 0777);
#endif
  free(data);
  return ok;
}

/** Copies directory `from` into the existing directory `to`, but for names that start with `.`
 * and, at the top, those in `skip`, a NULL-terminated list, when it is not NULL.
 * @return 0, saying why, for a symbolic link, which is not copied, or a failed copy */
int copy_tree(const char* from, const char* to, const char* const* skip) {
  DIR* dir = opendir(from);
  if(!dir) {
    fprintf(stderr, "jlo_tool: cannot read %s: %s\n", from, strerror(errno));
    return 0;
  }
  int ok = 1;
  struct dirent* e;
  while(ok && (e = readdir(dir))) {
    int skipped = e->d_name[0] == '.';
    for(const char* const* name = skip; name && *name && !skipped; name++)
      skipped = strcmp(e->d_name, *name) == 0;
    if(skipped) continue;
    char* src = path_of("%s/%s", from, e->d_name);
    char* dst = path_of("%s/%s", to, e->d_name);
    ok = copy_entry(src, dst);
    free(src);
    free(dst);
  }
  closedir(dir);
  return ok;
}
