/*
 * SPDX-License-Identifier: LGPL-3.0-only
 *
 * Copyright (C) 2024-2026 Corey Pennycuff
 *
 * This file is part of Ghoti.io Lang-tang.
 *
 * Ghoti.io Lang-tang is free software: you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public License version
 * 3 as published by the Free Software Foundation.
 *
 * Ghoti.io Lang-tang is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU Lesser
 * General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public License
 * along with this program.  If not, see <https://www.gnu.org/licenses/>.
 */

/**
 * @file
 *
 * The one program in this repository that includes ctang (AD-2, AD-16).
 *
 * Usage: oracle_ctang <script|template|run-script|run-template|host-script|host-template> <file>
 *
 * The parse modes (`script`, `template`) parse the file with frozen ctang's own
 * parse entry points and print one line: `ok <node-count>` when it accepts the
 * source (an empty source is `ok 0`, as ctang's NULL meant "nothing to
 * parse"), or `error` when it refuses.
 *
 * The run modes (`run-script`, `run-template`) execute the file through
 * ctang's own interpreter: `gta_program_create_with_flags` and
 * `gta_program_execute` with `GTA_PROGRAM_FLAG_DISABLE_BINARY` (and the
 * environment ignored), so ctang runs the program in its bytecode virtual
 * machine and never in the x86-64 JIT. ctang has exactly those two executors
 * and requires them to agree (language reference section 1); the JIT is left
 * out because it exists on one architecture only and asserts while compiling a
 * program that ctang's own parse tests contain (tests/corpus/script/
 * tests-first-program.tang), where the virtual machine runs it. The bytecode
 * of lang-tang is not involved: only ctang's executor is chosen here. Default
 * libraries and no host extras. The host modes (`host-script`,
 * `host-template`) run the same way with the host fixture's library `h` added
 * to the execution (see the fixture below). Prints
 * either `refused` (the program does not compile) or two lines:
 *
 *     output <hex of the rendered output bytes>
 *     result <kind> <hex of the canonical text>
 *
 * The rendered output is what `gta_unicode_string_render` makes of the output
 * buffer: every segment encoded per its tag. The result is its kind and a
 * canonical text, the same rule tests/oracle/oracle.h applies to lang-tang's
 * result, so that the two lines are comparable byte for byte:
 *
 *  - null, function, library, rng: the empty text;
 *  - bool: `true` or `false`; integer: decimal; float: `%.17g` of the double;
 *  - string: its bytes; error: its message (a marker is its marker text, an
 *    error is its kind and message, never the file and line it came from);
 *  - array: `<n>[` then each element as `<kind>:<hex of its canonical text>`
 *    separated by `;`, a container element being its kind and count only;
 *  - map: the count only (a map's order is D-015, and a key list would make
 *    every map result a ledger row);
 *  - a result pointer that cannot be a heap object: the kind `garbage` (a
 *    program ending in a `use` statement leaves one; D-023).
 *
 * It is run as a child process by tests/oracle/test_oracle.cpp, with a
 * wall-clock kill, so that a ctang crash or hang is a verdict and not the end
 * of the test that asked. Exit status: 0 a verdict was printed; 2 usage; 3 the
 * file could not be read. Anything else (a signal, an abort) is ctang's.
 */

#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <ghoti.io/cutil/memory.h>
#include <ghoti.io/tang/ast/astNodeParseError.h>
#include <ghoti.io/tang/computedValue/computedValueAll.h>
#include <ghoti.io/tang/library/library.h>
#include <ghoti.io/tang/program/executionContext.h>
#include <ghoti.io/tang/program/program.h>
#include <ghoti.io/tang/tang.h>
#include <ghoti.io/tang/tangLanguage.h>
#include <ghoti.io/tang/unicodeString.h>

static char * read_file(const char * path) {
  FILE * file = fopen(path, "rb");
  if (!file) {
    return NULL;
  }
  size_t capacity = 4096;
  size_t length = 0;
  char * buffer = malloc(capacity);
  while (buffer) {
    size_t got = fread(buffer + length, 1, capacity - length - 1, file);
    length += got;
    if (got == 0) {
      break;
    }
    if (capacity - length < 2) {
      capacity *= 2;
      char * grown = realloc(buffer, capacity);
      if (!grown) {
        free(buffer);
        buffer = NULL;
      }
      else {
        buffer = grown;
      }
    }
  }
  if (buffer && ferror(file)) {
    free(buffer);
    buffer = NULL;
  }
  fclose(file);
  if (buffer) {
    buffer[length] = '\0';
  }
  return buffer;
}

