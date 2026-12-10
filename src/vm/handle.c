/*
 * SPDX-License-Identifier: LGPL-3.0-only
 *
 * Copyright (C) 2026 Corey Pennycuff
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
 * Handles (handle.h): how a host function touches the program's values while the
 * program runs.
 *
 * A **scope** is a window onto the execution's temporary roots (`temps`), which
 * the collector already reads as precise slots and rewrites when it moves an
 * object. The first handle call of a callback opens one: it records where the
 * window starts, takes the next serial, and remembers the scope it replaces. A
 * handle is the serial and the position in the window. Closing the scope drops
 * the window and puts the outer scope back; nothing else has to be done for a
 * handle to survive a collection, which is the point of building it on `temps`.
 *
 * Nothing in the window is ever held by a C variable across a call that can
 * collect: a constructor reads the values it needs out of the handle slots after
 * its allocation, and puts a result it has not yet given a handle to on `temps`
 * (above the window) until it has.
 *
 * A **persistent handle** is the same idea in a table of the execution's that
 * outlives callbacks; its slots are reported to the collector as roots.
 */

#include <ghoti.io/lang-tang/macros.h>

#include <string.h>
#include <ghoti.io/runtime-core/b/handles.h>
#include <ghoti.io/runtime-heap/id.h>
#include "../library/continuations.h"
#include "vm_internal.h"

#define SCOPE_LIMIT_MAX ((size_t)1 << 20)
#define PERSISTENT_LIMIT_MAX ((size_t)1 << 20)

// ---------------------------------------------------------------------------
// Scopes
// ---------------------------------------------------------------------------

/** The handle state of an execution, made the first time it is wanted; NULL when memory is out. */
static GLTANG_HandleState * state_of(GLTANG_Execution * exec) {
  if (!exec->handles) {
    exec->handles = gcu_allocator_calloc(exec->allocator, 1, sizeof(GLTANG_HandleState));
    if (exec->handles) {
      exec->handles->scope_limit = GLTANG_SCOPE_LIMIT_DEFAULT;
      exec->handles->persistent_limit = GLTANG_PERSISTENT_LIMIT_DEFAULT;
    }
  }
  return exec->handles;
}

GLTANG_HandleState * gltang_vm_handle_state(GLTANG_Execution * exec) {
  return state_of(exec);
}

static bool frame_push(GLTANG_Execution * exec) {
  GLTANG_HandleState * hs = state_of(exec);
  if (!hs) {
    return false;
  }
  if (hs->scope_serial == UINT32_MAX) {
    return false;
  }
  if (hs->frame_count == hs->frame_capacity) {
    size_t grown = hs->frame_capacity ? hs->frame_capacity * 2u : 8u;
    GLTANG_HostScope * bigger = gcu_allocator_realloc(exec->allocator, hs->frames, grown * sizeof(*bigger));
    if (!bigger) {
      return false;
    }
    hs->frames = bigger;
    hs->frame_capacity = grown;
  }
  GLTANG_HostScope * f = &hs->frames[hs->frame_count++];
  f->serial = ++hs->scope_serial;
  f->base = exec->temp_count;
  f->count = 0;
  return true;
}

static bool scope_ensure(GLTANG_NativeCall * call) {
  if (call->scope) {
    return true;
  }
  GLTANG_Execution * exec = call->exec;
  size_t floor = exec->handles ? exec->handles->frame_count : 0;
  if (!frame_push(exec)) {
    return false;
  }
  GLTANG_HandleState * hs = exec->handles;
  call->frame_floor = floor;
  call->scope = hs->frames[floor].serial;
  return true;
}

/**
 * Lets go of the instances gltang_handle_custom_bytes pinned for the callback whose scope is `scope`: the pointers it
 * handed out end here. A callback's pins are the top of the list while it runs (a nested callback's are above them and
 * gone by the time it returns), so they are popped while they carry its serial. Out of line: almost no scope has one.
 */
static void __attribute__((noinline)) unpin_scope(GLTANG_Execution * exec, GLTANG_HandleState * hs, uint32_t scope) {
  while (hs->pin_count && hs->pins[hs->pin_count - 1u].scope == scope) {
    --hs->pin_count;
    (void)grheap_unpin(exec->heap, hs->pins[hs->pin_count].object);
  }
}

void gltang_vm_scope_close(GLTANG_NativeCall * call) {
  if (!call->scope) {
    return;
  }
  GLTANG_Execution * exec = call->exec;
  GLTANG_HandleState * hs = exec->handles;
  if (__builtin_expect(hs->pin_count != 0, 0)) {
    unpin_scope(exec, hs, call->scope);
  }
  if (hs->frame_count > call->frame_floor) {
    gltang_vm_temp_release(exec, hs->frames[call->frame_floor].base);
    hs->frame_count = call->frame_floor;
  }
  call->scope = 0;
}

/** The frame of this call that the handle belongs to, or NULL. */
static const GLTANG_HostScope * frame_of(const GLTANG_NativeCall * call, GLTANG_Handle handle) {
  if (!call || !call->scope || !handle.scope) {
    return NULL;
  }
  const GLTANG_HandleState * hs = call->exec->handles;
  for (size_t i = hs->frame_count; i > call->frame_floor; --i) {
    const GLTANG_HostScope * f = &hs->frames[i - 1u];
    if (f->serial == handle.scope) {
      return handle.index < f->count ? f : NULL;
    }
  }
  return NULL;
}

static bool handle_ok(const GLTANG_NativeCall * call, GLTANG_Handle handle) {
  return frame_of(call, handle) != NULL;
}

GLTANG_Value gltang_vm_handle_value(const GLTANG_NativeCall * call, GLTANG_Handle handle, bool * ok) {
  const GLTANG_HostScope * f = frame_of(call, handle);
  if (!f) {
    *ok = false;
    return GLTANG_V_NULL;
  }
  *ok = true;
  return call->exec->temps[f->base + handle.index];
}

/** Gives `v` a handle in the innermost frame. A scope that is full, or memory that is out, is the callback's out-of-memory result. */
static GLTANG_Result push_handle(GLTANG_NativeCall * call, GLTANG_Value v, GLTANG_Handle * out) {
  GLTANG_Execution * exec = call->exec;
  if (!scope_ensure(call)) {
    call->scope_oom = true;
    return GLTANG_ERR_LIMIT;
  }
  GLTANG_HandleState * hs = exec->handles;
  GLTANG_HostScope * top = &hs->frames[hs->frame_count - 1u];
  // The frames are contiguous: nothing else is on the temporaries above them between calls.
  assert(exec->temp_count == top->base + top->count);
  const size_t live = exec->temp_count - hs->frames[call->frame_floor].base;
  if (live >= hs->scope_limit || !gltang_vm_temp_push(exec, v)) {
    call->scope_oom = true;
    return GLTANG_ERR_LIMIT;
  }
  out->scope = top->serial;
  out->index = (uint32_t)top->count++;
  return GLTANG_OK;
}

GLTANG_Result gltang_vm_handle_push(GLTANG_NativeCall * call, GLTANG_Value v, GLTANG_Handle * out) {
  return push_handle(call, v, out);
}

GLTANG_Result gltang_handle_push_frame(GLTANG_NativeCall * call) {
  if (!call) {
    return GLTANG_ERR_INVALID;
  }
  if (!scope_ensure(call) || !frame_push(call->exec)) {
    call->scope_oom = true;
    return GLTANG_ERR_LIMIT;
  }
  return GLTANG_OK;
}

