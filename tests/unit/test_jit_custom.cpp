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

// Host-defined values in compiled code (spec-tang-host-extensibility story 10): an operation on an
// instance goes to its type through a helper called from compiled code, with no exit, and a host
// callback that asks for a guest call leaves compiled code before the operation, designed, for the
// interpreter to make the call and run the operation again.
//
// Every program runs with the JIT off and with every function compiled at its first poll
// (jt::expect_same): the output, the value, the errors, the fuel, the polls and the frame each poll
// stood in are the same, and compiled code left at no operation on an instance (`deopts`).
//
// The type under test, `num`, a number held in its raw bytes, with a mode:
//   0  its operators answer a num, its comparisons a bool, its casts what they are asked for;
//   1  its arithmetic answers a float;
//   2  its arithmetic, and its cast to float, answer an integer;
//   +8 its operators, negation, comparisons, casts, attribute and index gets and stores, calls and
//      iteration steps ask for a guest call of the function in its slot 0 with (self, other), and
//      answer what it returns;
//   +4 its iteration ends with an error at its last step;
//   +16 its iteration begins with an array of its value and the next integer;
//   +32 its arithmetic, as a compound assignment (`a += x`), sets its own value and answers itself;
//   +64 its comparisons answer a num, 1 or 0 (whose truth is its value's), with the +128 of its mode;
//   +128 its truth polls once (the poll's identity is the frame and the instruction it stands at).
// Its attribute `v`, and its element at any index, is its value plus the index; a store sets its value.
// A call adds its arguments to its value; a call with one function argument maps the function over the
// integers below its value, one guest call per element (`map(fn)` over a host collection). Iteration
// counts down: an iterator is a new num whose steps yield its value, then one less, to 1.
//
// Built with the JIT off, the corpus runs on the interpreter alone: the same answers at both thresholds,
// no error it does not expect, and nothing compiled or made from compiled code.

#define GLTANG_HARNESS_RUN  // run() in the JIT=no arm too: the differential then compares the interpreter with itself
#include "jit_harness.h"
#include "test_helpers.h"

#include <ghoti.io/lang-tang/type.h>

#include <cmath>
#include <cstring>
#include <string>
#include <vector>

using jt::Outcome;
using jt::Scenario;
using tt::Context;