static void put_hex(const char * bytes, size_t length) {
  for (size_t i = 0; i < length; ++i) {
    printf("%02x", (unsigned char)bytes[i]);
  }
}

typedef struct {
  const char * kind;
  char * text;      // malloc'd canonical text
  size_t length;
} Canon;

static void canon_set(Canon * c, const char * kind, const char * text, size_t length) {
  c->kind = kind;
  c->text = malloc(length + 1);
  if (!c->text) {
    fprintf(stderr, "oracle_ctang: out of memory\n");
    exit(4);
  }
  memcpy(c->text, text, length);
  c->text[length] = '\0';
  c->length = length;
}

static void canon_format(Canon * c, const char * kind, const char * format, ...) __attribute__((format(printf, 3, 4)));
static void canon_format(Canon * c, const char * kind, const char * format, ...) {
  char buffer[512];
  va_list args;
  va_start(args, format);
  int n = vsnprintf(buffer, sizeof(buffer), format, args);
  va_end(args);
  if (n < 0 || (size_t)n >= sizeof(buffer)) {
    n = (int)sizeof(buffer) - 1;
  }
  canon_set(c, kind, buffer, (size_t)n);
}

static void canon_value(Canon * c, GTA_Computed_Value * v, int depth);

static bool is_point(const GTA_Computed_Value * v);

static const char * kind_name(GTA_Computed_Value * v) {
  if (GTA_COMPUTED_VALUE_IS_NULL(v)) return "null";
  if (GTA_COMPUTED_VALUE_IS_BOOLEAN(v)) return "bool";
  if (GTA_COMPUTED_VALUE_IS_INTEGER(v)) return "integer";
  if (GTA_COMPUTED_VALUE_IS_FLOAT(v)) return "float";
  if (GTA_COMPUTED_VALUE_IS_STRING(v)) return "string";
  if (GTA_COMPUTED_VALUE_IS_ARRAY(v)) return "array";
  if (GTA_COMPUTED_VALUE_IS_MAP(v)) return "map";
  if (GTA_COMPUTED_VALUE_IS_FUNCTION(v) || GTA_COMPUTED_VALUE_IS_FUNCTION_NATIVE(v)) return "function";
  if (GTA_COMPUTED_VALUE_IS_ERROR(v)) return "error";
  if (GTA_COMPUTED_VALUE_IS_LIBRARY(v)) return "library";
  if (GTA_COMPUTED_VALUE_IS_RNG(v)) return "rng";
  if (is_point(v)) return "custom";
  return "other";
}

static void canon_value(Canon * c, GTA_Computed_Value * v, int depth) {
  const char * kind = kind_name(v);
  if (!strcmp(kind, "bool")) {
    canon_set(c, kind, ((GTA_Computed_Value_Boolean *)v)->value ? "true" : "false", ((GTA_Computed_Value_Boolean *)v)->value ? 4 : 5);
  }
  else if (!strcmp(kind, "integer")) {
    canon_format(c, kind, "%lld", (long long)((GTA_Computed_Value_Integer *)v)->value);
  }
  else if (!strcmp(kind, "float")) {
    canon_format(c, kind, "%.17g", (double)((GTA_Computed_Value_Float *)v)->value);
  }
  else if (!strcmp(kind, "string")) {
    GTA_Unicode_String * s = ((GTA_Computed_Value_String *)v)->value;
    canon_set(c, kind, s && s->buffer ? s->buffer : "", s && s->buffer ? s->byte_length : 0);
  }
  else if (!strcmp(kind, "error")) {
    const char * message = ((GTA_Computed_Value_Error *)v)->message;
    canon_set(c, kind, message ? message : "", message ? strlen(message) : 0);
  }
  else if (!strcmp(kind, "array")) {
    GTA_Computed_Value_Array * a = (GTA_Computed_Value_Array *)v;
    size_t n = a->elements->count;
    if (depth > 0) {
      canon_format(c, kind, "%zu", n);
      return;
    }
    size_t capacity = 64;
    size_t length = 0;
    char * out = malloc(capacity);
    length = (size_t)snprintf(out, capacity, "%zu[", n);
    for (size_t i = 0; i < n; ++i) {
      Canon e;
      canon_value(&e, (GTA_Computed_Value *)GTA_TYPEX_P(a->elements->data[i]), depth + 1);
      size_t need = length + strlen(e.kind) + 2 * e.length + 8;
      if (need > capacity) {
        capacity = need * 2;
        out = realloc(out, capacity);
      }
      length += (size_t)snprintf(out + length, capacity - length, "%s%s:", i ? ";" : "", e.kind);
      for (size_t k = 0; k < e.length; ++k) {
        length += (size_t)snprintf(out + length, capacity - length, "%02x", (unsigned char)e.text[k]);
      }
      free(e.text);
    }
    out[length++] = ']';
    canon_set(c, kind, out, length);
    free(out);
  }
  else if (!strcmp(kind, "map")) {
    canon_format(c, kind, "%zu", (size_t)((GTA_Computed_Value_Map *)v)->key_hash->entries);
  }
  else {
    canon_set(c, kind, "", 0);
  }
}

