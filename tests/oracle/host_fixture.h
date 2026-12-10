/**
 * @file
 *
 * The host fixture of the ctang differential (CAP-13): the library `h` and the
 * type `point`, built through lang-tang's public embedding API (a library of
 * values and natives, and a type descriptor). tests/oracle/oracle_ctang.c
 * builds the same library and type through ctang's library callbacks, native
 * functions and a value vtable; the comment there is the fixture's
 * definition, and the two must describe one fixture.
 *
 *   h.answer 42, h.ratio 2.5, h.yes true, h.none null
 *   h.plain "a<b>&" trusted, h.markup "<i>&" html, h.query "a b&c/d" percent,
 *   h.attr "\"q\" 'x' <" html attribute, h.script "</script>'\"" javascript
 *   h.list [1, "x<", true] (the string html), h.dict {"k": 7, "s": "<s>" html}
 *   h.add(a, b)     two integers: their sum
 *   h.join(a, b)    two strings: their concatenation, each keeping its tags
 *   h.tagged(t, n)  the string t with tag n (0 trusted .. 4 javascript)
 *   h.point(x, y)   a point
 *   h.echo(v)       v
 *
 * A point prints as "<x,y>" tagged html, and is "P(x,y)" as a string (trusted).
 * p.x and p.y, p[0] and p[1]; p + q and -p are points; == and != compare
 * coordinates (a point is never equal to anything else); a point is true
 * unless both coordinates are zero. Anything else a point is asked is the
 * engine's own refusal (the operation is declined). A wrong argument count is
 * `Argument count mismatch`, and a wrong argument kind `Not supported`.
 *
 * Copyright 2026 by Corey Pennycuff
 */

#ifndef GLTANG_TEST_ORACLE_HOST_FIXTURE_H
#define GLTANG_TEST_ORACLE_HOST_FIXTURE_H

#include <ghoti.io/lang-tang/description.h>
#include <ghoti.io/lang-tang/handle.h>
#include <ghoti.io/lang-tang/library.h>
#include <ghoti.io/lang-tang/type.h>

#include <cinttypes>
#include <cstdio>
#include <cstring>
#include <stdexcept>
#include <string>