namespace {

constexpr int64_t kAsks = 8;
constexpr int64_t kStepFails = 4;
constexpr int64_t kBeginsArray = 16;
constexpr int64_t kInPlace = 32;
constexpr int64_t kComparesToNum = 64;
constexpr int64_t kTruthPolls = 128;
constexpr uint32_t kAnswered = 0, kAnsweredTruth = 1, kMapped = 2;

struct NumBytes {
  double value;
  int64_t mode;
};

struct Num {
  GLTANG_TypeRegistry * registry = nullptr;
  const GLTANG_Type * num = nullptr;
  const GLTANG_Type * inert = nullptr;  ///< A second type, with no operations: every one declines to the other operand or to the language's default.
  Num();
  ~Num() { gltang_type_registry_release(registry); }
  Num(const Num &) = delete;
  Num & operator=(const Num &) = delete;
};

Num * num_of(void * user) {
  return static_cast<Num *>(user);
}

NumBytes bytes_of(GLTANG_NativeCall * call, GLTANG_Handle h) {
  NumBytes b = {0.0, 0};
  EXPECT_EQ(gltang_handle_custom_read_bytes(call, h, 0, &b, sizeof(b)), GLTANG_OK);
  return b;
}

GLTANG_OpStatus answer_num(GLTANG_NativeCall * call, Num * n, double value, int64_t mode) {
  GLTANG_Handle h;
  const NumBytes b = {value, mode};
  if (gltang_handle_make_custom(call, n->num, &h) != GLTANG_OK || gltang_handle_custom_write_bytes(call, h, 0, &b, sizeof(b)) != GLTANG_OK) {
    return GLTANG_OP_ERROR;
  }
  gltang_call_return_handle(call, h);
  return GLTANG_OP_OK;
}

/// The other operand as a double: a num, an integer or a float; anything else is declined.
bool number_of(GLTANG_NativeCall * call, Num * n, GLTANG_Handle h, double * out) {
  switch (gltang_handle_kind(call, h)) {
    case GLTANG_KIND_INTEGER:
      *out = static_cast<double>(gltang_handle_integer(call, h));
      return true;
    case GLTANG_KIND_FLOAT:
      *out = gltang_handle_float(call, h);
      return true;
    case GLTANG_KIND_CUSTOM:
      if (gltang_handle_custom_type(call, h) != n->num) {
        return false;
      }
      *out = bytes_of(call, h).value;
      return true;
    default:
      return false;
  }
}

/// Mode +8: the guest call of slot 0 with (self, other) (self twice for a unary operation), whose value
/// is the answer (continuation 0), or for a comparison whether it is truthy (continuation 1).
GLTANG_OpStatus ask(GLTANG_NativeCall * call, GLTANG_Handle self, const GLTANG_Handle * other, uint32_t continuation = 0) {
  GLTANG_Handle hook;
  if (gltang_handle_custom_slot_get(call, self, 0, &hook) != GLTANG_OK) {
    return GLTANG_OP_ERROR;
  }
  GLTANG_Handle args[2] = {self, other ? *other : self};
  if (gltang_call_guest(call, hook, args, 2u, continuation, GLTANG_Handle{0, 0}) != GLTANG_OK) {
    return GLTANG_OP_ERROR;
  }
  return GLTANG_OP_PENDING;
}

GLTANG_OpStatus answered(GLTANG_NativeCall * call, void *, GLTANG_Handle, GLTANG_Handle result) {
  gltang_call_return_handle(call, result);
  return GLTANG_OP_OK;
}

GLTANG_OpStatus answered_truth(GLTANG_NativeCall * call, void *, GLTANG_Handle, GLTANG_Handle result) {
  gltang_call_return_bool(call, gltang_handle_kind(call, result) == GLTANG_KIND_INTEGER && gltang_handle_integer(call, result) != 0);
  return GLTANG_OP_OK;
}

/// One element of a map: `state` is [fn, count, results]; the result is pushed, and the next element's
/// guest call asked for, or the results answered.
GLTANG_OpStatus mapped(GLTANG_NativeCall * call, void *, GLTANG_Handle state, GLTANG_Handle result) {
  GLTANG_Handle fn, count, results, next;
  if (gltang_handle_array_get(call, state, 0, &fn) != GLTANG_OK || gltang_handle_array_get(call, state, 1, &count) != GLTANG_OK
      || gltang_handle_array_get(call, state, 2, &results) != GLTANG_OK || gltang_handle_array_push(call, results, result) != GLTANG_OK) {
    return GLTANG_OP_ERROR;
  }
  const size_t done = gltang_handle_array_length(call, results);
  if (static_cast<int64_t>(done) >= gltang_handle_integer(call, count)) {
    gltang_call_return_handle(call, results);
    return GLTANG_OP_OK;
  }
  if (gltang_handle_make_integer(call, static_cast<int64_t>(done), &next) != GLTANG_OK || gltang_call_guest(call, fn, &next, 1u, kMapped, state) != GLTANG_OK) {
    return GLTANG_OP_ERROR;
  }
  return GLTANG_OP_PENDING;
}

template <char Op>
GLTANG_OpStatus num_arith(GLTANG_NativeCall * call, void * user, GLTANG_Handle self, GLTANG_Handle other, bool self_is_lhs, bool is_assignment) {
  Num * n = num_of(user);
  const NumBytes b = bytes_of(call, self);
  if (b.mode & kAsks) {
    return ask(call, self, &other);
  }
  double o = 0.0;
  if (!number_of(call, n, other, &o)) {
    return GLTANG_OP_DECLINE;
  }
  const double l = self_is_lhs ? b.value : o, r = self_is_lhs ? o : b.value;
  const double v = Op == '+' ? l + r : Op == '-' ? l - r : Op == '*' ? l * r : Op == '/' ? l / r : std::fmod(l, r);
  if ((b.mode & kInPlace) && is_assignment && self_is_lhs) {
    const NumBytes updated = {v, b.mode};
    if (gltang_handle_custom_write_bytes(call, self, 0, &updated, sizeof(updated)) != GLTANG_OK) {
      return GLTANG_OP_ERROR;
    }
    gltang_call_return_handle(call, self);
    return GLTANG_OP_OK;
  }
  switch (b.mode) {
    case 1:
      gltang_call_return_float(call, v);
      return GLTANG_OP_OK;
    case 2:
      gltang_call_return_integer(call, static_cast<int64_t>(v));
      return GLTANG_OP_OK;
    default:
      return answer_num(call, n, v, b.mode);
  }
}

template <char Op>
GLTANG_OpStatus num_compare(GLTANG_NativeCall * call, void * user, GLTANG_Handle self, GLTANG_Handle other, bool self_is_lhs) {
  Num * n = num_of(user);
  const NumBytes b = bytes_of(call, self);
  if (b.mode & kAsks) {
    return ask(call, self, &other, 1);
  }
  double o = 0.0;
  if (!number_of(call, n, other, &o)) {
    return GLTANG_OP_DECLINE;
  }
  const double l = self_is_lhs ? b.value : o, r = self_is_lhs ? o : b.value;
  const bool answer = Op == '<' ? l < r : Op == 'l' ? l <= r : Op == '>' ? l > r : Op == 'g' ? l >= r : Op == '=' ? l == r : l != r;
  if (b.mode & kComparesToNum) {
    return answer_num(call, n, answer ? 1.0 : 0.0, b.mode & kTruthPolls);
  }
  gltang_call_return_bool(call, answer);
  return GLTANG_OP_OK;
}

GLTANG_OpStatus num_negate(GLTANG_NativeCall * call, void * user, GLTANG_Handle self) {
  const NumBytes b = bytes_of(call, self);
  if (b.mode & kAsks) {
    return ask(call, self, nullptr);
  }
  return answer_num(call, num_of(user), -b.value, b.mode);
}

GLTANG_OpStatus num_cast(GLTANG_NativeCall * call, void *, GLTANG_Handle self, GLTANG_CastTarget target) {
  const NumBytes b = bytes_of(call, self);
  if ((b.mode & kAsks) && target != GLTANG_CAST_TARGET_BOOL) {
    return ask(call, self, nullptr);
  }
  switch (target) {
    case GLTANG_CAST_TARGET_INT:
      gltang_call_return_integer(call, static_cast<int64_t>(b.value));
      return GLTANG_OP_OK;
    case GLTANG_CAST_TARGET_FLOAT:
      if (b.mode == 2) {
        gltang_call_return_integer(call, static_cast<int64_t>(b.value));
      }
      else {
        gltang_call_return_float(call, b.value);
      }
      return GLTANG_OP_OK;
    case GLTANG_CAST_TARGET_BOOL:
      gltang_call_return_bool(call, b.value != 0.0);
      return GLTANG_OP_OK;
    case GLTANG_CAST_TARGET_STRING: {
      const std::string text = "n" + std::to_string(b.value);
      GLTANG_Handle h;
      if (gltang_handle_make_string(call, text.data(), text.size(), GLTANG_UNICODE_STRING_TYPE_TRUSTED, &h) != GLTANG_OK) {
        return GLTANG_OP_ERROR;
      }
      gltang_call_return_handle(call, h);
      return GLTANG_OP_OK;
    }
  }
  return GLTANG_OP_DECLINE;
}

GLTANG_OpStatus num_truthy(GLTANG_NativeCall * call, void *, GLTANG_Handle self, bool * out) {
  const NumBytes b = bytes_of(call, self);
  if ((b.mode & kTruthPolls) && gltang_call_poll(call, 1) != GLTANG_OK) {
    return GLTANG_OP_DECLINE;  // the run is to stop: whatever is answered, it unwinds
  }
  *out = b.value != 0.0;
  return GLTANG_OP_OK;
}

GLTANG_OpStatus num_to_string(GLTANG_NativeCall * call, void * user, GLTANG_Handle self) {
  return num_cast(call, user, self, GLTANG_CAST_TARGET_STRING);
}

/// Its value plus `offset` (a number), as a float.
GLTANG_OpStatus answer_offset(GLTANG_NativeCall * call, Num * n, GLTANG_Handle self, GLTANG_Handle offset) {
  double o = 0.0;
  if (!number_of(call, n, offset, &o)) {
    return GLTANG_OP_DECLINE;
  }
  gltang_call_return_float(call, bytes_of(call, self).value + o);
  return GLTANG_OP_OK;
}

/// Sets its value to `value` (a number), which is the store's value.
GLTANG_OpStatus store_value(GLTANG_NativeCall * call, Num * n, GLTANG_Handle self, GLTANG_Handle value) {
  NumBytes b = bytes_of(call, self);
  if (!number_of(call, n, value, &b.value) || gltang_handle_custom_write_bytes(call, self, 0, &b, sizeof(b)) != GLTANG_OK) {
    return GLTANG_OP_DECLINE;
  }
  gltang_call_return_handle(call, value);
  return GLTANG_OP_OK;
}

GLTANG_OpStatus num_attr_get(GLTANG_NativeCall * call, void * user, GLTANG_Handle self, GLTANG_Handle name) {
  if (bytes_of(call, self).mode & kAsks) {
    return ask(call, self, &name);
  }
  GLTANG_Handle zero;
  return gltang_handle_make_integer(call, 0, &zero) == GLTANG_OK ? answer_offset(call, num_of(user), self, zero) : GLTANG_OP_ERROR;
}

GLTANG_OpStatus num_attr_set(GLTANG_NativeCall * call, void * user, GLTANG_Handle self, GLTANG_Handle, GLTANG_Handle value) {
  if (bytes_of(call, self).mode & kAsks) {
    return ask(call, self, &value);
  }
  return store_value(call, num_of(user), self, value);
}

GLTANG_OpStatus num_index_get(GLTANG_NativeCall * call, void * user, GLTANG_Handle self, GLTANG_Handle index) {
  if (bytes_of(call, self).mode & kAsks) {
    return ask(call, self, &index);
  }
  return answer_offset(call, num_of(user), self, index);
}

GLTANG_OpStatus num_index_set(GLTANG_NativeCall * call, void * user, GLTANG_Handle self, GLTANG_Handle, GLTANG_Handle value) {
  if (bytes_of(call, self).mode & kAsks) {
    return ask(call, self, &value);
  }
  return store_value(call, num_of(user), self, value);
}

GLTANG_OpStatus num_call(GLTANG_NativeCall * call, void * user, GLTANG_Handle self, const GLTANG_Handle * args, size_t argc) {
  Num * n = num_of(user);
  const NumBytes b = bytes_of(call, self);
  if (argc == 1 && gltang_handle_kind(call, args[0]) == GLTANG_KIND_FUNCTION) {
    // map(fn): the guest call of fn for 0 .. value - 1, one after another (mapped).
    GLTANG_Handle state, count, results, first;
    if (gltang_handle_make_array(call, 3, &state) != GLTANG_OK || gltang_handle_make_integer(call, static_cast<int64_t>(b.value), &count) != GLTANG_OK
        || gltang_handle_make_array(call, 4, &results) != GLTANG_OK || gltang_handle_array_push(call, state, args[0]) != GLTANG_OK
        || gltang_handle_array_push(call, state, count) != GLTANG_OK || gltang_handle_array_push(call, state, results) != GLTANG_OK) {
      return GLTANG_OP_ERROR;
    }
    if (b.value < 1.0) {
      gltang_call_return_handle(call, results);
      return GLTANG_OP_OK;
    }
    if (gltang_handle_make_integer(call, 0, &first) != GLTANG_OK || gltang_call_guest(call, args[0], &first, 1u, kMapped, state) != GLTANG_OK) {
      return GLTANG_OP_ERROR;
    }
    return GLTANG_OP_PENDING;
  }
  if (b.mode & kAsks) {
    return ask(call, self, argc ? &args[0] : nullptr);
  }
  double sum = b.value;
  for (size_t k = 0; k < argc; ++k) {
    double o = 0.0;
    if (!number_of(call, n, args[k], &o)) {
      return GLTANG_OP_DECLINE;
    }
    sum += o;
  }
  return answer_num(call, n, sum, b.mode);
}

GLTANG_OpStatus num_iter_begin(GLTANG_NativeCall * call, void * user, GLTANG_Handle self) {
  Num * n = num_of(user);
  const NumBytes b = bytes_of(call, self);
  GLTANG_Handle it;
  if (b.mode & kBeginsArray) {
    GLTANG_Handle first, second;
    if (gltang_handle_make_array(call, 2, &it) != GLTANG_OK || gltang_handle_make_float(call, b.value, &first) != GLTANG_OK
        || gltang_handle_make_float(call, b.value + 1.0, &second) != GLTANG_OK || gltang_handle_array_push(call, it, first) != GLTANG_OK
        || gltang_handle_array_push(call, it, second) != GLTANG_OK) {
      return GLTANG_OP_ERROR;
    }
    gltang_call_return_handle(call, it);
    return GLTANG_OP_OK;
  }
  GLTANG_Handle hook;
  if (gltang_handle_make_custom(call, n->num, &it) != GLTANG_OK || gltang_handle_custom_write_bytes(call, it, 0, &b, sizeof(b)) != GLTANG_OK
      || gltang_handle_custom_slot_get(call, self, 0, &hook) != GLTANG_OK || gltang_handle_custom_slot_set(call, it, 0, hook) != GLTANG_OK) {
    return GLTANG_OP_ERROR;
  }
  gltang_call_return_handle(call, it);
  return GLTANG_OP_OK;
}

GLTANG_OpStatus num_iter_next(GLTANG_NativeCall * call, void *, GLTANG_Handle self) {
  NumBytes b = bytes_of(call, self);
  if (b.value < 1.0) {
    return GLTANG_OP_DONE;
  }
  if ((b.mode & kStepFails) && b.value < 2.0) {
    gltang_call_return_error(call, GLTANG_ERROR_NOT_SUPPORTED);
    return GLTANG_OP_ERROR;
  }
  const double item = b.value;
  b.value -= 1.0;
  if (gltang_handle_custom_write_bytes(call, self, 0, &b, sizeof(b)) != GLTANG_OK) {
    return GLTANG_OP_ERROR;
  }
  if (b.mode & kAsks) {
    return ask(call, self, nullptr);
  }
  gltang_call_return_integer(call, static_cast<int64_t>(item));
  return GLTANG_OP_OK;
}

Num::Num() {
  EXPECT_EQ(gltang_type_registry_create(&registry), GLTANG_OK);
  static const GLTANG_Continuation continuations[3] = {{"answered", answered}, {"answered_truth", answered_truth}, {"mapped", mapped}};
  GLTANG_TypeDescriptor d = GLTANG_TYPE_DESCRIPTOR_INIT;
  d.header.name = "num";
  d.header.byte_count = sizeof(NumBytes);
  d.header.slot_count = 1;
  d.header.flags |= GRCORE_HOST_TYPE_THREAD_SAFE;
  d.header.user = this;
  d.table.add = num_arith<'+'>;
  d.table.subtract = num_arith<'-'>;
  d.table.multiply = num_arith<'*'>;
  d.table.divide = num_arith<'/'>;
  d.table.modulo = num_arith<'%'>;
  d.table.negate = num_negate;
  d.table.less = num_compare<'<'>;
  d.table.less_equal = num_compare<'l'>;
  d.table.greater = num_compare<'>'>;
  d.table.greater_equal = num_compare<'g'>;
  d.table.equal = num_compare<'='>;
  d.table.not_equal = num_compare<'!'>;
  d.table.cast = num_cast;
  d.table.truthy = num_truthy;
  d.table.to_string = num_to_string;
  d.table.attribute_get = num_attr_get;
  d.table.attribute_set = num_attr_set;
  d.table.index_get = num_index_get;
  d.table.index_set = num_index_set;
  d.table.call = num_call;
  d.table.iterator_begin = num_iter_begin;
  d.table.iterator_next = num_iter_next;
  for (GLTANG_TypeOp op : {GLTANG_TYPE_OP_ADD, GLTANG_TYPE_OP_SUBTRACT, GLTANG_TYPE_OP_MULTIPLY, GLTANG_TYPE_OP_DIVIDE, GLTANG_TYPE_OP_MODULO,
           GLTANG_TYPE_OP_NEGATE, GLTANG_TYPE_OP_LESS, GLTANG_TYPE_OP_LESS_EQUAL, GLTANG_TYPE_OP_GREATER, GLTANG_TYPE_OP_GREATER_EQUAL,
           GLTANG_TYPE_OP_EQUAL, GLTANG_TYPE_OP_NOT_EQUAL, GLTANG_TYPE_OP_CAST, GLTANG_TYPE_OP_ATTRIBUTE_GET, GLTANG_TYPE_OP_ATTRIBUTE_SET,
           GLTANG_TYPE_OP_INDEX_GET, GLTANG_TYPE_OP_INDEX_SET, GLTANG_TYPE_OP_CALL, GLTANG_TYPE_OP_ITERATOR_NEXT}) {
    d.table.resumable_ops |= 1u << op;
  }
  d.table.continuations = continuations;
  d.table.continuation_count = 3;
  EXPECT_EQ(gltang_type_registry_add(registry, &d, &num), GLTANG_OK);
  GLTANG_TypeDescriptor e = GLTANG_TYPE_DESCRIPTOR_INIT;
  e.header.name = "inert";
  e.header.flags |= GRCORE_HOST_TYPE_THREAD_SAFE;
  EXPECT_EQ(gltang_type_registry_add(registry, &e, &inert), GLTANG_OK);
}

/// t.inert(): an instance of the type with no operations.
bool make_inert(GLTANG_NativeCall * call, void * user) {
  GLTANG_Handle h;
  if (gltang_handle_make_custom(call, num_of(user)->inert, &h) != GLTANG_OK) {
    return false;
  }
  gltang_call_return_handle(call, h);
  return true;
}

/// t.num(value, mode, hook): an instance; the hook is the callee of mode +8.
bool make_num(GLTANG_NativeCall * call, void * user) {
  Num * n = num_of(user);
  GLTANG_Handle v;
  NumBytes b = {0.0, 0};
  if (gltang_call_count(call) > 0 && gltang_call_arg(call, 0, &v) == GLTANG_OK) {
    b.value = gltang_handle_kind(call, v) == GLTANG_KIND_FLOAT ? gltang_handle_float(call, v) : static_cast<double>(gltang_handle_integer(call, v));
  }
  if (gltang_call_count(call) > 1) {
    b.mode = gltang_call_integer(call, 1);
  }
  GLTANG_Handle h;
  if (gltang_handle_make_custom(call, n->num, &h) != GLTANG_OK || gltang_handle_custom_write_bytes(call, h, 0, &b, sizeof(b)) != GLTANG_OK) {
    return false;
  }
  if (gltang_call_count(call) > 2) {
    GLTANG_Handle hook;
    if (gltang_call_arg(call, 2, &hook) != GLTANG_OK || gltang_handle_custom_slot_set(call, h, 0, hook) != GLTANG_OK) {
      return false;
    }
  }
  gltang_call_return_handle(call, h);
  return true;
}

constexpr const char * kPrelude = "use t; num = t.num; ";

/// A scenario of `body` after the prelude, with the type attached and `t.num` in the library; the frames each poll stood in are recorded.
Scenario scenario(Num & n, const std::string & body) {
  Scenario sc;
  sc.source = std::string(kPrelude) + body;
  sc.script = true;
  sc.before = [&n](Context & context) {
    GLTANG_Library * t = nullptr;
    ASSERT_EQ(gltang_library_create("t", &t), GLTANG_OK);
    ASSERT_EQ(gltang_library_add_native(t, "num", make_num, &n), GLTANG_OK);
    ASSERT_EQ(gltang_library_add_native(t, "inert", make_inert, &n), GLTANG_OK);
    ASSERT_EQ(gltang_library_add_library(context.library(), t), GLTANG_OK);
    gltang_library_release(t);
    ASSERT_EQ(gltang_execution_attach_types(context.execution, n.registry), GLTANG_OK);
  };
  return sc;
}

/// What a program of the corpus is expected to do in compiled code.
struct Program {
  const char * name;
  const char * body;
  bool leaves_after_float = false;  ///< An answer that is no float where compiled code holds a raw float leaves after the call.
  bool requests = false;            ///< A host callback asks for a guest call (mode +8).
  bool errors = false;              ///< Its value holds an error (the same on both tiers).
};

const Program kCorpus[] = {
    // Arithmetic, both operands value words: the type's answer, a num, in the slot.
    {"arithmetic", "function f(a, b, n) { s = a; i = 0; while (i < n) { s = s + b; s = s - 1; s = 2 * s; s = s / b; s = s % 7; i += 1; } return s as string; } "
                   "[f(t.num(3), t.num(2), 20), f(t.num(3, 2), 2, 20)];"},
    {"float answers", "function f(a, b, n) { r = []; i = 0; while (i < n) { r = [a + b, a - 1, 2 * a, a / b, a % 2]; i += 1; } return r; } [f(t.num(3, 1), t.num(2), 4)];"},
    {"reflected", "function f(a, n) { s = 0; i = 0; while (i < n) { s = 1 + a; s = 10 - s; s = 3 * s; i += 1; } return s as string; } [f(t.num(4), 9)];"},
    {"comparison", "function f(a, b, n) { c = 0; i = 0; while (i < n) { if (a < b) { c += 1; } if (a >= 2) { c += 10; } if (3 > a) { c += 100; } if (a == b) { c += 1000; } "
                   "if (a != 4) { c += 10000; } i += 1; } return c; } [f(t.num(1), t.num(2), 9), f(t.num(5), t.num(5), 9), f(t.num(2), 3, 9)];"},
    // A comparison answering an instance, tested by the jump after it (compiled with it: one helper makes
    // both, the instance's truth standing at the jump, where the second call's polls), as `if`'s `JMP_FALSE`
    // and `do`'s `JMP_TRUE`.
    {"comparison answering an instance", "function f(a, b, n) { c = 0; i = 0; while (i < n) { if (a < b) { c += 1; } if (3 > a) { c += 10; } "
                                         "j = 0; do { j += 1; c += 100; } while (a >= j); i += 1; } return c; } [f(t.num(1, 64), t.num(2), 5), f(t.num(3, 192), 2, 5)];"},
    {"negation", "function f(a, n) { s = a; i = 0; while (i < n) { s = -s; i += 1; } return s as string; } [f(t.num(3), 5), f(t.num(-1.5), 4)];"},
    {"truth", "function f(a, n) { c = 0; i = 0; while (i < n) { if (a) { c += 1; } if (!a) { c += 10; } c += (a && 1) == 1 ? 100 : 0; c += (a || 2) == 2 ? 1000 : 0; "
              "i += 1; } return c; } [f(t.num(1), 9), f(t.num(0), 9)];"},
    {"loop condition", "function f(a, n) { c = 0; while (a) { a = a - 1; c += 1; if (c > n) { break; } } return c; } [f(t.num(5), 99)];"},
    {"casts", "function f(a, n) { s = 0; t = \"\"; i = 0; while (i < n) { s = s + (a as int); t = a as string; b = a as bool; i += 1; } return [s, t, b]; } "
              "[f(t.num(7), 6), f(t.num(0), 3)];"},
    {"print", "function f(a, n) { i = 0; while (i < n) { print(a); print([a]); i += 1; } } f(t.num(2), 3);"},
    // A raw float beside an instance: boxed by the helper, and a float answer read raw.
    {"raw float, float answers", "function f(a, n) { s = 0.0; i = 0; while (i < n) { s = s + a * 0.5; s = 0.25 + a + s; if (a < 1.5) { s += 1.0; } "
                                 "s = s + (a as float); s = s + (a % 2.5 as float); i += 1; } return s as string; } [f(t.num(3, 1), 8), f(t.num(1, 1), 8)];"},
    {"raw float, comparisons", "function f(a, n) { c = 0; i = 0; while (i < n) { if (a < 2.5) { c += 1; } if (0.5 >= a) { c += 10; } if (a == 1.0) { c += 100; } i += 1; } return c; } "
                               "[f(t.num(1), 7), f(t.num(3), 7)];"},
    // An answer that is no float where compiled code holds one raw: the designed leave after the call.
    {"raw float, num answers", "function f(a) { s = a * 0.5; return s as string; } [f(t.num(3)), f(t.num(5)), f(t.num(7))];", true},
    // A host callback that asks for a guest call: compiled code leaves before the operation, the
    // interpreter calls the hook (compiled, entered at its call) and runs the operation again.
    {"requests", "function h(a, b) { return 5; } function f(a, n) { s = 0; i = 0; while (i < n) { s = s + (a + 1); s = s + (2 * a); i += 1; } return s; } "
                 "[f(t.num(1, 8, h), 6), f(t.num(2, 8, h), 6)];", false, true},
    {"requests of other operations", "function h(a, b) { return 3; } function f(a, n) { s = 0; i = 0; while (i < n) { s = s + -a; if (a < 2) { s += 1; } s = s + (a as int); "
                                     "i += 1; } return s; } [f(t.num(1, 8, h), 4)];", false, true},
    {"a request beside a raw float", "function h(a, b) { return 0.5; } function f(a, n) { s = 0.0; i = 0; while (i < n) { s = s + a * 2.0; i += 1; } return s as string; } "
                                     "[f(t.num(1, 8, h), 4)];", false, true},
    {"cast to float, its error", "function f(a) { return ((a as float) + 1) as string; } [f(t.num(3, 2)), f(t.num(4, 2))];", true, false, true},
    // The instructions story 10 compiles for an instance: attribute and index gets and stores, a call of
    // an instance, and iteration (of any value: an array's, and a host iterator's steps).
    {"attributes and indexes", "function f(a, n) { s = 0.0; i = 0; while (i < n) { s = s + a.v + a[i]; a.v = i; a[2] = a[1] + 1; i += 1; } return (s as string) + \" \" + (a.v as string); } "
                               "[f(t.num(3), 6)];"},
    {"calls of an instance", "function f(a, n) { s = 0; i = 0; while (i < n) { s = a(s, 1); s = s(); i += 1; } return s as string; } [f(t.num(2), 5)];"},
    {"iteration", "function f(a, n) { s = 0; for (x : a) { s = s + x; } for (x : [1, 2, 3]) { s = s + x; } for (k : [a, a]) { s = s + k; } return s as string; } "
                  "[f(t.num(4), 0), f(t.num(0), 0), f(t.num(2, 16), 0)];"},
    {"iteration ending in an error", "function f(a) { s = 0; for (x : a) { s = s + x; } return s; } [f(t.num(3, 4)), f(t.num(1, 4))];"},
    // The same error as the program's value: the loop is the last statement, so its value is the result
    // (the error step jumps past the loop exit's CLEAR_RESULT, as the interpreter's does).
    {"iteration error as the program's value", "s = 0; for (x : t.num(3, 4)) { s = s + x; }", false, false, true},
    {"map over a host collection", "function sq(x) { return x * x; } function f(a) { return a(sq); } [f(t.num(4)), f(t.num(3)), f(t.num(0))];", false, true},
    // A compound assignment, whose flag the type is told (the site's constant, which the inline cache
    // keeps): in place, `a` stays the instance `b` is through every iteration, so `b` sees each step; a
    // site that lost the flag at its hits would leave `b` at the first iteration's value.
    {"compound assignment in place", "function f(a, n) { b = a; i = 0; while (i < n) { a += 2; a -= 1; i += 1; } return [a as string, b as string]; } "
                                     "[f(t.num(1, 32), 6), f(t.num(1), 6)];"},
    {"requests of stores, calls and steps", "function h(a, b) { return 2; } function f(a, n) { s = 0; i = 0; while (i < n) { s = s + a.v + a[0] + a(1); a.v = 1; a[0] = 1; "
                                            "i += 1; } for (x : a) { s = s + x; } return s; } [f(t.num(3, 8, h), 3)];", false, true},
};

#ifdef GLTANG_WITH_JIT
void expect_corpus(Num & n, const Program & p) {
  SCOPED_TRACE(p.name);
  Scenario sc = scenario(n, p.body);
  Outcome plain, jit;
  jt::expect_same(sc, &plain, &jit);
  if (!p.errors) {
    EXPECT_EQ(plain.result.find("rror"), std::string::npos) << plain.result;
  }
  EXPECT_GT(jit.stats.functions_compiled, 0u);
  EXPECT_GT(jit.stats.custom_calls, 0u) << "the instance's operations were made from compiled code";
  EXPECT_EQ(jit.stats.deopts, 0u) << "no operation on an instance left compiled code";
  EXPECT_EQ(jit.stats.native_status_deopts, 0u);
  if (p.leaves_after_float) {
    EXPECT_GT(jit.stats.float_result_leaves, 0u);
  }
  else {
    EXPECT_EQ(jit.stats.float_result_leaves, 0u);
  }
  if (p.requests) {
    EXPECT_GT(jit.stats.request_leaves, 0u) << "each request left compiled code before its operation";
  }
  else {
    EXPECT_EQ(jit.stats.request_leaves, 0u);
  }
}
#endif  // GLTANG_WITH_JIT

}  // namespace