GLTANG_Result gltang_handle_pop_frame(GLTANG_NativeCall * call) {
  if (!call || !call->scope || call->exec->handles->frame_count <= call->frame_floor + 1u) {
    return GLTANG_ERR_INVALID;   // none pushed by this call: the first frame is the scope itself
  }
  GLTANG_Execution * exec = call->exec;
  GLTANG_HandleState * hs = exec->handles;
  GLTANG_HostScope * top = &hs->frames[hs->frame_count - 1u];
  gltang_vm_temp_release(exec, top->base);
  --hs->frame_count;
  return GLTANG_OK;
}

/** What a failed allocation answered with becomes the callback's result. */
static GLTANG_Result failed_value(GLTANG_NativeCall * call, GLTANG_Value v) {
  if (v == GLTANG_V_UNWIND) {
    call->scope_unwind = true;
    return GLTANG_ERR_LIMIT;
  }
  if (v == call->exec->roots[GLTANG_ROOT_OOM]) {
    call->scope_oom = true;
    return GLTANG_ERR_LIMIT;
  }
  return GLTANG_OK;
}

static bool is_failure(const GLTANG_NativeCall * call, GLTANG_Value v) {
  return v == GLTANG_V_UNWIND || v == call->exec->roots[GLTANG_ROOT_OOM];
}

// ---------------------------------------------------------------------------
// Arguments, the bound value, the answer
// ---------------------------------------------------------------------------

GLTANG_Result gltang_call_arg(GLTANG_NativeCall * call, size_t index, GLTANG_Handle * out) {
  if (!call || !out || index >= call->argc) {
    return GLTANG_ERR_INVALID;
  }
  GLTANG_Handle h;
  GLTANG_Result r = push_handle(call, call->args[index], &h);
  if (r == GLTANG_OK) {
    *out = h;
  }
  return r;
}

void * gltang_call_host_context(const GLTANG_NativeCall * call) {
  return call && call->exec ? call->exec->host_context : NULL;
}

GLTANG_Result gltang_call_bound(GLTANG_NativeCall * call, GLTANG_Handle * out) {
  if (!call || !out) {
    return GLTANG_ERR_INVALID;
  }
  GLTANG_Handle h;
  GLTANG_Result r = push_handle(call, call->resume_state, &h);
  if (r == GLTANG_OK) {
    *out = h;
  }
  return r;
}

// ---------------------------------------------------------------------------
// Readers
// ---------------------------------------------------------------------------

bool gltang_handle_valid(const GLTANG_NativeCall * call, GLTANG_Handle handle) {
  return handle_ok(call, handle);
}

static GLTANG_Value read(const GLTANG_NativeCall * call, GLTANG_Handle handle, GLTANG_ValueKind kind, bool * ok) {
  GLTANG_Value v = gltang_vm_handle_value(call, handle, ok);
  if (*ok && gltang_vm_kind(v) != kind) {
    *ok = false;
  }
  return v;
}

GLTANG_ValueKind gltang_handle_kind(const GLTANG_NativeCall * call, GLTANG_Handle handle) {
  bool ok;
  GLTANG_Value v = gltang_vm_handle_value(call, handle, &ok);
  return ok ? gltang_vm_kind(v) : GLTANG_KIND_NULL;
}

bool gltang_handle_bool(const GLTANG_NativeCall * call, GLTANG_Handle handle) {
  bool ok;
  GLTANG_Value v = read(call, handle, GLTANG_KIND_BOOL, &ok);
  return ok && v == GLTANG_V_TRUE;
}

int64_t gltang_handle_integer(const GLTANG_NativeCall * call, GLTANG_Handle handle) {
  bool ok;
  GLTANG_Value v = read(call, handle, GLTANG_KIND_INTEGER, &ok);
  return ok ? gltang_vm_int(v) : 0;
}

double gltang_handle_float(const GLTANG_NativeCall * call, GLTANG_Handle handle) {
  bool ok;
  GLTANG_Value v = read(call, handle, GLTANG_KIND_FLOAT, &ok);
  return ok ? gltang_vm_float(v) : 0.0;
}

const char * gltang_handle_text(const GLTANG_NativeCall * call, GLTANG_Handle handle, size_t * out_length) {
  bool ok;
  GLTANG_Value v = read(call, handle, GLTANG_KIND_STRING, &ok);
  if (!ok) {
    return NULL;
  }
  const GLTANG_StringBlock * s = gltang_vm_string(v);
  if (out_length) {
    *out_length = (size_t)s->byte_length;
  }
  return gltang_string_bytes(s);
}

size_t gltang_handle_copy_text(const GLTANG_NativeCall * call, GLTANG_Handle handle, char * buffer, size_t capacity) {
  bool ok;
  GLTANG_Value v = read(call, handle, GLTANG_KIND_STRING, &ok);
  if (!ok) {
    if (buffer && capacity) {
      buffer[0] = '\0';
    }
    return 0;
  }
  const GLTANG_StringBlock * s = gltang_vm_string(v);
  size_t length = (size_t)s->byte_length;
  if (buffer && capacity) {
    size_t n = length < capacity - 1u ? length : capacity - 1u;
    memcpy(buffer, gltang_string_bytes(s), n);
    buffer[n] = '\0';
  }
  return length;
}

size_t gltang_handle_string_graphemes(const GLTANG_NativeCall * call, GLTANG_Handle handle) {
  bool ok;
  GLTANG_Value v = read(call, handle, GLTANG_KIND_STRING, &ok);
  return ok ? (size_t)gltang_vm_string(v)->grapheme_length : 0;
}

size_t gltang_handle_string_segments(const GLTANG_NativeCall * call, GLTANG_Handle handle) {
  bool ok;
  GLTANG_Value v = read(call, handle, GLTANG_KIND_STRING, &ok);
  return ok ? (size_t)gltang_vm_string(v)->segment_count : 0;
}

bool gltang_handle_string_segment(const GLTANG_NativeCall * call, GLTANG_Handle handle, size_t index, GLTANG_StringSegment * out) {
  bool ok;
  GLTANG_Value v = read(call, handle, GLTANG_KIND_STRING, &ok);
  if (!ok || !out || out->size != sizeof(GLTANG_StringSegment)) {
    return false;
  }
  const GLTANG_StringBlock * s = gltang_vm_string(v);
  if (index >= s->segment_count) {
    return false;
  }
  const uint64_t * segments = gltang_string_segments(s);
  size_t first = GLTANG_SEGMENT_FIRST(segments[index]);
  size_t next = index + 1u < s->segment_count ? GLTANG_SEGMENT_FIRST(segments[index + 1u]) : (size_t)s->grapheme_length;
  size_t begin = gltang_string_byte_offset(s, first);
  size_t end = gltang_string_byte_offset(s, next);
  out->offset = begin;
  out->length = end - begin;
  out->encoding = GLTANG_SEGMENT_TYPE(segments[index]);
  return true;
}

size_t gltang_handle_array_length(const GLTANG_NativeCall * call, GLTANG_Handle handle) {
  bool ok;
  GLTANG_Value v = read(call, handle, GLTANG_KIND_ARRAY, &ok);
  return ok ? (size_t)gltang_vm_array(v)->length : 0;
}

GLTANG_Result gltang_handle_array_get(GLTANG_NativeCall * call, GLTANG_Handle array, size_t index, GLTANG_Handle * out) {
  bool ok;
  GLTANG_Value v = read(call, array, GLTANG_KIND_ARRAY, &ok);
  if (!ok || !out || index >= gltang_vm_array(v)->length) {
    return GLTANG_ERR_INVALID;
  }
  GLTANG_Handle h;
  GLTANG_Result r = push_handle(call, gltang_vm_array(v)->store.typed->slots[index], &h);
  if (r == GLTANG_OK) {
    *out = h;
  }
  return r;
}