// ---------------------------------------------------------------------------
// The host fixture (the `host-script` and `host-template` modes)
//
// The same library `h` and the same type `point` that tests/oracle/
// host_fixture.h builds through lang-tang's descriptor, built here through
// ctang's own seam: a library callback per member, native functions, and a
// value type with its own vtable. ctang's tests never defined such a type, so
// this is the first code to use that seam; where it is broken, that is a
// `ctang-defect` ledger row like any other.
//
//   h.answer 42, h.ratio 2.5, h.yes true, h.none null
//   h.plain "a<b>&" trusted, h.markup "<i>&" html, h.query "a b&c/d" percent,
//   h.attr "\"q\" 'x' <" html attribute, h.script "</script>'\"" javascript
//   h.list [1, "x<", true] (the string html), h.dict {"k": 7, "s": "<s>" html}
//   h.add(a, b)     two integers: their sum
//   h.join(a, b)    two strings: their concatenation, each keeping its tags
//   h.tagged(t, n)  the string t with tag n (0 trusted .. 4 javascript)
//   h.point(x, y)   a point
//   h.echo(v)       v
//
// A point prints as "<x,y>" tagged html, and is "P(x,y)" as a string (trusted).
// p.x and p.y, p[0] and p[1]; p + q and -p are points; == and != compare
// coordinates (a point is never equal to anything else); a point is true
// unless both coordinates are zero. Anything else a point is asked is the
// engine's own refusal: an attribute or index it does not have, `+` with
// something other than a point.
// A wrong argument count is `Argument count mismatch`, and a wrong argument
// kind `Not supported`.
// ---------------------------------------------------------------------------

typedef struct Host_Point {
  GTA_Computed_Value base;
  GTA_Integer x;
  GTA_Integer y;
} Host_Point;

static GTA_Computed_Value_VTable host_point_vtable;

static bool is_point(const GTA_Computed_Value * v) {
  return v && v->vtable == &host_point_vtable;
}

static GTA_Computed_Value * point_make(GTA_Integer x, GTA_Integer y, GTA_Execution_Context * context) {
  Host_Point * p = gcu_malloc(sizeof *p);
  if (!p) {
    return gta_computed_value_error_out_of_memory;
  }
  *p = (Host_Point){
    .base = {
      .vtable = &host_point_vtable,
      .context = context,
      .is_true = x != 0 || y != 0,
      .is_error = false,
      .is_temporary = true,
      .requires_deep_copy = false,
      .is_singleton = false,
      .is_a_reference = false,
    },
    .x = x,
    .y = y,
  };
  if (context && !GTA_VECTORX_APPEND(context->garbage_collection, GTA_TYPEX_MAKE_P(p))) {
    gcu_free(p);
    return gta_computed_value_error_out_of_memory;
  }
  return &p->base;
}

static void GTA_CALL point_destroy_in_place(GTA_MAYBE_UNUSED(GTA_Computed_Value * self)) {}

static void GTA_CALL point_destroy(GTA_Computed_Value * self) {
  gcu_free(self);
}

