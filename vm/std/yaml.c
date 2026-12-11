// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) Jahred Love. All rights reserved.

/* libyaml's event stream, compactly encoded for std.core.Yaml, which builds the typed tree:
 * 'Y', then per document 'd' ... 'e'. A scalar is 's', whether it is plain, its anchor, tag and
 * text; a sequence '[' and a mapping '{', each with its anchor and tag, end at ']' and '}'; an
 * alias is 'a' and its anchor. Each text is a big-endian u32 length and its bytes, empty when
 * absent. An error is instead 'E', its line and column as u32s, and its text. */

#include "std.h"

#include <yaml.h>

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
  uint8_t* data;
  size_t len;
  size_t cap;
} yaml_out;

static int put(yaml_out* out, const void* data, size_t len) {
  if(len > SIZE_MAX - out->len) return 0;
  size_t need = out->len + len;
  if(need > out->cap) {
    size_t cap = out->cap ? out->cap * 2 : 256;
    while(cap < need) {
      if(cap > SIZE_MAX / 2) return 0;
      cap *= 2;
    }
    void* grown = realloc(out->data, cap);
    if(!grown) return 0;
    out->data = grown;
    out->cap = cap;
  }
  memcpy(out->data + out->len, data, len);
  out->len += len;
  return 1;
}

static int byte(yaml_out* out, uint8_t value) { return put(out, &value, 1); }

static int u32(yaml_out* out, size_t value) {
  if(value > UINT32_MAX) return 0;
  uint8_t encoded[4] = {(uint8_t)(value >> 24), (uint8_t)(value >> 16), (uint8_t)(value >> 8),
                        (uint8_t)value};
  return put(out, encoded, sizeof encoded);
}

static int text(yaml_out* out, const yaml_char_t* value, size_t len) {
  return u32(out, len) && put(out, value, len);
}

static int optional_text(yaml_out* out, const yaml_char_t* value) {
  return value ? text(out, value, strlen((const char*)value)) : u32(out, 0);
}

static int event(yaml_out* out, yaml_event_t* e) {
  switch(e->type) {
    case YAML_SCALAR_EVENT:
      return byte(out, 's') && byte(out, e->data.scalar.style == YAML_PLAIN_SCALAR_STYLE) &&
             optional_text(out, e->data.scalar.anchor) && optional_text(out, e->data.scalar.tag) &&
             text(out, e->data.scalar.value, e->data.scalar.length);
    case YAML_ALIAS_EVENT: return byte(out, 'a') && optional_text(out, e->data.alias.anchor);
    case YAML_SEQUENCE_START_EVENT:
      return byte(out, '[') && optional_text(out, e->data.sequence_start.anchor) &&
             optional_text(out, e->data.sequence_start.tag);
    case YAML_SEQUENCE_END_EVENT: return byte(out, ']');
    case YAML_MAPPING_START_EVENT:
      return byte(out, '{') && optional_text(out, e->data.mapping_start.anchor) &&
             optional_text(out, e->data.mapping_start.tag);
    case YAML_MAPPING_END_EVENT: return byte(out, '}');
    case YAML_DOCUMENT_START_EVENT: return byte(out, 'd');
    case YAML_DOCUMENT_END_EVENT: return byte(out, 'e');
    default: return 1;
  }
}

static void error(jdlo_ctx* c, yaml_parser_t* parser) {
  const char* problem = parser->problem ? parser->problem : "invalid YAML";
  yaml_out out = {0};
  size_t len = strlen(problem);
  if(!byte(&out, 'E') || !u32(&out, parser->problem_mark.line + 1) ||
     !u32(&out, parser->problem_mark.column + 1) || !text(&out, (const yaml_char_t*)problem, len))
    jdl_fail(c, "out of memory");
  else jdl_return_bytes_copy(c, out.data, (uint32_t)out.len);
  free(out.data);
}

void std_yaml_parse_events(jdlo_ctx* c) {
  yaml_parser_t parser;
  yaml_event_t e;
  yaml_out out = {0};
  int ok = yaml_parser_initialize(&parser);
  if(!ok) {
    jdl_fail(c, "out of memory");
    return;
  }
  yaml_parser_set_input_string(&parser, jdl_arg_bytes_data(c, 0), jdl_arg_bytes_len(c, 0));
  ok = byte(&out, 'Y');
  while(ok && yaml_parser_parse(&parser, &e)) {
    ok = event(&out, &e);
    int done = e.type == YAML_STREAM_END_EVENT;
    yaml_event_delete(&e);
    if(done) break;
  }
  if(!ok) {
    yaml_parser_delete(&parser);
    free(out.data);
    jdl_fail(c, "out of memory");
    return;
  }
  if(parser.error != YAML_NO_ERROR) {
    free(out.data);
    error(c, &parser);
  } else {
    jdl_return_bytes_copy(c, out.data, (uint32_t)out.len);
    free(out.data);
  }
  yaml_parser_delete(&parser);
}