size_t gltang_handle_map_count(const GLTANG_NativeCall * call, GLTANG_Handle handle) {
  bool ok;
  GLTANG_Value v = read(call, handle, GLTANG_KIND_MAP, &ok);
  return ok ? (size_t)gltang_vm_map(v)->count : 0;
}

GLTANG_Result gltang_handle_map_get(GLTANG_NativeCall * call, GLTANG_Handle map, const char * key, size_t key_length, bool * found, GLTANG_Handle * out) {
  bool ok;
  GLTANG_Value v = read(call, map, GLTANG_KIND_MAP, &ok);
  if (!ok || !out || (!key && key_length)) {
    return GLTANG_ERR_INVALID;
  }
  bool present;
  GLTANG_Value member = gltang_vm_map_get(v, key ? key : "", key_length, &present);
  if (found) {
    *found = present;
  }
  if (!present) {
    return GLTANG_OK;
  }
  GLTANG_Handle h;
  GLTANG_Result r = push_handle(call, member, &h);
  if (r == GLTANG_OK) {
    *out = h;
  }
  return r;
}

static GLTANG_Result map_entry(GLTANG_NativeCall * call, GLTANG_Handle map, size_t index, size_t part, GLTANG_Handle * out) {
  bool ok;
  GLTANG_Value v = read(call, map, GLTANG_KIND_MAP, &ok);
  if (!ok || !out || index >= gltang_vm_map(v)->count) {
    return GLTANG_ERR_INVALID;
  }
  GLTANG_Handle h;
  GLTANG_Result r = push_handle(call, gltang_vm_map(v)->store.typed->slots[2u * index + part], &h);
  if (r == GLTANG_OK) {
    *out = h;
  }
  return r;
}

GLTANG_Result gltang_handle_map_key_at(GLTANG_NativeCall * call, GLTANG_Handle map, size_t index, GLTANG_Handle * out) {
  return map_entry(call, map, index, 0, out);
}

GLTANG_Result gltang_handle_map_value_at(GLTANG_NativeCall * call, GLTANG_Handle map, size_t index, GLTANG_Handle * out) {
  return map_entry(call, map, index, 1, out);
}

// ---------------------------------------------------------------------------
// Constructors
// ---------------------------------------------------------------------------

/** Gives a value that was just made a handle, or turns a failed allocation into the callback's result. */
static GLTANG_Result made(GLTANG_NativeCall * call, GLTANG_Value v, GLTANG_Handle * out) {
  if (is_failure(call, v)) {
    return failed_value(call, v);
  }
  GLTANG_Handle h;
  GLTANG_Result r = push_handle(call, v, &h);
  if (r == GLTANG_OK) {
    *out = h;
  }
  return r;
}

GLTANG_Result gltang_handle_make_null(GLTANG_NativeCall * call, GLTANG_Handle * out) {
  return call && out ? made(call, GLTANG_V_NULL, out) : GLTANG_ERR_INVALID;
}

GLTANG_Result gltang_handle_make_bool(GLTANG_NativeCall * call, bool value, GLTANG_Handle * out) {
  return call && out ? made(call, gltang_v_from_bool(value), out) : GLTANG_ERR_INVALID;
}

GLTANG_Result gltang_handle_make_integer(GLTANG_NativeCall * call, int64_t value, GLTANG_Handle * out) {
  return call && out ? made(call, gltang_vm_make_int(call->exec, value), out) : GLTANG_ERR_INVALID;
}

GLTANG_Result gltang_handle_make_float(GLTANG_NativeCall * call, double value, GLTANG_Handle * out) {
  return call && out ? made(call, gltang_vm_make_float(call->exec, value), out) : GLTANG_ERR_INVALID;
}

GLTANG_Result gltang_handle_make_string(GLTANG_NativeCall * call, const char * text, size_t length, GLTANG_String_Type encoding, GLTANG_Handle * out) {
  if (!call || !out || (!text && length) || (unsigned)encoding > (unsigned)GLTANG_UNICODE_STRING_TYPE_JAVASCRIPT) {
    return GLTANG_ERR_INVALID;
  }
  GLTANG_Value v = gltang_vm_string_from_utf8(call->exec, text ? text : "", length, encoding);
  if (v == GLTANG_V_NULL) {
    // Text that is not UTF-8 (the engine answers null for it).
    return GLTANG_ERR_INVALID;
  }
  return made(call, v, out);
}

GLTANG_Result gltang_handle_make_concat(GLTANG_NativeCall * call, GLTANG_Handle first, GLTANG_Handle second, GLTANG_Handle * out) {
  bool ok_a, ok_b;
  GLTANG_Value a = read(call, first, GLTANG_KIND_STRING, &ok_a);
  GLTANG_Value b = read(call, second, GLTANG_KIND_STRING, &ok_b);
  if (!ok_a || !ok_b || !out) {
    return GLTANG_ERR_INVALID;
  }
  return made(call, gltang_vm_string_concat(call->exec, a, b), out);
}

GLTANG_Result gltang_handle_make_array(GLTANG_NativeCall * call, size_t capacity, GLTANG_Handle * out) {
  if (!call || !out) {
    return GLTANG_ERR_INVALID;
  }
  return made(call, gltang_vm_array_new(call->exec, capacity), out);
}

GLTANG_Result gltang_handle_make_map(GLTANG_NativeCall * call, size_t capacity, GLTANG_Handle * out) {
  if (!call || !out) {
    return GLTANG_ERR_INVALID;
  }
  return made(call, gltang_vm_map_new(call->exec, capacity), out);
}

/**
 * The copy of `value` that is stored into a container (the language copies a
 * container, and an instance of a value type, it stores), held on the
 * temporaries above the window until the caller has stored it. Returns the
 * mark to release to, or SIZE_MAX with the callback's result set.
 */
static size_t hold_stored_copy(GLTANG_NativeCall * call, GLTANG_Value value, GLTANG_Result * r) {
  GLTANG_Execution * exec = call->exec;
  size_t mark = gltang_vm_temp_mark(exec);
  GLTANG_Value copy = gltang_vm_op_adopt(exec, value);
  if (is_failure(call, copy)) {
    *r = failed_value(call, copy);
    return SIZE_MAX;
  }
  if (copy != value && gltang_vm_is_error(copy)) {
    // The copy failed with an error of its own (a value type's `copy` answered one, or no copy; a container or an
    // instance past the depth limit). Nothing is stored, and the error is the callback's answer, as a guest store
    // makes it the operation's value (ops.c); an error stored as it is was the source itself, and is not this.
    gltang_call_return_error(call, gltang_vm_error_kind(copy));
    *r = GLTANG_ERR_LIMIT;
    return SIZE_MAX;
  }
  if (!gltang_vm_temp_push(exec, copy)) {
    call->scope_oom = true;
    *r = GLTANG_ERR_LIMIT;
    return SIZE_MAX;
  }
  *r = GLTANG_OK;
  return mark;
}

GLTANG_Result gltang_handle_array_push(GLTANG_NativeCall * call, GLTANG_Handle array, GLTANG_Handle element) {
  bool ok_a, ok_e;
  GLTANG_Value a = read(call, array, GLTANG_KIND_ARRAY, &ok_a);
  GLTANG_Value e = gltang_vm_handle_value(call, element, &ok_e);
  if (!ok_a || !ok_e) {
    return GLTANG_ERR_INVALID;
  }
  GLTANG_Execution * exec = call->exec;
  GLTANG_Result r;
  size_t mark = hold_stored_copy(call, e, &r);
  if (mark == SIZE_MAX) {
    return r;
  }
  // The array is read again from its handle after every call that can collect.
  a = gltang_vm_handle_value(call, array, &ok_a);
  size_t length = (size_t)gltang_vm_array(a)->length;
  GLTANG_Value grown = gltang_vm_array_grow(exec, a, length + 1u);
  if (is_failure(call, grown)) {
    gltang_vm_temp_release(exec, mark);
    return failed_value(call, grown);
  }
  a = gltang_vm_handle_value(call, array, &ok_a);
  gltang_vm_array_set(exec, a, length, gltang_vm_temp_at(exec, mark));
  gltang_vm_temp_release(exec, mark);
  return GLTANG_OK;
}