static GTA_Computed_Value * GTA_CALL point_deep_copy(GTA_Computed_Value * self, GTA_Execution_Context * context) {
  Host_Point * p = (Host_Point *)self;
  return point_make(p->x, p->y, context);
}

static char * GTA_CALL point_to_string(GTA_Computed_Value * self) {
  Host_Point * p = (Host_Point *)self;
  char buffer[64];
  int n = snprintf(buffer, sizeof buffer, "P(%lld,%lld)", (long long)p->x, (long long)p->y);
  char * out = gcu_malloc((size_t)n + 1);
  if (out) {
    memcpy(out, buffer, (size_t)n + 1);
  }
  return out;
}

static GTA_Unicode_String * GTA_CALL point_print(GTA_Computed_Value * self, GTA_MAYBE_UNUSED(GTA_Execution_Context * context)) {
  Host_Point * p = (Host_Point *)self;
  char buffer[64];
  int n = snprintf(buffer, sizeof buffer, "<%lld,%lld>", (long long)p->x, (long long)p->y);
  return gta_unicode_string_create(buffer, (size_t)n, GTA_UNICODE_STRING_TYPE_HTML);
}

static GTA_Computed_Value * GTA_CALL point_add(GTA_Computed_Value * self, GTA_Computed_Value * other, GTA_MAYBE_UNUSED(bool self_is_lhs), GTA_MAYBE_UNUSED(bool is_assignment), GTA_Execution_Context * context) {
  if (!is_point(other)) {
    return gta_computed_value_error_not_supported;
  }
  Host_Point * a = (Host_Point *)self;
  Host_Point * b = (Host_Point *)other;
  return point_make(a->x + b->x, a->y + b->y, context);
}

static GTA_Computed_Value * GTA_CALL point_negative(GTA_Computed_Value * self, GTA_MAYBE_UNUSED(bool is_assignment), GTA_Execution_Context * context) {
  Host_Point * p = (Host_Point *)self;
  return point_make(-p->x, -p->y, context);
}

static bool point_same(GTA_Computed_Value * self, GTA_Computed_Value * other) {
  return is_point(other) && ((Host_Point *)self)->x == ((Host_Point *)other)->x && ((Host_Point *)self)->y == ((Host_Point *)other)->y;
}

static GTA_Computed_Value * GTA_CALL point_equal(GTA_Computed_Value * self, GTA_Computed_Value * other, GTA_MAYBE_UNUSED(bool self_is_lhs), GTA_MAYBE_UNUSED(GTA_Execution_Context * context)) {
  return point_same(self, other) ? gta_computed_value_boolean_true : gta_computed_value_boolean_false;
}

static GTA_Computed_Value * GTA_CALL point_not_equal(GTA_Computed_Value * self, GTA_Computed_Value * other, GTA_MAYBE_UNUSED(bool self_is_lhs), GTA_MAYBE_UNUSED(GTA_Execution_Context * context)) {
  return point_same(self, other) ? gta_computed_value_boolean_false : gta_computed_value_boolean_true;
}

static GTA_Computed_Value * GTA_CALL point_period(GTA_Computed_Value * self, GTA_UInteger hash, GTA_Execution_Context * context) {
  Host_Point * p = (Host_Point *)self;
  if (hash == GTA_STRING_HASH("x", 1)) {
    return (GTA_Computed_Value *)gta_computed_value_integer_create(p->x, context);
  }
  if (hash == GTA_STRING_HASH("y", 1)) {
    return (GTA_Computed_Value *)gta_computed_value_integer_create(p->y, context);
  }
  return gta_computed_value_error_not_implemented;
}

static GTA_Computed_Value * GTA_CALL point_index(GTA_Computed_Value * self, GTA_Computed_Value * index, GTA_Execution_Context * context) {
  Host_Point * p = (Host_Point *)self;
  if (GTA_COMPUTED_VALUE_IS_INTEGER(index)) {
    GTA_Integer i = ((GTA_Computed_Value_Integer *)index)->value;
    if (i == 0 || i == 1) {
      return (GTA_Computed_Value *)gta_computed_value_integer_create(i ? p->y : p->x, context);
    }
  }
  return gta_computed_value_error_invalid_index;
}