#ifdef GLTANG_WITH_JIT

TEST(JitCustom, EveryOperationOnAnInstanceIsMadeFromCompiledCodeWithTheInterpretersAnswersAndNoExit) {
  GLTANG_REQUIRE_JIT_BACKEND();
  Num n;
  for (const Program & p : kCorpus) {
    expect_corpus(n, p);
  }
}

// ---------------------------------------------------------------------------
// A `use` of a member a factory makes
// ---------------------------------------------------------------------------

namespace {

/// bank.me: a handle factory answering an instance (a host binding an account to a page).
bool make_me(GLTANG_NativeCall * call, void * user) {
  GLTANG_Handle h;
  NumBytes b = {4.0, 0};
  if (gltang_handle_make_custom(call, num_of(user)->num, &h) != GLTANG_OK || gltang_handle_custom_write_bytes(call, h, 0, &b, sizeof(b)) != GLTANG_OK) {
    return false;
  }
  gltang_call_return_handle(call, h);
  return true;
}

/// A scenario whose library `bank` holds a member of every kind a factory or a description makes.
Scenario bank_scenario(Num & n, const std::string & body) {
  Scenario sc = scenario(n, body);
  auto inner = sc.before;
  sc.before = [&n, inner](Context & context) {
    inner(context);
    GLTANG_Library * bank = nullptr;
    ASSERT_EQ(gltang_library_create("bank", &bank), GLTANG_OK);
    ASSERT_EQ(gltang_library_add_handle_factory(bank, "me", make_me, &n), GLTANG_OK);
    ASSERT_EQ(gltang_library_add_factory(bank, "limit", [](void *, GLTANG_HostValue * out) {
                out->kind = GLTANG_HOST_INTEGER;
                out->integer = 3;
                return true;
              }, nullptr), GLTANG_OK);
    ASSERT_EQ(gltang_library_add_factory(bank, "gone", [](void *, GLTANG_HostValue *) { return false; }, nullptr), GLTANG_OK);
    ASSERT_EQ(gltang_library_add_value_factory(bank, "cfg", [](void *, GLTANG_ValueDescription * out) {
                GLTANG_ValueRef array = {0, 0};
                GLTANG_ValueRef seven = {0, 0};
                return gltang_value_array(out, &array) == GLTANG_OK && gltang_value_integer(out, 7, &seven) == GLTANG_OK
                    && gltang_value_array_push(out, array, seven) == GLTANG_OK && gltang_value_set_root(out, array) == GLTANG_OK;
              }, nullptr), GLTANG_OK);
    GLTANG_ValueDescription * fixed = nullptr;
    ASSERT_EQ(gltang_value_description_create(nullptr, &fixed), GLTANG_OK);
    GLTANG_ValueRef eleven = {0, 0};
    ASSERT_EQ(gltang_value_integer(fixed, 11, &eleven), GLTANG_OK);
    ASSERT_EQ(gltang_value_set_root(fixed, eleven), GLTANG_OK);
    ASSERT_EQ(gltang_library_add_value(bank, "fixed", fixed), GLTANG_OK);
    gltang_value_description_release(fixed);
    ASSERT_EQ(gltang_library_add_integer(bank, "rate", 2), GLTANG_OK);
    ASSERT_EQ(gltang_library_add_library(context.library(), bank), GLTANG_OK);
    gltang_library_release(bank);
  };
  return sc;
}

}  // namespace