GLTANG_Result gltang_handle_map_set(GLTANG_NativeCall * call, GLTANG_Handle map, const char * key, size_t key_length, GLTANG_String_Type key_encoding, GLTANG_Handle value) {
  bool ok_m, ok_v;
  (void)read(call, map, GLTANG_KIND_MAP, &ok_m);
  GLTANG_Value v = gltang_vm_handle_value(call, value, &ok_v);
  if (!ok_m || !ok_v || (!key && key_length) || (unsigned)key_encoding > (unsigned)GLTANG_UNICODE_STRING_TYPE_JAVASCRIPT) {
    return GLTANG_ERR_INVALID;
  }
  GLTANG_Execution * exec = call->exec;
  GLTANG_Result r;
  size_t mark = hold_stored_copy(call, v, &r);
  if (mark == SIZE_MAX) {
    return r;
  }
  GLTANG_Value k = gltang_vm_string_from_utf8(exec, key ? key : "", key_length, key_encoding);
  if (k == GLTANG_V_NULL) {
    gltang_vm_temp_release(exec, mark);
    return GLTANG_ERR_INVALID;
  }
  if (is_failure(call, k)) {
    gltang_vm_temp_release(exec, mark);
    return failed_value(call, k);
  }
  if (!gltang_vm_temp_push(exec, k)) {
    gltang_vm_temp_release(exec, mark);
    call->scope_oom = true;
    return GLTANG_ERR_LIMIT;
  }
  // Every value is read again from where it is held: the copy and the key from
  // the temporaries, the map from its handle.
  GLTANG_Value m = gltang_vm_handle_value(call, map, &ok_m);
  GLTANG_Value set = gltang_vm_map_set(exec, m, gltang_vm_temp_at(exec, mark + 1u), gltang_vm_temp_at(exec, mark));
  gltang_vm_temp_release(exec, mark);
  if (is_failure(call, set)) {
    return failed_value(call, set);
  }
  return GLTANG_OK;
}

/** Remembers a library the execution has to keep alive; from its allocator, so it is charged. */
static bool keep_library(GLTANG_Execution * exec, GLTANG_Library * library) {
  GLTANG_HandleState * hs = state_of(exec);
  if (!hs) {
    return false;
  }
  if (hs->held_library_count == hs->held_library_capacity) {
    size_t grown = hs->held_library_capacity ? hs->held_library_capacity * 2u : 8u;
    GLTANG_Library ** bigger = gcu_allocator_realloc(exec->allocator, hs->held_libraries, grown * sizeof(*bigger));
    if (!bigger) {
      return false;
    }
    hs->held_libraries = bigger;
    hs->held_library_capacity = grown;
  }
  hs->held_libraries[hs->held_library_count++] = library;
  return true;
}

/** Remembers a native record the execution owns. */
static bool keep_member(GLTANG_Execution * exec, GLTANG_LibraryMember * member) {
  GLTANG_HandleState * hs = state_of(exec);
  if (!hs) {
    return false;
  }
  if (hs->owned_member_count == hs->owned_member_capacity) {
    size_t grown = hs->owned_member_capacity ? hs->owned_member_capacity * 2u : 8u;
    GLTANG_LibraryMember ** bigger = gcu_allocator_realloc(exec->allocator, hs->owned_members, grown * sizeof(*bigger));
    if (!bigger) {
      return false;
    }
    hs->owned_members = bigger;
    hs->owned_member_capacity = grown;
  }
  hs->owned_members[hs->owned_member_count++] = member;
  return true;
}

GLTANG_Result gltang_handle_make_library(GLTANG_NativeCall * call, GLTANG_Library * library, GLTANG_Handle * out) {
  if (!call || !library || !out) {
    return GLTANG_ERR_INVALID;
  }
  GLTANG_Execution * exec = call->exec;
  bool held = false;
  const GLTANG_HandleState * seen = exec->handles;
  for (size_t i = 0; seen && i < seen->held_library_count; ++i) {
    held = held || seen->held_libraries[i] == library;
  }
  if (!held) {
    GLTANG_Library * attached = gltang_library_attach(library);
    if (!attached || !keep_library(exec, attached)) {
      gltang_library_release(attached);
      call->scope_oom = true;
      return GLTANG_ERR_LIMIT;
    }
  }
  return made(call, gltang_vm_make_library_value(exec, library), out);
}

/** The native a run-time record stands for, with the table of a resumable one (copied into the execution's allocator). */
static GLTANG_Result make_native(GLTANG_NativeCall * call, GLTANG_NativeFn function, void * user, const GLTANG_Continuation * table, size_t table_count, GLTANG_Handle bound, GLTANG_Handle * out) {
  if (!call || !function || !out) {
    return GLTANG_ERR_INVALID;
  }
  if (table && !gltang_continuations_valid(table, table_count)) {
    return GLTANG_ERR_INVALID;
  }
  GLTANG_Execution * exec = call->exec;
  GLTANG_Value b = GLTANG_V_NULL;
  size_t mark = gltang_vm_temp_mark(exec);
  if (bound.scope || bound.index) {
    bool ok;
    GLTANG_Value v = gltang_vm_handle_value(call, bound, &ok);
    if (!ok) {
      return GLTANG_ERR_INVALID;
    }
    GLTANG_Result r;
    mark = hold_stored_copy(call, v, &r);
    if (mark == SIZE_MAX) {
      return r;
    }
    b = gltang_vm_temp_at(exec, mark);
  }
  GLTANG_LibraryMember * member = gcu_allocator_calloc(exec->allocator, 1, sizeof(GLTANG_LibraryMember));
  GLTANG_Continuation * copy = NULL;
  if (member && table) {
    copy = gcu_allocator_calloc(exec->allocator, 1, gltang_continuations_bytes(table, table_count));
    if (copy) {
      gltang_continuations_copy(copy, table, table_count);
    }
  }
  if (!member || (table && !copy) || !keep_member(exec, member)) {
    gcu_allocator_free(exec->allocator, copy);
    gcu_allocator_free(exec->allocator, member);
    gltang_vm_temp_release(exec, mark);
    call->scope_oom = true;
    return GLTANG_ERR_LIMIT;
  }
  member->kind = GLTANG_MEMBER_NATIVE;
  member->native = function;
  member->user = user;
  if (copy) {
    member->continuations = copy;
    member->continuation_count = table_count;
    member->native_flags |= GLTANG_NATIVE_FLAG_RESUMABLE;
  }
  // The bound value waits on the temporaries across the allocation, which the
  // constructor of the native object takes care of itself.
  GLTANG_Value native = gltang_vm_make_native_value(exec, member, b);
  gltang_vm_temp_release(exec, mark);
  return made(call, native, out);
}

GLTANG_Result gltang_handle_make_native(GLTANG_NativeCall * call, GLTANG_NativeFn function, void * user, GLTANG_Handle bound, GLTANG_Handle * out) {
  return make_native(call, function, user, NULL, 0, bound, out);
}