static GTA_Computed_Value * GTA_CALL point_cast(GTA_Computed_Value * self, GTA_Computed_Value_VTable * type, GTA_Execution_Context * context) {
  if (type == &gta_computed_value_string_vtable) {
    char * text = point_to_string(self);
    if (!text) {
      return gta_computed_value_error_out_of_memory;
    }
    GTA_Unicode_String * s = gta_unicode_string_create(text, strlen(text), GTA_UNICODE_STRING_TYPE_TRUSTED);
    gcu_free(text);
    if (!s) {
      return gta_computed_value_error_out_of_memory;
    }
    return (GTA_Computed_Value *)gta_computed_value_string_create(s, true, context);
  }
  if (type == &gta_computed_value_boolean_vtable) {
    return self->is_true ? gta_computed_value_boolean_true : gta_computed_value_boolean_false;
  }
  return gta_computed_value_error_not_supported;
}

static GTA_Computed_Value_VTable host_point_vtable = {
  .name = "point",
  .destroy = point_destroy,
  .destroy_in_place = point_destroy_in_place,
  .deep_copy = point_deep_copy,
  .to_string = point_to_string,
  .print = point_print,
  .assign_index = gta_computed_value_assign_index_not_supported,
  .add = point_add,
  .subtract = gta_computed_value_subtract_not_supported,
  .multiply = gta_computed_value_multiply_not_supported,
  .divide = gta_computed_value_divide_not_supported,
  .modulo = gta_computed_value_modulo_not_supported,
  .negative = point_negative,
  .less_than = gta_computed_value_less_than_not_supported,
  .less_than_equal = gta_computed_value_less_than_equal_not_supported,
  .greater_than = gta_computed_value_greater_than_not_supported,
  .greater_than_equal = gta_computed_value_greater_than_equal_not_supported,
  .equal = point_equal,
  .not_equal = point_not_equal,
  .period = point_period,
  .index = point_index,
  .slice = gta_computed_value_slice_not_supported,
  .iterator_get = gta_computed_value_iterator_get_not_supported,
  .iterator_next = gta_computed_value_iterator_next_not_supported,
  .cast = point_cast,
  .call = gta_computed_value_call_not_supported,
  .attributes = NULL,
  .attributes_count = 0,
};

static GTA_Computed_Value * host_string(const char * text, GTA_String_Type type, GTA_Execution_Context * context) {
  GTA_Unicode_String * s = gta_unicode_string_create(text, strlen(text), type);
  if (!s) {
    return gta_computed_value_error_out_of_memory;
  }
  GTA_Computed_Value_String * v = gta_computed_value_string_create(s, true, context);
  return v ? (GTA_Computed_Value *)v : gta_computed_value_error_out_of_memory;
}

static GTA_Computed_Value * GTA_CALL native_add(GTA_MAYBE_UNUSED(GTA_Computed_Value * bound), GTA_UInteger argc, GTA_Computed_Value * argv[], GTA_Execution_Context * context) {
  if (argc != 2) {
    return gta_computed_value_error_argument_count_mismatch;
  }
  if (!GTA_COMPUTED_VALUE_IS_INTEGER(argv[0]) || !GTA_COMPUTED_VALUE_IS_INTEGER(argv[1])) {
    return gta_computed_value_error_not_supported;
  }
  return (GTA_Computed_Value *)gta_computed_value_integer_create(((GTA_Computed_Value_Integer *)argv[0])->value + ((GTA_Computed_Value_Integer *)argv[1])->value, context);
}

static GTA_Computed_Value * GTA_CALL native_join(GTA_MAYBE_UNUSED(GTA_Computed_Value * bound), GTA_UInteger argc, GTA_Computed_Value * argv[], GTA_Execution_Context * context) {
  if (argc != 2) {
    return gta_computed_value_error_argument_count_mismatch;
  }
  if (!GTA_COMPUTED_VALUE_IS_STRING(argv[0]) || !GTA_COMPUTED_VALUE_IS_STRING(argv[1])) {
    return gta_computed_value_error_not_supported;
  }
  GTA_Unicode_String * s = gta_unicode_string_concat(((GTA_Computed_Value_String *)argv[0])->value, ((GTA_Computed_Value_String *)argv[1])->value);
  if (!s) {
    return gta_computed_value_error_out_of_memory;
  }
  GTA_Computed_Value_String * v = gta_computed_value_string_create(s, true, context);
  return v ? (GTA_Computed_Value *)v : gta_computed_value_error_out_of_memory;
}