TEST(JitCustom, AUseOfAFactoryMemberIsMadeFromCompiledCodeAndWhatFollowsStaysCompiled) {
  GLTANG_REQUIRE_JIT_BACKEND();
  Num n;
  // A page's shape: its variables bound with `use` inside the function, from a handle factory (an
  // instance), a scalar factory, one that answers "not available", a value factory, a described
  // value and a constant, then operations on the instance. Before, the first `use` of a factory
  // member left compiled code and every operation after it ran interpreted.
  const char * body =
      "function show(k) { use bank.me as account; use bank.limit as lim; use bank.gone as g; use bank.cfg as cfg; use bank.fixed as fx; "
      "use bank.rate as r; use bank as b; s = 0; i = 0; while (i < k) { s = s + (account + lim) + cfg[0] + fx + r + b.limit; i += 1; } "
      "return [s as string, g, account.v as string]; } "
      "[show(5), show(3)];";
  Scenario sc = bank_scenario(n, body);
  Outcome plain, jit;
  jt::expect_same(sc, &plain, &jit);
  EXPECT_EQ(plain.result.find("rror"), std::string::npos) << plain.result;
  EXPECT_GT(jit.stats.functions_compiled, 0u);
  EXPECT_GT(jit.stats.custom_calls, 0u) << "the instance's operations were made from compiled code";
  EXPECT_EQ(jit.stats.deopts, 0u) << "no `use` of a member and no operation after it left compiled code";
  EXPECT_EQ(jit.stats.exits_counted, 0u);
  EXPECT_EQ(jit.stats.native_status_deopts, 0u);
  // Twelve `use` statements in compiled code (six per call of show; the top level's `use t` runs before anything compiles).
  EXPECT_GE(jit.stats.member_loads, 12u);
  // The same under the collector forced at every allocation: a factory's value made in compiled code is reachable.
  sc.torture = 1;
  Outcome tplain, tjit;
  jt::expect_same(sc, &tplain, &tjit);
  EXPECT_EQ(tplain.result, plain.result);
  EXPECT_EQ(tjit.stats.deopts, 0u);
}