GLTANG_Result gltang_handle_make_resumable_native(GLTANG_NativeCall * call, GLTANG_NativeFn function, void * user, const GLTANG_Continuation * continuations, size_t continuation_count, GLTANG_Handle bound, GLTANG_Handle * out) {
  return continuations ? make_native(call, function, user, continuations, continuation_count, bound, out) : GLTANG_ERR_INVALID;
}

// ---------------------------------------------------------------------------
// Custom values
// ---------------------------------------------------------------------------

GLTANG_Result gltang_handle_make_custom(GLTANG_NativeCall * call, const GLTANG_Type * type, GLTANG_Handle * out) {
  if (!call || !type || !out) {
    return GLTANG_ERR_INVALID;
  }
  // Only a type of a registry this execution attached: its registry is then
  // retained for as long as an instance can exist (AD-22).
  if (!gltang_vm_type_attached(call->exec, type)) {
    return GLTANG_ERR_INVALID;
  }
  return made(call, gltang_vm_make_custom(call->exec, type), out);
}

/** The custom value a handle names, or NULL. */
static GLTANG_CustomObject * custom_of(const GLTANG_NativeCall * call, GLTANG_Handle handle) {
  bool ok;
  GLTANG_Value v = gltang_vm_handle_value(call, handle, &ok);
  return ok && gltang_v_is_custom(v) ? gltang_vm_custom(v) : NULL;
}

const GLTANG_Type * gltang_handle_custom_type(const GLTANG_NativeCall * call, GLTANG_Handle handle) {
  const GLTANG_CustomObject * custom = custom_of(call, handle);
  return custom ? custom->type : NULL;
}

/** The cell of weak slot `index`, or NULL while it was never stored into. */
static GLTANG_WeakCell * weak_cell(const GLTANG_CustomObject * custom, size_t index) {
  GLTANG_Value cell = custom->slots[index];
  return cell ? (GLTANG_WeakCell *)gltang_object(cell) : NULL;
}

GLTANG_Result gltang_handle_custom_slot_get(GLTANG_NativeCall * call, GLTANG_Handle handle, size_t index, GLTANG_Handle * out) {
  const GLTANG_CustomObject * custom = custom_of(call, handle);
  if (!custom || !out || index >= custom->slot_count) {
    return GLTANG_ERR_INVALID;
  }
  GLTANG_Value v = custom->slots[index];
  if (gltang_type_weak_slot(custom->type, index)) {
    // A weak slot holds its cell: the value is the cell's target, null when it was never set or was cleared.
    const GLTANG_WeakCell * cell = weak_cell(custom, index);
    v = cell ? cell->target : GLTANG_V_NULL;
  }
  GLTANG_Handle h;
  GLTANG_Result r = push_handle(call, v, &h);
  if (r == GLTANG_OK) {
    *out = h;
  }
  return r;
}

/**
 * Whether a weak slot may hold `v`: a value that is never copied or boxed when it is stored, so that the slot's
 * target is the very value the host stored and something else can hold it (type.h, "The collector model").
 */
static bool weak_storable(GLTANG_Value v) {
  if (!gltang_v_is_object(v)) {
    // Null, a boolean or a function; an integer is a number, refused whether it is inline or boxed.
    return !gltang_v_is_small_int(v);
  }
  switch ((GLTANG_ObjectKind)gltang_object_kind(v)) {
    case GLTANG_OBJ_STRING:
    case GLTANG_OBJ_LIBRARY:
    case GLTANG_OBJ_NATIVE:
    case GLTANG_OBJ_TEMPLATE:
    case GLTANG_OBJ_RNG:
      return true;
    case GLTANG_OBJ_CUSTOM:
      return (gltang_vm_custom(v)->flags & GLTANG_CUSTOM_FLAG_VALUE) == 0;
    default:
      return false;
  }
}

/** Stores `v` into weak slot `index` of the instance `handle` names: through its cell, made at the first non-null store. */
static GLTANG_Result weak_slot_set(GLTANG_NativeCall * call, GLTANG_Handle handle, size_t index, GLTANG_Value v) {
  GLTANG_Execution * exec = call->exec;
  if (!weak_storable(v)) {
    return GLTANG_ERR_INVALID;
  }
  const uint32_t flags = gltang_v_is_object(v) ? GLTANG_WEAK_FLAG_HAD_TARGET : 0u;
  GLTANG_CustomObject * holder = custom_of(call, handle);
  GLTANG_WeakCell * cell = weak_cell(holder, index);
  if (cell) {
    // Null empties it: "never set" again, not "cleared".
    (void)grheap_store_word(exec->heap, cell, &cell->target, v);
    cell->flags = flags;
    return GLTANG_OK;
  }
  if (v == GLTANG_V_NULL) {
    return GLTANG_OK;   // never set, and still not: no cell is made for it
  }
  // The first store makes the cell, a GC point: the value is held by the cell's maker, and the instance is read again
  // from its handle after it.
  GLTANG_Value made = gltang_vm_weak_cell_make(exec, v, flags);
  if (is_failure(call, made)) {
    return failed_value(call, made);
  }
  holder = custom_of(call, handle);
  (void)grheap_store_word(exec->heap, holder, &holder->slots[index], made);
  return GLTANG_OK;
}

GLTANG_Result gltang_handle_custom_slot_set(GLTANG_NativeCall * call, GLTANG_Handle handle, size_t index, GLTANG_Handle value) {
  const GLTANG_CustomObject * custom = custom_of(call, handle);
  bool ok_v;
  GLTANG_Value v = gltang_vm_handle_value(call, value, &ok_v);
  if (!custom || !ok_v || index >= custom->slot_count) {
    return GLTANG_ERR_INVALID;
  }
  if (gltang_type_weak_slot(custom->type, index)) {
    return weak_slot_set(call, handle, index, v);
  }
  // A container, or an instance of a value type, is copied as every store of
  // one is; the copy is a GC point, so the instance is read again from its
  // handle after it.
  GLTANG_Result r;
  size_t mark = hold_stored_copy(call, v, &r);
  if (mark == SIZE_MAX) {
    return r;
  }
  GLTANG_CustomObject * holder = custom_of(call, handle);
  // A slot is traced, so the store goes through the barrier (AD-11).
  (void)grheap_store_word(call->exec->heap, holder, &holder->slots[index], gltang_vm_temp_at(call->exec, mark));
  gltang_vm_temp_release(call->exec, mark);
  return GLTANG_OK;
}

GLTANG_Result gltang_handle_custom_slot_cleared(const GLTANG_NativeCall * call, GLTANG_Handle handle, size_t index, bool * out_cleared) {
  const GLTANG_CustomObject * custom = custom_of(call, handle);
  if (!custom || !out_cleared || index >= custom->slot_count) {
    return GLTANG_ERR_INVALID;
  }
  bool cleared = false;
  if (gltang_type_weak_slot(custom->type, index)) {
    // Cleared only if it had a target and lost it: never set, emptied with null, or holding an immediate is not.
    const GLTANG_WeakCell * cell = weak_cell(custom, index);
    cleared = cell && (cell->flags & GLTANG_WEAK_FLAG_HAD_TARGET) && cell->target == GLTANG_V_NULL;
  }
  *out_cleared = cleared;
  return GLTANG_OK;
}

/** Whether `[offset, offset + length)` is inside an instance's raw bytes. */
static bool byte_range(const GLTANG_CustomObject * custom, size_t offset, size_t length) {
  size_t size = custom->type->descriptor.byte_count;
  return offset <= size && length <= size - offset;
}