static GTA_Computed_Value * GTA_CALL native_tagged(GTA_MAYBE_UNUSED(GTA_Computed_Value * bound), GTA_UInteger argc, GTA_Computed_Value * argv[], GTA_Execution_Context * context) {
  if (argc != 2) {
    return gta_computed_value_error_argument_count_mismatch;
  }
  if (!GTA_COMPUTED_VALUE_IS_STRING(argv[0]) || !GTA_COMPUTED_VALUE_IS_INTEGER(argv[1])) {
    return gta_computed_value_error_not_supported;
  }
  GTA_Integer tag = ((GTA_Computed_Value_Integer *)argv[1])->value;
  if (tag < 0 || tag > 4) {
    return gta_computed_value_error_not_supported;
  }
  const GTA_Unicode_String * from = ((GTA_Computed_Value_String *)argv[0])->value;
  GTA_Unicode_String * s = gta_unicode_string_create(from->buffer, from->byte_length, (GTA_String_Type)tag);
  if (!s) {
    return gta_computed_value_error_out_of_memory;
  }
  GTA_Computed_Value_String * v = gta_computed_value_string_create(s, true, context);
  return v ? (GTA_Computed_Value *)v : gta_computed_value_error_out_of_memory;
}

static GTA_Computed_Value * GTA_CALL native_point(GTA_MAYBE_UNUSED(GTA_Computed_Value * bound), GTA_UInteger argc, GTA_Computed_Value * argv[], GTA_Execution_Context * context) {
  if (argc != 2) {
    return gta_computed_value_error_argument_count_mismatch;
  }
  if (!GTA_COMPUTED_VALUE_IS_INTEGER(argv[0]) || !GTA_COMPUTED_VALUE_IS_INTEGER(argv[1])) {
    return gta_computed_value_error_not_supported;
  }
  return point_make(((GTA_Computed_Value_Integer *)argv[0])->value, ((GTA_Computed_Value_Integer *)argv[1])->value, context);
}

static GTA_Computed_Value * GTA_CALL native_echo(GTA_MAYBE_UNUSED(GTA_Computed_Value * bound), GTA_UInteger argc, GTA_Computed_Value * argv[], GTA_MAYBE_UNUSED(GTA_Execution_Context * context)) {
  if (argc != 1) {
    return gta_computed_value_error_argument_count_mismatch;
  }
  return argv[0];
}

static GTA_Computed_Value * native_value(GTA_Computed_Value_Function_Native_Callback * callback, GTA_Execution_Context * context) {
  GTA_Computed_Value_Function_Native * f = gta_computed_value_function_native_create(callback, NULL, context);
  return f ? (GTA_Computed_Value *)f : gta_computed_value_error_out_of_memory;
}

static GTA_Computed_Value * GTA_CALL h_answer(GTA_Execution_Context * c) { return (GTA_Computed_Value *)gta_computed_value_integer_create(42, c); }
static GTA_Computed_Value * GTA_CALL h_ratio(GTA_Execution_Context * c) { return (GTA_Computed_Value *)gta_computed_value_float_create(2.5, c); }
static GTA_Computed_Value * GTA_CALL h_yes(GTA_MAYBE_UNUSED(GTA_Execution_Context * c)) { return gta_computed_value_boolean_true; }
static GTA_Computed_Value * GTA_CALL h_none(GTA_MAYBE_UNUSED(GTA_Execution_Context * c)) { return gta_computed_value_null; }
static GTA_Computed_Value * GTA_CALL h_plain(GTA_Execution_Context * c) { return host_string("a<b>&", GTA_UNICODE_STRING_TYPE_TRUSTED, c); }
static GTA_Computed_Value * GTA_CALL h_markup(GTA_Execution_Context * c) { return host_string("<i>&", GTA_UNICODE_STRING_TYPE_HTML, c); }
static GTA_Computed_Value * GTA_CALL h_query(GTA_Execution_Context * c) { return host_string("a b&c/d", GTA_UNICODE_STRING_TYPE_PERCENT, c); }
static GTA_Computed_Value * GTA_CALL h_attr(GTA_Execution_Context * c) { return host_string("\"q\" 'x' <", GTA_UNICODE_STRING_TYPE_HTML_ATTRIBUTE, c); }
static GTA_Computed_Value * GTA_CALL h_script(GTA_Execution_Context * c) { return host_string("</script>'\"", GTA_UNICODE_STRING_TYPE_JAVASCRIPT, c); }