TEST(JitCustom, AUseOfAFactoryMemberIsTheExitItWasWhereNativesCannotBeCalled) {
  GLTANG_REQUIRE_JIT_BACKEND();
  Num n;
  Scenario sc = bank_scenario(n, "function show() { use bank.me as account; use bank.limit as lim; return (account + lim) as string; } [show(), show()];");
  sc.natives_off = true;
  Outcome plain, jit;
  jt::expect_same(sc, &plain, &jit);
  EXPECT_GT(jit.stats.native_sites_unsupported, 0u) << "the site is counted as one natives would have compiled";
}

// ---------------------------------------------------------------------------
// The inline cache
// ---------------------------------------------------------------------------

/// A run of the compiled tier (every function compiled at its first poll), with the inline cache on or off.
Outcome compiled_run(Num & n, const std::string & body, bool ic_off) {
  Scenario sc = scenario(n, body);
  sc.ic_off = ic_off;
  return jt::run(sc, 1);
}

TEST(JitCustom, EveryProgramGivesTheSameAnswersFuelAndPollsWithTheInlineCacheOnAndOff) {
  GLTANG_REQUIRE_JIT_BACKEND();
  Num n;
  uint64_t hits = 0, misses = 0;
  for (const Program & p : kCorpus) {
    SCOPED_TRACE(p.name);
    Outcome on = compiled_run(n, p.body, false);
    Outcome off = compiled_run(n, p.body, true);
    ASSERT_TRUE(on.created);
    ASSERT_TRUE(off.created);
    EXPECT_EQ(on.key(), off.key()) << "the cache decides which function is called, never what it answers";
    EXPECT_EQ(on.polls, off.polls);
    EXPECT_EQ(on.natives_called, off.natives_called);
    ASSERT_EQ(on.identities.size(), off.identities.size());
    for (size_t i = 0; i < on.identities.size(); ++i) {
      EXPECT_TRUE(on.identities[i].function == off.identities[i].function && on.identities[i].offset == off.identities[i].offset) << "poll " << i;
    }
    // The operations made from compiled code are the same; only how each found its dispatch differs.
    EXPECT_EQ(on.stats.custom_calls, off.stats.custom_calls);
    EXPECT_EQ(on.stats.deopts, off.stats.deopts);
    EXPECT_EQ(on.stats.request_leaves, off.stats.request_leaves);
    EXPECT_EQ(on.stats.float_result_leaves, off.stats.float_result_leaves);
    EXPECT_EQ(off.stats.ic_hits + off.stats.ic_misses, 0u) << "the control: with the cache off nothing is looked up";
    EXPECT_LE(on.stats.ic_hits + on.stats.ic_misses, on.stats.custom_calls) << "only an operation on an instance looks its site up";
    hits += on.stats.ic_hits;
    misses += on.stats.ic_misses;
  }
  EXPECT_GT(hits, 100u) << "the comparison is not vacuous: the corpus's loops ran their operations from the cache";
  EXPECT_GT(misses, 20u) << "and each cached site missed at its first run";
}