GLTANG_Result gltang_handle_custom_read_bytes(const GLTANG_NativeCall * call, GLTANG_Handle handle, size_t offset, void * buffer, size_t length) {
  GLTANG_CustomObject * custom = custom_of(call, handle);
  if (!custom || (!buffer && length) || !byte_range(custom, offset, length)) {
    return GLTANG_ERR_INVALID;
  }
  if (length) {
    memcpy(buffer, gltang_custom_bytes(custom) + offset, length);
  }
  return GLTANG_OK;
}

GLTANG_Result gltang_handle_custom_write_bytes(GLTANG_NativeCall * call, GLTANG_Handle handle, size_t offset, const void * bytes, size_t length) {
  GLTANG_CustomObject * custom = custom_of(call, handle);
  if (!custom || (!bytes && length) || !byte_range(custom, offset, length)) {
    return GLTANG_ERR_INVALID;
  }
  // Raw bytes are never traced, so no barrier: they are plain data.
  if (length) {
    memcpy(gltang_custom_bytes(custom) + offset, bytes, length);
  }
  return GLTANG_OK;
}

/** Whether `object` is one of the operands of the callback: the bracket's conservative segment pins those. */
static bool is_operand(const GLTANG_NativeCall * call, const void * object) {
  for (size_t i = 0; i < call->argc; ++i) {
    if (call->args[i] == gltang_value_of(object)) {
      return true;
    }
  }
  return false;
}

GLTANG_Result gltang_handle_custom_bytes(GLTANG_NativeCall * call, GLTANG_Handle handle, void ** out_bytes, size_t * out_size) {
  GLTANG_CustomObject * custom = custom_of(call, handle);
  if (!custom || !out_bytes || !out_size) {
    return GLTANG_ERR_INVALID;
  }
  const size_t size = custom->type->descriptor.byte_count;
  if (size && !is_operand(call, custom)) {
    // An instance the callback reached on its own (a slot, a container, one it made) is pinned for the rest of the
    // callback, once however many times it is asked for, and let go when the callback's scope closes. An operand is
    // pinned already, by the bracket's segment, and costs nothing here.
    GLTANG_Execution * exec = call->exec;
    GLTANG_HandleState * hs = exec->handles;
    bool pinned = false;
    for (size_t i = hs->pin_count; i > 0 && hs->pins[i - 1u].scope == call->scope && !pinned; --i) {
      pinned = hs->pins[i - 1u].object == (void *)custom;
    }
    if (!pinned) {
      if (hs->pin_count == hs->pin_capacity) {
        size_t grown = hs->pin_capacity ? hs->pin_capacity * 2u : 8u;
        GLTANG_Pin * bigger = gcu_allocator_realloc(exec->allocator, hs->pins, grown * sizeof(*bigger));
        if (!bigger) {
          return GLTANG_ERR_LIMIT;
        }
        hs->pins = bigger;
        hs->pin_capacity = grown;
      }
      if (grheap_pin(exec->heap, custom) != GRHEAP_OK) {
        return GLTANG_ERR_LIMIT;   // the object's pin count is full, or the pin table's memory was refused
      }
      hs->pins[hs->pin_count].object = custom;
      hs->pins[hs->pin_count].scope = call->scope;
      ++hs->pin_count;
    }
  }
  *out_bytes = gltang_custom_bytes(custom);
  *out_size = size;
  return GLTANG_OK;
}

/** The heap's answer as the handle API's. */
static GLTANG_Result from_heap(GRHEAP_Result r) {
  switch (r) {
    case GRHEAP_OK: return GLTANG_OK;
    case GRHEAP_ERR_LIMIT: return GLTANG_ERR_LIMIT;
    case GRHEAP_ERR_OOM: return GLTANG_ERR_OOM;
    default: return GLTANG_ERR_INVALID;
  }
}

GLTANG_Result gltang_handle_custom_id(GLTANG_NativeCall * call, GLTANG_Handle handle, uint64_t * out_id) {
  GLTANG_CustomObject * custom = custom_of(call, handle);
  if (!custom || !out_id) {
    return GLTANG_ERR_INVALID;
  }
  // The heap's stable ID (AD-12): never the address, which a collector may change.
  return from_heap(grheap_id_of(call->exec->heap, custom, out_id));
}

GLTANG_Result gltang_handle_custom_identity_hash(GLTANG_NativeCall * call, GLTANG_Handle handle, uint64_t * out_hash) {
  GLTANG_CustomObject * custom = custom_of(call, handle);
  if (!custom || !out_hash) {
    return GLTANG_ERR_INVALID;
  }
  return from_heap(grheap_identity_hash(call->exec->heap, custom, out_hash));
}

GLTANG_Result gltang_handle_custom_from_id(GLTANG_NativeCall * call, uint64_t id, GLTANG_Handle * out) {
  if (!call || !out) {
    return GLTANG_ERR_INVALID;
  }
  void * object = NULL;
  // An ID never issued, or whose object is dead (the heap forgets it when it frees the object), is refused; so is an
  // ID of an object that is not an instance (the heap issues IDs to whoever asks).
  if (grheap_object_of_id(call->exec->heap, id, &object) != GRHEAP_OK || gltang_object_kind(gltang_value_of(object)) != GLTANG_OBJ_CUSTOM) {
    return GLTANG_ERR_INVALID;
  }
  GLTANG_Handle h;
  GLTANG_Result r = push_handle(call, gltang_value_of(object), &h);
  if (r == GLTANG_OK) {
    *out = h;
  }
  return r;
}

GLTANG_Result gltang_handle_custom_set_error(GLTANG_NativeCall * call, GLTANG_Handle handle, bool is_error) {
  GLTANG_CustomObject * custom = custom_of(call, handle);
  if (!custom) {
    return GLTANG_ERR_INVALID;
  }
  // A flag in the header, never traced: no barrier.
  if (is_error) {
    custom->flags = (uint16_t)(custom->flags | GLTANG_CUSTOM_FLAG_ERROR);
  }
  else {
    custom->flags = (uint16_t)(custom->flags & ~GLTANG_CUSTOM_FLAG_ERROR);
  }
  return GLTANG_OK;
}

bool gltang_handle_custom_is_error(const GLTANG_NativeCall * call, GLTANG_Handle handle) {
  const GLTANG_CustomObject * custom = custom_of(call, handle);
  return custom && (custom->flags & GLTANG_CUSTOM_FLAG_ERROR) != 0;
}

/* For the tests only; declared in vm/test_hooks.h. */
void * gltang_vm_test_handle_object(const GLTANG_NativeCall * call, GLTANG_Handle handle) {
  bool ok;
  GLTANG_Value v = gltang_vm_handle_value(call, handle, &ok);
  return ok && gltang_v_is_object(v) ? gltang_object(v) : NULL;
}

/* For the tests only; declared in vm/test_hooks.h. */
void * gltang_vm_test_weak_cell(const GLTANG_NativeCall * call, GLTANG_Handle handle, size_t index) {
  const GLTANG_CustomObject * custom = custom_of(call, handle);
  if (!custom || index >= custom->slot_count || !gltang_type_weak_slot(custom->type, index)) {
    return NULL;
  }
  return weak_cell(custom, index);
}

// ---------------------------------------------------------------------------
// The runtime poll
// ---------------------------------------------------------------------------

GLTANG_Result gltang_call_poll(GLTANG_NativeCall * call, uint64_t work) {
  if (!call) {
    return GLTANG_ERR_INVALID;
  }
  if (call->scope_unwind) {
    return GLTANG_ERR_LIMIT;
  }
  // Continue or unwind only (AD-21): the callback's C frame is live here.
  if (GLTANG_NATIVE_POLL(call->exec, HOST_CALLBACK, work ? work : 1u) != GLTANG_ST_OK) {
    call->scope_unwind = true;
    return GLTANG_ERR_LIMIT;
  }
  return GLTANG_OK;
}