namespace oracle {
namespace host {

struct Coordinates {
  int64_t x;
  int64_t y;
};

/// The process's fixture: one sealed registry and one library, shared by every
/// execution the differential makes (a thread-safe type, so that any number of
/// contexts may attach it one after another).
struct Fixture {
  GLTANG_TypeRegistry * registry = nullptr;
  const GLTANG_Type * point = nullptr;
  GLTANG_Library * h = nullptr;
};

inline Fixture & fixture();

inline bool coordinates(GLTANG_NativeCall * call, GLTANG_Handle h, Coordinates * out) {
  return gltang_type_same(gltang_handle_custom_type(call, h), fixture().point) &&
      gltang_handle_custom_read_bytes(call, h, 0, out, sizeof *out) == GLTANG_OK;
}

inline GLTANG_OpStatus answer_point(GLTANG_NativeCall * call, Coordinates c) {
  GLTANG_Handle h;
  if (gltang_handle_make_custom(call, fixture().point, &h) != GLTANG_OK ||
      gltang_handle_custom_write_bytes(call, h, 0, &c, sizeof c) != GLTANG_OK) {
    return GLTANG_OP_ERROR;
  }
  gltang_call_return_handle(call, h);
  return GLTANG_OP_OK;
}

inline GLTANG_OpStatus answer_text(GLTANG_NativeCall * call, const char * text, GLTANG_String_Type tag) {
  GLTANG_Handle h;
  if (gltang_handle_make_string(call, text, std::strlen(text), tag, &h) != GLTANG_OK) {
    return GLTANG_OP_ERROR;
  }
  gltang_call_return_handle(call, h);
  return GLTANG_OP_OK;
}

inline GLTANG_OpStatus point_print(GLTANG_NativeCall * call, void *, GLTANG_Handle self) {
  Coordinates c;
  if (!coordinates(call, self, &c)) {
    return GLTANG_OP_ERROR;
  }
  char buffer[64];
  std::snprintf(buffer, sizeof buffer, "<%" PRId64 ",%" PRId64 ">", c.x, c.y);
  return answer_text(call, buffer, GLTANG_UNICODE_STRING_TYPE_HTML);
}

inline GLTANG_OpStatus point_to_string(GLTANG_NativeCall * call, void *, GLTANG_Handle self) {
  Coordinates c;
  if (!coordinates(call, self, &c)) {
    return GLTANG_OP_ERROR;
  }
  char buffer[64];
  std::snprintf(buffer, sizeof buffer, "P(%" PRId64 ",%" PRId64 ")", c.x, c.y);
  return answer_text(call, buffer, GLTANG_UNICODE_STRING_TYPE_TRUSTED);
}

inline GLTANG_OpStatus point_add(GLTANG_NativeCall * call, void *, GLTANG_Handle self, GLTANG_Handle other, bool, bool) {
  Coordinates a, b;
  if (!coordinates(call, self, &a) || !coordinates(call, other, &b)) {
    return GLTANG_OP_DECLINE;
  }
  return answer_point(call, Coordinates{a.x + b.x, a.y + b.y});
}

inline GLTANG_OpStatus point_negate(GLTANG_NativeCall * call, void *, GLTANG_Handle self) {
  Coordinates c;
  if (!coordinates(call, self, &c)) {
    return GLTANG_OP_ERROR;
  }
  return answer_point(call, Coordinates{-c.x, -c.y});
}

inline bool point_same(GLTANG_NativeCall * call, GLTANG_Handle self, GLTANG_Handle other) {
  Coordinates a, b;
  return coordinates(call, self, &a) && coordinates(call, other, &b) && a.x == b.x && a.y == b.y;
}

inline GLTANG_OpStatus point_equal(GLTANG_NativeCall * call, void *, GLTANG_Handle self, GLTANG_Handle other, bool) {
  gltang_call_return_bool(call, point_same(call, self, other));
  return GLTANG_OP_OK;
}

inline GLTANG_OpStatus point_not_equal(GLTANG_NativeCall * call, void *, GLTANG_Handle self, GLTANG_Handle other, bool) {
  gltang_call_return_bool(call, !point_same(call, self, other));
  return GLTANG_OP_OK;
}

inline GLTANG_OpStatus point_attribute(GLTANG_NativeCall * call, void *, GLTANG_Handle self, GLTANG_Handle name) {
  Coordinates c;
  size_t length = 0;
  const char * text = gltang_handle_text(call, name, &length);
  if (!coordinates(call, self, &c) || !text || length != 1 || (text[0] != 'x' && text[0] != 'y')) {
    return GLTANG_OP_DECLINE;
  }
  gltang_call_return_integer(call, text[0] == 'x' ? c.x : c.y);
  return GLTANG_OP_OK;
}

inline GLTANG_OpStatus point_index(GLTANG_NativeCall * call, void *, GLTANG_Handle self, GLTANG_Handle index) {
  Coordinates c;
  if (!coordinates(call, self, &c)) {
    return GLTANG_OP_ERROR;
  }
  if (gltang_handle_kind(call, index) == GLTANG_KIND_INTEGER) {
    int64_t i = gltang_handle_integer(call, index);
    if (i == 0 || i == 1) {
      gltang_call_return_integer(call, i ? c.y : c.x);
      return GLTANG_OP_OK;
    }
  }
  gltang_call_return_error(call, GLTANG_ERROR_INVALID_INDEX);
  return GLTANG_OP_OK;
}

inline GLTANG_OpStatus point_truthy(GLTANG_NativeCall * call, void *, GLTANG_Handle self, bool * out) {
  Coordinates c;
  if (!coordinates(call, self, &c)) {
    return GLTANG_OP_ERROR;
  }
  *out = c.x != 0 || c.y != 0;
  return GLTANG_OP_OK;
}

/// Argument `i` as an integer; false (and the call answered `Not supported`) for anything else.
inline bool integer_arg(GLTANG_NativeCall * call, size_t i, int64_t * out) {
  if (gltang_call_kind(call, i) != GLTANG_KIND_INTEGER) {
    gltang_call_return_error(call, GLTANG_ERROR_NOT_SUPPORTED);
    return false;
  }
  *out = gltang_call_integer(call, i);
  return true;
}

inline bool counted(GLTANG_NativeCall * call, size_t n) {
  if (gltang_call_count(call) != n) {
    gltang_call_return_error(call, GLTANG_ERROR_ARGUMENT_COUNT_MISMATCH);
    return false;
  }
  return true;
}

inline bool native_add(GLTANG_NativeCall * call, void *) {
  int64_t a, b;
  if (counted(call, 2) && integer_arg(call, 0, &a) && integer_arg(call, 1, &b)) {
    gltang_call_return_integer(call, a + b);
  }
  return true;
}

inline bool native_join(GLTANG_NativeCall * call, void *) {
  if (!counted(call, 2)) {
    return true;
  }
  if (gltang_call_kind(call, 0) != GLTANG_KIND_STRING || gltang_call_kind(call, 1) != GLTANG_KIND_STRING) {
    gltang_call_return_error(call, GLTANG_ERROR_NOT_SUPPORTED);
    return true;
  }
  GLTANG_Handle a, b, out;
  if (gltang_call_arg(call, 0, &a) != GLTANG_OK || gltang_call_arg(call, 1, &b) != GLTANG_OK ||
      gltang_handle_make_concat(call, a, b, &out) != GLTANG_OK) {
    return false;
  }
  gltang_call_return_handle(call, out);
  return true;
}

inline bool native_tagged(GLTANG_NativeCall * call, void *) {
  int64_t tag;
  if (!counted(call, 2)) {
    return true;
  }
  if (gltang_call_kind(call, 0) != GLTANG_KIND_STRING) {
    gltang_call_return_error(call, GLTANG_ERROR_NOT_SUPPORTED);
    return true;
  }
  if (!integer_arg(call, 1, &tag)) {
    return true;
  }
  if (tag < 0 || tag > 4) {
    gltang_call_return_error(call, GLTANG_ERROR_NOT_SUPPORTED);
    return true;
  }
  size_t length = 0;
  const char * text = gltang_call_text(call, 0, &length);
  gltang_call_return_string(call, text, length, static_cast<GLTANG_String_Type>(tag));
  return true;
}

inline bool native_point(GLTANG_NativeCall * call, void *) {
  int64_t x, y;
  if (counted(call, 2) && integer_arg(call, 0, &x) && integer_arg(call, 1, &y)) {
    return answer_point(call, Coordinates{x, y}) == GLTANG_OP_OK;
  }
  return true;
}

inline bool native_echo(GLTANG_NativeCall * call, void *) {
  GLTANG_Handle v;
  if (!counted(call, 1)) {
    return true;
  }
  if (gltang_call_arg(call, 0, &v) != GLTANG_OK) {
    return false;
  }
  gltang_call_return_handle(call, v);
  return true;
}

inline void check(GLTANG_Result r, const char * what) {
  if (r != GLTANG_OK) {
    throw std::runtime_error(std::string("the host fixture could not be built: ") + what + ": " + gltang_result_string(r));
  }
}

inline void add_string(GLTANG_Library * h, const char * name, const char * text, GLTANG_String_Type tag) {
  check(gltang_library_add_string(h, name, text, std::strlen(text), tag), name);
}

inline Fixture build() {
  Fixture f;
  check(gltang_type_registry_create(&f.registry), "registry");
  GLTANG_TypeDescriptor d = GLTANG_TYPE_DESCRIPTOR_INIT;
  d.header.name = "point";
  d.header.version = 1;
  d.header.byte_count = sizeof(Coordinates);
  d.header.flags |= GRCORE_HOST_TYPE_THREAD_SAFE;
  d.table.add = point_add;
  d.table.negate = point_negate;
  d.table.equal = point_equal;
  d.table.not_equal = point_not_equal;
  d.table.attribute_get = point_attribute;
  d.table.index_get = point_index;
  d.table.truthy = point_truthy;
  d.table.print = point_print;
  d.table.to_string = point_to_string;
  check(gltang_type_registry_add(f.registry, &d, &f.point), "point");

  check(gltang_library_create("h", &f.h), "library");
  check(gltang_library_add_integer(f.h, "answer", 42), "answer");
  check(gltang_library_add_float(f.h, "ratio", 2.5), "ratio");
  check(gltang_library_add_bool(f.h, "yes", true), "yes");
  check(gltang_library_add_null(f.h, "none"), "none");
  add_string(f.h, "plain", "a<b>&", GLTANG_UNICODE_STRING_TYPE_TRUSTED);
  add_string(f.h, "markup", "<i>&", GLTANG_UNICODE_STRING_TYPE_HTML);
  add_string(f.h, "query", "a b&c/d", GLTANG_UNICODE_STRING_TYPE_PERCENT);
  add_string(f.h, "attr", "\"q\" 'x' <", GLTANG_UNICODE_STRING_TYPE_HTML_ATTRIBUTE);
  add_string(f.h, "script", "</script>'\"", GLTANG_UNICODE_STRING_TYPE_JAVASCRIPT);

  GLTANG_ValueDescription * list = nullptr;
  GLTANG_ValueRef a, one, x, yes;
  check(gltang_value_description_create(nullptr, &list), "list");
  check(gltang_value_array(list, &a), "list");
  check(gltang_value_integer(list, 1, &one), "list");
  check(gltang_value_string(list, "x<", 2, GLTANG_UNICODE_STRING_TYPE_HTML, &x), "list");
  check(gltang_value_bool(list, true, &yes), "list");
  check(gltang_value_array_push(list, a, one), "list");
  check(gltang_value_array_push(list, a, x), "list");
  check(gltang_value_array_push(list, a, yes), "list");
  check(gltang_value_set_root(list, a), "list");
  check(gltang_library_add_value(f.h, "list", list), "list");
  gltang_value_description_release(list);

  GLTANG_ValueDescription * dict = nullptr;
  GLTANG_ValueRef m, seven, s;
  check(gltang_value_description_create(nullptr, &dict), "dict");
  check(gltang_value_map(dict, &m), "dict");
  check(gltang_value_integer(dict, 7, &seven), "dict");
  check(gltang_value_string(dict, "<s>", 3, GLTANG_UNICODE_STRING_TYPE_HTML, &s), "dict");
  check(gltang_value_map_set(dict, m, "k", 1, GLTANG_UNICODE_STRING_TYPE_TRUSTED, seven), "dict");
  check(gltang_value_map_set(dict, m, "s", 1, GLTANG_UNICODE_STRING_TYPE_TRUSTED, s), "dict");
  check(gltang_value_set_root(dict, m), "dict");
  check(gltang_library_add_value(f.h, "dict", dict), "dict");
  gltang_value_description_release(dict);

  check(gltang_library_add_native(f.h, "add", native_add, nullptr), "add");
  check(gltang_library_add_native(f.h, "join", native_join, nullptr), "join");
  check(gltang_library_add_native(f.h, "tagged", native_tagged, nullptr), "tagged");
  check(gltang_library_add_native(f.h, "point", native_point, nullptr), "point");
  check(gltang_library_add_native(f.h, "echo", native_echo, nullptr), "echo");
  return f;
}

/// Built once, on first use, and kept for the life of the process.
inline Fixture & fixture() {
  static Fixture f = build();
  return f;
}

/// Gives an execution the fixture: the library `h` beside the others, and the
/// point type attached. Call before the first run.
inline void install(GLTANG_Library * root, GLTANG_Execution * execution) {
  Fixture & f = fixture();
  check(gltang_library_add_library(root, f.h), "the library h");
  check(gltang_execution_attach_types(execution, f.registry), "the point type");
}

} // namespace host
} // namespace oracle

#endif