TEST(JitCustom, ACompoundAssignmentInPlaceIsToldItsFlagAtEveryHitOfItsSite) {
  GLTANG_REQUIRE_JIT_BACKEND();
  Num n;
  Scenario sc = scenario(n, "function f(a, n) { b = a; i = 0; while (i < n) { a += 2; a -= 1; i += 1; } return [a as string, b as string]; } "
                            "[f(t.num(1, 32), 6), f(t.num(1), 6)];");
  Outcome plain, jit;
  jt::expect_same(sc, &plain, &jit);
  EXPECT_EQ(plain.result, "[[n7.000000, n7.000000], [n7.000000, n1.000000]]");
  EXPECT_GE(jit.stats.ic_hits, 20u) << "the two sites hit after their first misses";
}

TEST(JitCustom, ASiteMissesWhenItsOperandTypesChangeAndHitsWhenTheyRepeat) {
  GLTANG_REQUIRE_JIT_BACKEND();
  Num n;
  // One `+` site sees, in turn: num + num, num + num, num + 1, num + 1, 1 + num, inert + num, inert + num,
  // num + num. Its entry keeps both operands' types (an operand of a built-in kind is none), so each
  // change misses and refills the entry, and each repeat hits. `inert` has no `add`: its sum is the
  // num's reflected one, which declines an inert operand, so it is `Not supported`, made by the same
  // dispatch on a hit as on a miss. (The cast of the list is the top level's, not compiled code's.)
  const std::string body =
      "function f(a, b) { return a + b; } a = t.num(2); i = t.inert(); "
      "r = [f(a, a), f(a, a), f(a, 1), f(a, 1), f(1, a), f(i, a), f(i, a), f(a, a)]; r as string;";
  Scenario sc = scenario(n, body);
  Outcome plain, jit;
  jt::expect_same(sc, &plain, &jit);
  EXPECT_EQ(plain.result, "[n4.000000, n4.000000, n3.000000, n3.000000, n3.000000, Error: Not supported, Error: Not supported, n4.000000]");
  EXPECT_EQ(jit.stats.custom_calls, 8u);
  EXPECT_EQ(jit.stats.ic_misses, 5u);
  EXPECT_EQ(jit.stats.ic_hits, 3u);
  EXPECT_EQ(jit.stats.deopts, 0u);
  Outcome off = compiled_run(n, body, true);
  EXPECT_EQ(off.key(), jit.key());
}