// ---------------------------------------------------------------------------
// Guest calls (AD-23)
// ---------------------------------------------------------------------------

/** Whether `CALL` accepts the value as a callee: a function, a native, a template or an instance (whose type may have no `call`, which is an error value). */
static bool callable_value(GLTANG_Value v) {
  return gltang_v_is_function(v) || gltang_v_is_kind(v, GLTANG_OBJ_NATIVE) || gltang_v_is_kind(v, GLTANG_OBJ_TEMPLATE) || gltang_v_is_custom(v);
}

GLTANG_Result gltang_call_guest(GLTANG_NativeCall * call, GLTANG_Handle callee, const GLTANG_Handle * args, size_t argc, uint32_t continuation, GLTANG_Handle state) {
  if (!call) {
    return GLTANG_ERR_INVALID;
  }
  GLTANG_HandleState * hs = call->exec->handles;
  GLTANG_GuestRequest request;
  memset(&request, 0, sizeof(request));
  // May this callback ask, and of how many entries? A resumable native (`member`), or an operation of a type that
  // lists it in `resumable_ops`; anything else is opaque.
  size_t entries = 0;
  if (call->owner_kind == 2u) {
    entries = ((const GLTANG_LibraryMember *)call->owner)->continuation_count;
  }
  else if (call->owner && ((((const GLTANG_Type *)call->owner)->resumable >> call->op) & 1u)) {
    entries = ((const GLTANG_Type *)call->owner)->continuation_count;
  }
  bool ok = hs && entries != 0 && !hs->request.made && continuation < entries && argc <= GLTANG_GUEST_CALL_ARGS_MAX && (argc == 0 || args);
  if (ok) {
    request.callee = gltang_vm_handle_value(call, callee, &ok);
    ok = ok && callable_value(request.callee);
  }
  for (size_t i = 0; ok && i < argc; ++i) {
    request.args[i] = gltang_vm_handle_value(call, args[i], &ok);
  }
  if (ok) {
    // A null handle (all zero) names no state; any other must be valid in this call.
    request.state = GLTANG_V_NULL;
    if (state.scope || state.index) {
      request.state = gltang_vm_handle_value(call, state, &ok);
    }
  }
  if (!ok) {
    // The refusal fails the call, and stays: an answer or a status the callback gives after it does not clear it
    // (gltang_vm_call_settle, the brackets).
    gltang_call_return_error(call, GLTANG_ERROR_HOST_FAILED);
    call->guest_refused = true;
    call->requested = true;
    return GLTANG_ERR_INVALID;
  }
  request.made = true;
  request.continuation = continuation;
  request.argc = (uint32_t)argc;
  hs->request = request;
  call->requested = true;
  return GLTANG_OK;
}

uint32_t gltang_call_resume_step(const GLTANG_NativeCall * call) {
  return call ? call->resume_step : 0;
}

// ---------------------------------------------------------------------------
// The answer
// ---------------------------------------------------------------------------

void gltang_call_return_handle(GLTANG_NativeCall * call, GLTANG_Handle handle) {
  if (!call) {
    return;
  }
  gltang_vm_call_forget_answer(call);
  call->set = GLTANG_CALL_HANDLE;
  call->answer_handle = handle;
}

// ---------------------------------------------------------------------------
// Persistent handles
// ---------------------------------------------------------------------------

static bool persistent_room(GLTANG_Execution * exec, GLTANG_HandleState * hs) {
  if (hs->persistent_used < hs->persistent_capacity) {
    return true;
  }
  // The limit is checked by the caller, once, and is not also the size of the table.
  size_t capacity = hs->persistent_capacity ? hs->persistent_capacity * 2u : 16u;
  GLTANG_Value * values = gcu_allocator_realloc(exec->allocator, hs->persistent, capacity * sizeof(GLTANG_Value));
  if (!values) {
    return false;
  }
  hs->persistent = values;
  uint32_t * generations = gcu_allocator_realloc(exec->allocator, hs->persistent_generation, capacity * sizeof(uint32_t));
  if (!generations) {
    return false;
  }
  hs->persistent_generation = generations;
  uint32_t * next = gcu_allocator_realloc(exec->allocator, hs->persistent_next, capacity * sizeof(uint32_t));
  if (!next) {
    return false;
  }
  hs->persistent_next = next;
  for (size_t i = hs->persistent_capacity; i < capacity; ++i) {
    hs->persistent[i] = 0;
    hs->persistent_generation[i] = 0;
    hs->persistent_next[i] = 0;
  }
  hs->persistent_capacity = capacity;
  return true;
}

/** A persistent slot for `v`: the one promotion, from a callback's handle or from the cross-heap table. */
static GLTANG_Result persistent_take(GLTANG_Execution * exec, GLTANG_Value v, GLTANG_Persistent * out) {
  GLTANG_HandleState * hs = state_of(exec);
  if (!hs) {
    return GLTANG_ERR_LIMIT;
  }
  if (hs->persistent_live >= hs->persistent_limit) {
    return GLTANG_ERR_LIMIT;
  }
  uint32_t slot;
  if (hs->persistent_free) {
    slot = hs->persistent_free - 1u;
    hs->persistent_free = hs->persistent_next[slot];
  }
  else {
    if (!persistent_room(exec, hs)) {
      return GLTANG_ERR_LIMIT;
    }
    slot = (uint32_t)hs->persistent_used++;
  }
  hs->persistent[slot] = v;
  ++hs->persistent_generation[slot];   // odd: in use
  ++hs->persistent_live;
  out->index = slot;
  out->generation = hs->persistent_generation[slot];
  return GLTANG_OK;
}

GLTANG_Result gltang_handle_promote(GLTANG_NativeCall * call, GLTANG_Handle handle, GLTANG_Persistent * out) {
  bool ok;
  GLTANG_Value v = gltang_vm_handle_value(call, handle, &ok);
  if (!ok || !out) {
    return GLTANG_ERR_INVALID;
  }
  return persistent_take(call->exec, v, out);
}

static bool persistent_ok(const GLTANG_Execution * exec, GLTANG_Persistent p) {
  const GLTANG_HandleState * hs = exec->handles;
  return hs && p.index < hs->persistent_used && (p.generation & 1u) && hs->persistent_generation[p.index] == p.generation;
}

GLTANG_Result gltang_persistent_get(GLTANG_NativeCall * call, GLTANG_Persistent persistent, GLTANG_Handle * out) {
  if (!call || !out || !persistent_ok(call->exec, persistent)) {
    return GLTANG_ERR_INVALID;
  }
  GLTANG_Handle h;
  GLTANG_Result r = push_handle(call, call->exec->handles->persistent[persistent.index], &h);
  if (r == GLTANG_OK) {
    *out = h;
  }
  return r;
}

/** Frees a persistent slot that persistent_ok accepted. */
static void persistent_drop(GLTANG_Execution * exec, GLTANG_Persistent persistent) {
  GLTANG_HandleState * hs = exec->handles;
  hs->persistent[persistent.index] = 0;
  ++hs->persistent_generation[persistent.index];   // even: free
  hs->persistent_next[persistent.index] = hs->persistent_free;
  hs->persistent_free = persistent.index + 1u;
  --hs->persistent_live;
}

GLTANG_Result gltang_persistent_release(GLTANG_NativeCall * call, GLTANG_Persistent persistent) {
  if (!call || !persistent_ok(call->exec, persistent)) {
    return GLTANG_ERR_INVALID;
  }
  persistent_drop(call->exec, persistent);
  return GLTANG_OK;
}