static GTA_Computed_Value * GTA_CALL h_list(GTA_Execution_Context * c) {
  GTA_Computed_Value * a = gta_computed_value_array_create(3, c);
  if (!a || a->is_error) {
    return gta_computed_value_error_out_of_memory;
  }
  GTA_Computed_Value * one = (GTA_Computed_Value *)gta_computed_value_integer_create(1, c);
  GTA_Computed_Value * x = host_string("x<", GTA_UNICODE_STRING_TYPE_HTML, c);
  if (!one || one->is_error || x->is_error ||
      !gta_computed_value_array_append((GTA_Computed_Value_Array *)a, one, c) ||
      !gta_computed_value_array_append((GTA_Computed_Value_Array *)a, x, c) ||
      !gta_computed_value_array_append((GTA_Computed_Value_Array *)a, gta_computed_value_boolean_true, c)) {
    return gta_computed_value_error_out_of_memory;
  }
  return a;
}

static GTA_Computed_Value * GTA_CALL h_dict(GTA_Execution_Context * c) {
  GTA_Computed_Value * m = gta_computed_value_map_create(2, c);
  if (!m || m->is_error) {
    return gta_computed_value_error_out_of_memory;
  }
  GTA_Computed_Value * k = host_string("k", GTA_UNICODE_STRING_TYPE_TRUSTED, c);
  GTA_Computed_Value * seven = (GTA_Computed_Value *)gta_computed_value_integer_create(7, c);
  GTA_Computed_Value * sk = host_string("s", GTA_UNICODE_STRING_TYPE_TRUSTED, c);
  GTA_Computed_Value * sv = host_string("<s>", GTA_UNICODE_STRING_TYPE_HTML, c);
  if (k->is_error || !seven || seven->is_error || sk->is_error || sv->is_error ||
      !gta_computed_value_map_set_key_val((GTA_Computed_Value_Map *)m, k, seven) ||
      !gta_computed_value_map_set_key_val((GTA_Computed_Value_Map *)m, sk, sv)) {
    return gta_computed_value_error_out_of_memory;
  }
  return m;
}

static GTA_Computed_Value * GTA_CALL h_add(GTA_Execution_Context * c) { return native_value(native_add, c); }
static GTA_Computed_Value * GTA_CALL h_join(GTA_Execution_Context * c) { return native_value(native_join, c); }
static GTA_Computed_Value * GTA_CALL h_tagged(GTA_Execution_Context * c) { return native_value(native_tagged, c); }
static GTA_Computed_Value * GTA_CALL h_point(GTA_Execution_Context * c) { return native_value(native_point, c); }
static GTA_Computed_Value * GTA_CALL h_echo(GTA_Execution_Context * c) { return native_value(native_echo, c); }

static GTA_Computed_Value_Library_Attribute_Pair host_members[] = {
  {"answer", h_answer}, {"ratio", h_ratio}, {"yes", h_yes}, {"none", h_none},
  {"plain", h_plain}, {"markup", h_markup}, {"query", h_query}, {"attr", h_attr}, {"script", h_script},
  {"list", h_list}, {"dict", h_dict},
  {"add", h_add}, {"join", h_join}, {"tagged", h_tagged}, {"point", h_point}, {"echo", h_echo},
};

// `use h;`. The library value is a static singleton whose member table is
// built on first use, as ctang's own `math` and `random` libraries are, and not
// one made with `gta_computed_value_library_create`: that function allocates
// its copy of the member pairs and never fills it, so the table it builds reads
// uninitialised memory (it crashes, or answers whatever the heap held). That is
// a ctang defect a host meets on its first library object; the ledger records
// it (D-058).
static GTA_Computed_Value_Library host_library_singleton = {
  .base = {
    .vtable = &gta_computed_value_library_vtable,
    .context = 0,
    .is_true = true,
    .is_error = false,
    .is_temporary = false,
    .requires_deep_copy = false,
    .is_singleton = true,
    .is_a_reference = false,
  },
  .name = "h",
  .attributes = host_members,
  .attribute_count = sizeof host_members / sizeof host_members[0],
  .library = 0,
};