TEST(JitCustom, ARawFloatBesideAnInstanceIsBoxedByTheHelperAndAFloatAnswerStaysRaw) {
  GLTANG_REQUIRE_JIT_BACKEND();
  Num n;
  Scenario sc = scenario(n, "function f(a, n) { s = 0.0; i = 0; while (i < n) { s = s + a * 0.5; i += 1; } return s as string; } f(t.num(3, 1), 10);");
  Outcome plain, jit;
  jt::expect_same(sc, &plain, &jit);
  EXPECT_EQ(plain.result, "15.");
  EXPECT_EQ(jit.stats.deopts, 0u);
  EXPECT_EQ(jit.stats.helper_float_boxes, 10u) << "each 0.5 beside the instance was boxed once, by the helper";
  EXPECT_EQ(jit.stats.float_result_leaves, 0u) << "every answer was a float, read raw";
}

TEST(JitCustom, AnAnswerThatIsNoFloatWhereCompiledCodeHoldsARawFloatLeavesAfterTheCallWithIt) {
  GLTANG_REQUIRE_JIT_BACKEND();
  Num n;
  // `a * 0.5` is a float operation to the analysis; the type answers a num, which a raw register
  // cannot hold: compiled code leaves after the call, with the num in the slot, and the rest of the
  // activation is the interpreter's.
  Scenario sc = scenario(n, "function f(a) { s = a * 0.5; return s as string; } [f(t.num(3)), f(t.num(4))];");
  Outcome plain, jit;
  jt::expect_same(sc, &plain, &jit);
  EXPECT_EQ(plain.result, "[n1.500000, n2.000000]");
  EXPECT_EQ(jit.stats.float_result_leaves, 2u);
  EXPECT_EQ(jit.stats.deopts, 0u) << "a designed leave, not an exit";
  EXPECT_EQ(jit.stats.exits_counted, 0u);
}

TEST(JitCustom, ALoopFreeFunctionEndingAtAModuloBesideARawFloatIsStillDeclined) {
  GLTANG_REQUIRE_JIT_BACKEND();
  Num n;
  // `x % 2.0` is compiled for an instance (its type's `%` through the raw helper) and is the box exit for
  // anything else, so a loop-free function with it on every path is declined as it was before story 10:
  // it would leave at every call. An instance's `%` is then its type's in the interpreter, with no exit.
  // A function with a loop (h) is compiled, and makes the instance's `%` from compiled code.
  Scenario sc = scenario(n, "function g(x) { return x % 2.0; } function h(x) { y = 0; j = 0; while (j < 2) { y = x % 2.0; j += 1; } "
                            "return y as string; } r = []; i = 0; "
                            "while (i < 12) { r = [g(5.5), g(t.num(5)) as string, h(t.num(7))]; i += 1; } r;");
  Outcome plain, jit;
  jt::expect_same(sc, &plain, &jit);
  EXPECT_EQ(plain.result, "[Error: Not supported, n1.000000, n1.000000]");
  EXPECT_EQ(jit.stats.functions_declined_expected, 1u);
  EXPECT_EQ(jit.stats.functions_discarded, 0u);
  EXPECT_GE(jit.stats.custom_calls, 24u);
  EXPECT_EQ(jit.stats.exits_counted, 0u);
  // The one exit is the top level's, at `g(5.5)`: a raw float as a call argument is the designed box exit,
  // and the interpreter runs the rest of the top level.
  EXPECT_EQ(jit.stats.exits_expected, 1u);
  EXPECT_EQ(jit.stats.deopts, 1u);
}

TEST(JitCustom, ARequestLeaveIsDesignedAndNeverCountsTowardTheDiscardLimit) {
  GLTANG_REQUIRE_JIT_BACKEND();
  Num n;
  // Forty calls of g, each a request: each leaves compiled code before its `+`, and the interpreter runs
  // the rest of that activation; the next call enters compiled g again. Five times the discard limit:
  // a leave that counted would have discarded g after eight.
  Scenario sc = scenario(n, "function h(a, b) { return 1; } function g(a) { return a + 1; } a = t.num(1, 8, h); r = 0; i = 0; "
                            "while (i < 40) { r = r + g(a); i += 1; } r;");
  Outcome plain, jit;
  jt::expect_same(sc, &plain, &jit);
  EXPECT_EQ(plain.result, "40");
  EXPECT_EQ(jit.stats.request_leaves, 40u);
  EXPECT_EQ(jit.stats.functions_discarded, 0u);
  EXPECT_EQ(jit.stats.exits_counted, 0u);
  EXPECT_EQ(jit.stats.deopts, 0u);
  EXPECT_EQ(jit.stats.native_status_deopts, 0u);
}

TEST(JitCustom, AStoreIntoAContainerThatIsNoInstanceKeepsItsExitAndALiteralsIsUnconditional) {
  GLTANG_REQUIRE_JIT_BACKEND();
  Num n;
  // An array's index store and a map's attribute store are the exits they were before story 10 (a
  // guard at the helper's site, counted); a store into a literal is the exit outright.
  Scenario sc = scenario(n, "function f(m, a) { m.k = 1; return m; } function g(a) { a[0] = 2; return a; } function h() { [0][0] = 1; return 0; } "
                            "[f({k: 0}, 0), g([1]), h()];");
  Outcome plain, jit;
  jt::expect_same(sc, &plain, &jit);
  EXPECT_EQ(jit.stats.custom_calls, 0u);
  EXPECT_EQ(jit.stats.deopts, 3u) << "each store left compiled code";
  EXPECT_EQ(jit.stats.exits_counted, 3u) << "and each counts, as it did";
}

TEST(JitCustom, AStoreIntoALiteralIsTheCountedExitAheadOfWhatFollowsIt) {
  GLTANG_REQUIRE_JIT_BACKEND();
  Num n;
  // The store ends the walk (store_into_literal), so a raw float returned after it is never reached in
  // compiled code: h is compiled, not declined (its first exit is a real one), and leaves at the store at
  // each call, counted, as it did before story 10.
  Scenario sc = scenario(n, "function h(x) { [0][0] = 1; return x * 1.5; } [h(2), h(4), h(6)];");
  Outcome plain, jit;
  jt::expect_same(sc, &plain, &jit);
  EXPECT_EQ(plain.result, "[3., 6., 9.]");
  EXPECT_EQ(jit.stats.functions_declined_expected, 0u);
  EXPECT_EQ(jit.stats.exits_counted, 3u) << "each call left at the store";
  EXPECT_EQ(jit.stats.exits_expected, 0u);
}

TEST(JitCustom, AnInlineOperationsHelperLeavesForAnOperandThatIsNoInstanceAsTheGuardExitItWas) {
  GLTANG_REQUIRE_JIT_BACKEND();
  // Unary minus, a test of truth, `!`, a cast to float and an operator beside a raw float, each given an
  // operand that is no host-defined value past its inline guard: the helper tests the operand and leaves
  // before its call (GLTANG_JIT_STATUS_OPERAND_GUARD), which is the guard exit the operation was before
  // story 10, and is classified as one: a deopt, counted, cause 0, and no native status leave. The cast and
  // the multiplication run in a loop, so that their functions are compiled and not declined (a loop-free
  // function whose every path ends at a raw float's box cannot repay its compile); `acc` is the raw float.
  const char * cases[] = {
      "function a(s) { return -s; } a(\"s\");",
      "function b(v) { if (v) { return 1; } return 0; } b(1);",
      "function c(v) { return !v; } c(2);",
      "function d(s) { r = 0; i = 0; while (i < 1) { r = s as float; i = i + 1; } return r; } d(\"s\");",
      "function e(s) { acc = 0.5; i = 0; while (i < 1) { acc = acc * s; i = i + 1; } return i; } e(\"s\");",
  };
  for (const char * source : cases) {
    SCOPED_TRACE(source);
    Num n;
    Scenario sc = scenario(n, source);
    Outcome plain, jit;
    jt::expect_same(sc, &plain, &jit);
    EXPECT_EQ(jit.stats.custom_calls, 0u);
    EXPECT_EQ(jit.stats.functions_declined_expected, 0u) << "the function ran compiled";
    EXPECT_EQ(jit.stats.deopts, 1u) << "the operation left compiled code";
    EXPECT_EQ(jit.stats.exits_counted, 1u) << "and counts, as a guard's exit does";
    EXPECT_EQ(jit.stats.native_status_deopts, 0u) << "it is no native's status leave";
    EXPECT_EQ(jit.stats.request_leaves, 0u);
    EXPECT_EQ(jit.stats.last_exit_cause, 0u) << "it is a guard's exit";
  }
}