GLTANG_Result gltang_execution_persistent_release(GLTANG_Execution * execution, GLTANG_Persistent persistent) {
  // A destroyed execution's handle state is gone (gltang_vm_handles_destroy), and every persistent with it.
  if (!execution || execution->destroyed || !persistent_ok(execution, persistent)) {
    return GLTANG_ERR_INVALID;
  }
  persistent_drop(execution, persistent);
  return GLTANG_OK;
}

// ---------------------------------------------------------------------------
// The cross-heap handle table (runtime-core b/handles.h)
// ---------------------------------------------------------------------------

static GRCORE_HandleTable * handle_table(const GLTANG_Execution * exec) {
  return grcore_group_handles(grcore_context_group(exec->context));
}

static GLTANG_Result from_grcore(GRCORE_Result r) {
  switch (r) {
    case GRCORE_OK: return GLTANG_OK;
    case GRCORE_ERR_LIMIT: return GLTANG_ERR_LIMIT;
    case GRCORE_ERR_OOM: return GLTANG_ERR_OOM;
    default: return GLTANG_ERR_INVALID;
  }
}

/**
 * Pins a value word of this execution's heap for `holder`. The word is Tang's own, pinned with Tang's codec (as the
 * execution's root source and every Tang heap type name it), so it is read this way whatever the heap's own codec
 * is; the table's root source keeps it up to date as the heap moves it.
 */
static GLTANG_Result pin_value(GLTANG_Execution * exec, GLTANG_Value v, GRCORE_HandleHolder holder, GRCORE_HandleToken * out) {
  GRCORE_HandleToken token = GRCORE_HANDLE_TOKEN_INIT;
  const GLTANG_Result r = from_grcore(grcore_handles_pin_codec(handle_table(exec), exec->context, holder, (uint64_t)v, &gltang_codec, &token));
  if (r == GLTANG_OK) {
    *out = token;
  }
  return r;
}

/** The value word of a token this execution's context owns; false for any token it cannot resolve. */
static bool resolve_value(GLTANG_Execution * exec, GRCORE_HandleToken token, GLTANG_Value * out) {
  uint64_t word = 0;
  if (grcore_handles_resolve(handle_table(exec), token, exec->context, &word) != GRCORE_HANDLE_LIVE) {
    return false;
  }
  *out = (GLTANG_Value)word;
  return true;
}

GLTANG_Result gltang_call_pin(GLTANG_NativeCall * call, GLTANG_Handle handle, GRCORE_HandleHolder holder, GRCORE_HandleToken * out) {
  bool ok = false;
  const GLTANG_Value v = call ? gltang_vm_handle_value(call, handle, &ok) : 0;
  if (!call || !ok || !out) {
    return GLTANG_ERR_INVALID;
  }
  return pin_value(call->exec, v, holder, out);
}

GLTANG_Result gltang_call_resolve(GLTANG_NativeCall * call, GRCORE_HandleToken token, GLTANG_Handle * out) {
  GLTANG_Value v = 0;
  if (!call || !out || !resolve_value(call->exec, token, &v)) {
    return GLTANG_ERR_INVALID;
  }
  GLTANG_Handle h;
  const GLTANG_Result r = push_handle(call, v, &h);
  if (r == GLTANG_OK) {
    *out = h;
  }
  return r;
}

GLTANG_Result gltang_execution_pin_persistent(GLTANG_Execution * execution, GLTANG_Persistent persistent, GRCORE_HandleHolder holder,
                                              GRCORE_HandleToken * out) {
  if (!execution || execution->destroyed || !out || !persistent_ok(execution, persistent)) {
    return GLTANG_ERR_INVALID;
  }
  return pin_value(execution, execution->handles->persistent[persistent.index], holder, out);
}

GLTANG_Result gltang_execution_resolve_persistent(GLTANG_Execution * execution, GRCORE_HandleToken token, GLTANG_Persistent * out) {
  GLTANG_Value v = 0;
  if (!execution || execution->destroyed || !out || !resolve_value(execution, token, &v)) {
    return GLTANG_ERR_INVALID;
  }
  return persistent_take(execution, v, out);
}

void gltang_vm_handles_enumerate(GLTANG_Execution * exec, const GRCORE_RootVisitor * visitor) {
  GLTANG_HandleState * hs = exec->handles;
  if (!hs) {
    return;
  }
  for (size_t i = 0; i < hs->persistent_used; ++i) {
    visitor->slot(visitor->user, &hs->persistent[i]);
  }
  if (hs->request.made) {
    // A request, from gltang_call_guest to the callback's return. A callback should do nothing in between, but one
    // that allocates (or pops the handle frame the values were in) must not see the call it asked for collected or
    // moved: the request holds them, and the collector keeps it up to date.
    GLTANG_GuestRequest * request = &hs->request;
    visitor->slot(visitor->user, &request->state);
    visitor->slot(visitor->user, &request->callee);
    for (uint32_t i = 0; i < request->argc; ++i) {
      visitor->slot(visitor->user, &request->args[i]);
    }
  }
}

void gltang_vm_handles_destroy(GLTANG_Execution * exec) {
  GLTANG_HandleState * hs = exec->handles;
  if (!hs) {
    return;   // most executions never used a handle: nothing was made
  }
  gcu_allocator_free(exec->allocator, hs->frames);
  gcu_allocator_free(exec->allocator, hs->persistent);
  gcu_allocator_free(exec->allocator, hs->persistent_generation);
  gcu_allocator_free(exec->allocator, hs->persistent_next);
  for (size_t i = 0; i < hs->held_library_count; ++i) {
    gltang_library_release(hs->held_libraries[i]);
  }
  gcu_allocator_free(exec->allocator, hs->held_libraries);
  for (size_t i = 0; i < hs->owned_member_count; ++i) {
    gcu_allocator_free(exec->allocator, hs->owned_members[i]->continuations);
    gcu_allocator_free(exec->allocator, hs->owned_members[i]);
  }
  gcu_allocator_free(exec->allocator, hs->owned_members);
  gcu_allocator_free(exec->allocator, hs->pins);   // every pin was let go when its scope closed
  // Last: an instance's type lives in its registry, and the heap's objects are
  // unreachable by now. This runs from the execution's key destructor, before
  // the heap is destroyed (the context destroys its keys in reverse order of
  // registration), so the destroy hooks of the instances still in the heap run
  // after these references are gone: an instance of a type with a finalizer
  // holds a reference of its own (custom.c, gltang_vm_make_custom), which is
  // what keeps its registry for the hook.
  for (size_t i = 0; i < hs->registry_count; ++i) {
    gltang_type_registry_release(hs->registries[i]);
  }
  gcu_allocator_free(exec->allocator, hs->registries);
  gcu_allocator_free(exec->allocator, hs);
  exec->handles = NULL;
}

GLTANG_Result gltang_execution_set_handle_limits(GLTANG_Execution * execution, size_t scope_handles, size_t persistent_handles) {
  if (!execution || execution->in_host || execution->destroyed) {
    return GLTANG_ERR_INVALID;
  }
  if (scope_handles > SCOPE_LIMIT_MAX || persistent_handles > PERSISTENT_LIMIT_MAX) {
    return GLTANG_ERR_LIMIT;
  }
  GLTANG_HandleState * hs = state_of(execution);
  if (!hs) {
    return GLTANG_ERR_OOM;
  }
  hs->scope_limit = scope_handles ? scope_handles : GLTANG_SCOPE_LIMIT_DEFAULT;
  hs->persistent_limit = persistent_handles ? persistent_handles : GLTANG_PERSISTENT_LIMIT_DEFAULT;
  return GLTANG_OK;
}