static GTA_Computed_Value * GTA_CALL host_library(GTA_MAYBE_UNUSED(GTA_Execution_Context * context)) {
  if (!host_library_singleton.library && !gta_computed_value_library_build_library_attributes_hash(&host_library_singleton)) {
    return gta_computed_value_error_out_of_memory;
  }
  return &host_library_singleton.base;
}

int main(int argc, char * argv[]) {
  bool run = false;
  bool script = false;
  bool host = false;
  if (argc == 3) {
    if (!strcmp(argv[1], "script") || !strcmp(argv[1], "template")) {
      script = !strcmp(argv[1], "script");
    }
    else if (!strcmp(argv[1], "run-script") || !strcmp(argv[1], "run-template")) {
      run = true;
      script = !strcmp(argv[1], "run-script");
    }
    else if (!strcmp(argv[1], "host-script") || !strcmp(argv[1], "host-template")) {
      run = true;
      host = true;
      script = !strcmp(argv[1], "host-script");
    }
    else {
      argc = 0;
    }
  }
  if (argc != 3) {
    fprintf(stderr, "usage: oracle_ctang <script|template|run-script|run-template|host-script|host-template> <file>\n");
    return 2;
  }
  char * source = read_file(argv[2]);
  if (!source) {
    fprintf(stderr, "oracle_ctang: cannot read %s\n", argv[2]);
    return 3;
  }

  if (!run) {
    GTA_Ast_Node * ast = script
      ? gta_tang_parse_script(source)
      : gta_tang_parse_template(source);
    if (ast && GTA_AST_IS_PARSE_ERROR(ast)) {
      printf("error\n");
    }
    else {
      printf("ok %zu\n", gta_tang_node_count(ast));
    }
    fflush(stdout);
    free(source);
    return 0;
  }

  // The bytecode virtual machine only, and not the environment's choice: see
  // the comment at the top of the file.
  GTA_Language * language = gta_language_create();
  if (!language) {
    fprintf(stderr, "oracle_ctang: cannot create the language\n");
    return 4;
  }
  GTA_Program_Flags flags = GTA_PROGRAM_FLAG_DISABLE_BINARY | GTA_PROGRAM_FLAG_IGNORE_ENVIRONMENT | (script ? 0 : GTA_PROGRAM_FLAG_IS_TEMPLATE);
  GTA_Program * program = gta_program_create_with_flags(language, source, flags);
  if (!program) {
    printf("refused\n");
    fflush(stdout);
    return 0;
  }
  GTA_Execution_Context * context = gta_execution_context_create(program);
  if (!context) {
    fprintf(stderr, "oracle_ctang: cannot create the execution context\n");
    return 4;
  }
  if (host && !gta_library_add_library_from_string(context->library, "h", host_library)) {
    fprintf(stderr, "oracle_ctang: cannot add the host library\n");
    return 4;
  }
  (void)gta_program_execute(context);

  printf("output ");
  if (context->output) {
    GTA_Unicode_Rendered_String rendered = gta_unicode_string_render(context->output);
    if (rendered.buffer) {
      put_hex(rendered.buffer, rendered.length);
    }
  }
  printf("\nresult ");
  Canon canon;
  // A program that ends in a `use` statement leaves ctang's result pointing
  // at whatever lay on top of its stack (a small odd number in every case
  // seen), and reading through it kills the process. A pointer that cannot be
  // a heap object is reported as what it is rather than followed.
  uintptr_t address = (uintptr_t)context->result;
  if (address != 0 && (address < 0x10000 || (address & 7u))) {
    canon_set(&canon, "garbage", "", 0);
  }
  else if (context->result) {
    canon_value(&canon, context->result, 0);
  }
  else {
    canon_set(&canon, "null", "", 0);
  }
  printf("%s ", canon.kind);
  put_hex(canon.text, canon.length);
  printf("\n");
  fflush(stdout);
  return 0;
}