TEST(JitCustom, AComparisonCompiledWithItsJumpLeavesAtTheJumpForAnAnswerItCannotTest) {
  GLTANG_REQUIRE_JIT_BACKEND();
  // A comparison and the conditional jump after it are compiled as one, and past their inline path one
  // helper makes both. An answer that is a boolean is tested there, with no exit, whatever the operands
  // (two strings). One the jump cannot test (the error a string beside an integer makes, or one an
  // instance's type declines into) leaves after the call, at the jump, with the answer in its slot: the
  // jump's guard exit, as it is where the two are compiled apart, counted, cause 0, the comparison not
  // made again.
  struct Case {
    const char * source;
    uint64_t exits;
  };
  const Case cases[] = {
      {"function f(s) { c = 0; if (s < \"b\") { c = 1; } return c; } [f(\"a\"), f(\"c\")];", 0u},
      {"function f(s) { if (s < 3) { return 1; } return 0; } f(\"s\");", 1u},
      {"function f(a) { if (a < \"x\") { return 1; } return 0; } f(t.num(1));", 1u},
      {"function f(s) { j = 0; do { j += 1; if (j > 2) { break; } } while (s < 3); return j; } f(\"s\");", 1u},
  };
  for (const Case & k : cases) {
    SCOPED_TRACE(k.source);
    Num n;
    Scenario sc = scenario(n, k.source);
    Outcome plain, jit;
    jt::expect_same(sc, &plain, &jit);
    EXPECT_GT(jit.stats.functions_compiled, 0u);
    EXPECT_EQ(jit.stats.functions_declined_expected, 0u);
    EXPECT_EQ(jit.stats.deopts, k.exits);
    EXPECT_EQ(jit.stats.exits_counted, k.exits) << "a guard's exit counts";
    EXPECT_EQ(jit.stats.native_status_deopts, 0u) << "it is no native's status leave";
    EXPECT_EQ(jit.stats.request_leaves, 0u);
    EXPECT_EQ(jit.stats.last_exit_cause, 0u) << "it is a guard's exit";
  }
}

TEST(JitCustom, ACalleeThatIsNoInstanceAndNoResumableNativeKeepsItsExit) {
  GLTANG_REQUIRE_JIT_BACKEND();
  Num n;
  // A callee the declarations do not name, tested when it runs: an instance goes to its type, anything
  // else (here an integer and a string) is the exit the call was.
  Scenario sc = scenario(n, "function f(c) { return c(1); } [f(t.num(2)) as string, f(3), f(\"s\")];");
  Outcome plain, jit;
  jt::expect_same(sc, &plain, &jit);
  EXPECT_EQ(jit.stats.custom_calls, 2u) << "the instance's call, and its answer's cast";
  EXPECT_EQ(jit.stats.deopts, 2u) << "the integer's call and the string's";
}

TEST(JitCustom, ALoopOverAValueThatIsNotIterableIsTheInterpretersErrorFromCompiledCode) {
  GLTANG_REQUIRE_JIT_BACKEND();
  Num n;
  // Iteration is compiled for every value (story 10): a string, an integer and null are not iterable,
  // and the loop's value is the interpreter's error, made by the iteration thunk with no exit.
  Scenario sc = scenario(n, "function f(a) { c = 0; for (x : a) { c += 1; } return c; } r = [f(\"ab\"), f(3), f(null), f([5, 6])]; for (x : 3) { } r;");
  Outcome plain, jit;
  jt::expect_same(sc, &plain, &jit);
  EXPECT_EQ(plain.result, "[0, 0, 0, 2]");
  EXPECT_EQ(jit.stats.deopts, 0u);
  EXPECT_GE(jit.stats.value_calls, 5u) << "each loop began with the iteration thunk";
}

TEST(JitCustom, AMapOverAHostCollectionPausedAtEveryStepAndResumedOnAnotherThreadIsTheSame) {
  GLTANG_REQUIRE_JIT_BACKEND();
  Num n;
  // map(fn) asks for one guest call per element; each pause, inside the callee or between the calls, is
  // resumed on a new thread, and the output, the fuel and every pause are the uninterrupted run's.
  for (uint64_t step : {5u, 11u, 29u}) {
    Scenario sc = scenario(n, "function sq(x) { k = 0; while (k < 3) { k += 1; } return x * x; } function f(a) { return a(sq); } "
                              "r = [f(t.num(5)), f(t.num(3))]; for (x : t.num(3)) { r = r + [x]; } r;");
    sc.fuel = step;
    sc.step = step;
    sc.resume_elsewhere = true;
    Outcome plain, jit;
    jt::expect_same(sc, &plain, &jit);
    EXPECT_EQ(plain.result, "[[0, 1, 4, 9, 16], [0, 1, 4], 3, 2, 1]") << "resumed after every " << step << " units of fuel";
    EXPECT_GT(jit.pauses.size(), 10u);
    EXPECT_EQ(jit.stats.deopts, 0u);
    if (HasFailure()) {
      return;
    }
  }
}

TEST(JitCustom, AnOperandThatIsNoInstanceKeepsItsExit) {
  GLTANG_REQUIRE_JIT_BACKEND();
  Num n;
  // A string beside a raw float is no instance: the operation's guard exit, as before story 10.
  Scenario sc = scenario(n, "function f(a) { return a * 0.5; } [f(\"x\"), f(\"y\")];");
  Outcome plain, jit;
  jt::expect_same(sc, &plain, &jit);
  EXPECT_EQ(jit.stats.custom_calls, 0u);
  EXPECT_GT(jit.stats.deopts, 0u);
  EXPECT_EQ(jit.stats.helper_float_boxes, 0u);
}

#else  // GLTANG_WITH_JIT

TEST(NoJitCustom, EveryProgramRunsOnTheInterpreterAloneWithTheSameAnswersAndNothingCompiled) {
  Num n;
  for (const Program & p : kCorpus) {
    SCOPED_TRACE(p.name);
    Scenario sc = scenario(n, p.body);
    Outcome plain, again;
    jt::expect_same(sc, &plain, &again);
    if (!p.errors) {
      EXPECT_EQ(plain.result.find("rror"), std::string::npos) << plain.result;
    }
    EXPECT_FALSE(plain.raw.empty() && plain.result.empty()) << "the program ran to an answer";
    EXPECT_EQ(again.stats.functions_compiled + again.stats.custom_calls + again.stats.request_leaves + again.stats.float_result_leaves + again.stats.deopts, 0u);
  }
}

#endif  // GLTANG_WITH_JIT

int main(int argc, char ** argv) {
  ::testing::InitGoogleTest(&argc, argv);
  return RUN_ALL_TESTS();
}
