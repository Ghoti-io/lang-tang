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
 * The natives compiled code calls with runtime-jit's `CALL_NATIVE` (AD-28,
 * AD-17): thin C functions over the engine's own operations, so that the
 * interpreter and compiled code do the same work through the same code.
 *
 * - A call of a library native, with 0 to 15 arguments. The callee value is the
 *   first parameter and the arguments follow. The thunk charges the `CALL`'s fuel
 *   (the site's checks have passed: an exit before the call has charged
 *   nothing, and the interpreter then charges it when it makes the call) and
 *   enters `gltang_vm_call_native`, the one place a native is entered.
 * - The load of a `use` path and the `.name` of a library: the interpreter's
 *   `gltang_vm_resolve` and `gltang_vm_op_attr`, called as the interpreter calls
 *   them, so the value is the one it makes, whatever the library holds now.
 * - `PRINT` and `PRINT_CONST`: the interpreter's `gltang_vm_op_print` and
 *   `gltang_vm_print_constant`, so there is one implementation of printing beyond the
 *   common case of a short text or string, which compiled code does first by its fast path
 *   (story 4d, helpers.c); these thunks are its slow path.
 * - The value operations: a string `CONST` (`gltang_vm_constant`), `+` past the
 *   small-integer path (`gltang_vm_op_binary`), `INDEX`, `SLICE` and the `ATTR` of a value
 *   that is not a library (`gltang_vm_op_index`, `gltang_vm_op_slice`,
 *   `gltang_vm_op_attr`), so each is the interpreter's one implementation (a map's `ATTR`
 *   is first tried by its fast path, story 4d, and this thunk is its slow path).
 * - The operations of a raw float (story 4g): its print, its `+` with a string and its cast to
 *   string, given the float's bits (`gltang_vm_print_float`, `gltang_vm_concat_float`,
 *   `gltang_vm_float_to_string`), the interpreter's functions of a float object of that value.
 * - The value-building operations of story 4: a `CAST` (`gltang_vm_op_cast`), the
 *   allocation of an `ARRAY` or a `MAP` literal (`gltang_vm_array_new`,
 *   `gltang_vm_map_new`; its elements are stored after it, by the no-GC fill helpers of
 *   helpers.c) and the copy of a container that `ADOPT` stores (`gltang_vm_op_adopt`).
 *
 * Each returns the value and a status: zero, or `GRJIT_NATIVE_UNWIND` for the
 * `GLTANG_V_UNWIND` an operation returns when a runtime poll ordered the run to
 * stop, or what a test native asked of compiled code (`GRJIT_NATIVE_DEOPT`). A
 * non-zero status leaves compiled code through the chain deopt with the state
 * after the call. Every one of them is a GC point.
 */

#include <ghoti.io/lang-tang/macros.h>

#include "jit_internal.h"

#include <assert.h>
#include <string.h>

_Static_assert(GRJIT_NATIVE_OK == GLTANG_NATIVE_STATUS_OK, "the engine's statuses are runtime-jit's");
_Static_assert(GRJIT_NATIVE_DEOPT == GLTANG_NATIVE_STATUS_DEOPT, "the engine's statuses are runtime-jit's");
_Static_assert(GRJIT_NATIVE_UNWIND == GLTANG_NATIVE_STATUS_UNWIND, "the engine's statuses are runtime-jit's");
_Static_assert(GLTANG_JIT_MAX_CALL_ARGS + 1u <= 16u, "a native call's callee and arguments must fit runtime-jit's native limit");

// ---------------------------------------------------------------------------
// The inline cache (story 10)
// ---------------------------------------------------------------------------
//
// An operation on a host-defined value from compiled code reaches its type's dispatch through the
// generic operation's routing (gltang_vm_op_binary and the others), which tests the operands' kinds
// first. For each operation below, that routing sends every instance to one dispatch function,
// whatever the operand's flags and whatever the other operands are (read from ops.c, and stated where
// each is called): a binary operator with a custom operand to gltang_vm_custom_binary, `-x` to
// gltang_vm_custom_neg, an index, store, slice, attribute or cast of an instance to its own. A hit
// calls that function directly, with the site's constants the entry keeps (GLTANG_JitIc); a miss runs
// the generic operation and fills the entry. So the two paths call the same dispatch with the same
// arguments, and every answer, decline, reflection and default is the dispatch's own.
//
// Not cached: the truth of an instance, the call of one and iteration, whose thunks call the type's
// dispatch directly already (there is no routing for a hit to skip); and `print`, whose instance is
// one piece of a render that writes the output (gltang_vm_op_print), not one dispatch.

/** The type of a host-defined value, its identity; NULL for any other value. */
static inline const GLTANG_Type * type_of(GLTANG_Value v) {
  return gltang_v_is_custom(v) ? gltang_custom_type(gltang_vm_custom(v)) : NULL;
}

/**
 * The inline-cache entry of the site compiled code stored before this call (emit_site): the one at the
 * instruction's offset in its function's table, made at the function's first miss. NULL when the cache
 * is off or the table cannot be made: then the generic path runs and nothing is counted.
 */
static GLTANG_JitIc * site_entry(GLTANG_Execution * exec) {
  GLTANG_Jit * jit = exec->jit;
  if (!jit || jit->test_ic_off || !exec->act) {
    return NULL;
  }
  const uint32_t program = exec->act->program_index;
  if (program >= jit->program_capacity) {
    return NULL;
  }
  GLTANG_JitProgram * p = &jit->programs[program];
  if (!p->fns || exec->current_function >= p->count) {
    return NULL;
  }
  GLTANG_JitFn * fn = &p->fns[exec->current_function];
  if (!fn->ic) {
    const uint32_t words = gltang_exec_current_program(exec)->functions[exec->current_function].code_count;
    fn->ic = gcu_allocator_calloc(GLTANG_JIT_ALLOCATOR(exec), words ? words : 1u, sizeof(GLTANG_JitIc));
    if (!fn->ic) {
      return NULL;
    }
    fn->ic_count = words;
  }
  return exec->current_offset < fn->ic_count ? &fn->ic[exec->current_offset] : NULL;
}

/**
 * Whether the site's entry holds `type` for the operation `opcode` (with `type_op`, a cast's target): a
 * hit, counted. Otherwise the entry is filled for it, and the miss counted, and the caller runs the
 * generic operation. False, uncounted, with the cache off. `type` is the instance's, never NULL.
 */
static bool site_hit(GLTANG_Execution * exec, uint8_t opcode, const GLTANG_Type * type, uint8_t type_op) {
  GLTANG_JitIc * e = site_entry(exec);
  if (!e) {
    return false;
  }
  if ((e->flags & GLTANG_JIT_IC_VALID) && e->opcode == opcode && e->left == type && e->right == NULL && e->type_op == type_op) {
    ++exec->jit_stats.ic_hits;
    return true;
  }
  ++exec->jit_stats.ic_misses;
  *e = (GLTANG_JitIc){type, NULL, opcode, type_op, GLTANG_JIT_IC_VALID};
  return false;
}

/**
 * A binary operator with a host-defined operand (gltang_vm_op_binary sends every such pair to
 * gltang_vm_custom_binary: each built-in rule before that test needs both operands of a built-in kind,
 * and `+`'s string rule sends an instance there too). The entry keeps both operands' types and the
 * operator's site constants; a hit runs the dispatch after the point where it reads them.
 */
static GLTANG_Value custom_binary(GLTANG_Execution * exec, GLTANG_Opcode op, GLTANG_Value a, GLTANG_Value b) {
  GLTANG_JitIc * e = site_entry(exec);
  if (!e) {
    return gltang_vm_op_binary(exec, op, a, b);
  }
  const GLTANG_Type * left = type_of(a);
  const GLTANG_Type * right = type_of(b);
  if ((e->flags & GLTANG_JIT_IC_VALID) && e->opcode == (uint8_t)op && e->left == left && e->right == right) {
    ++exec->jit_stats.ic_hits;
    return gltang_vm_custom_binary_resolved(exec, e->type_op, (e->flags & GLTANG_JIT_IC_ASSIGNMENT) != 0, a, b);
  }
  ++exec->jit_stats.ic_misses;
  uint8_t type_op;
  bool is_assignment;
  if (gltang_vm_custom_binary_site(exec, op, &type_op, &is_assignment)) {
    *e = (GLTANG_JitIc){left, right, (uint8_t)op, type_op, (uint8_t)(GLTANG_JIT_IC_VALID | (is_assignment ? GLTANG_JIT_IC_ASSIGNMENT : 0u))};
  }
  return gltang_vm_op_binary(exec, op, a, b);
}

/** The double a raw float's 64 bits are (a native's arguments are integer words on every backend). */
static double float_bits(uint64_t bits) {
  double d;
  memcpy(&d, &bits, sizeof(d));
  return d;
}

/**
 * The leave before the call of a helper that only a host-defined value has an answer from, reached with
 * an operand that is none (GLTANG_JIT_STATUS_OPERAND_GUARD): recorded as an operand guard's exit, before
 * anything is charged or run.
 */
static GRJIT_NativeResult operand_guard(GLTANG_Execution * exec) {
  gltang_jit_note_operand_guard(exec);
  return (GRJIT_NativeResult){0, GLTANG_JIT_STATUS_OPERAND_GUARD, 0};
}

static GRJIT_NativeResult finished(const GLTANG_Execution * exec, GLTANG_Value value, bool from_native) {
  GRJIT_NativeResult result;
  result.value = value;
  result.reserved = 0;
  result.status = value == GLTANG_V_UNWIND ? GRJIT_NATIVE_UNWIND : from_native ? exec->native_status : GRJIT_NATIVE_OK;
  return result;
}

/**
 * The end of an operation run with the interpreter's suspend mode for it (`suspend_mode` 1: a host
 * callback's request for a guest call becomes a continuation record of this instruction), as the
 * interpreter's SUSPEND_END ends it, and its answer. A request leaves compiled code before the call
 * (GLTANG_JIT_STATUS_REQUEST, runtime-jit's GRJIT_NATIVE_BEFORE): the record is pushed, the operands
 * are where the state before the call names them, and the interpreter starts the request and runs the
 * operation again to collect it, as it does for its own instruction. The instruction's fuel, charged
 * by the thunk, is what the interpreter's loop charged at its first run: pending_step takes it back
 * before the run again charges it once more, so both tiers charge it once.
 */
static GRJIT_NativeResult answered(GLTANG_Execution * exec, GLTANG_Value value) {
  exec->suspend_mode = 0;
  if (__builtin_expect(exec->resume_active, 0)) {
    gltang_vm_continuation_unconsumed(exec);
  }
  GRJIT_NativeResult result;
  result.value = value;
  result.reserved = 0;
  if (value != GLTANG_V_UNWIND) {
    result.status = GRJIT_NATIVE_OK;
  }
  else if (exec->request_made) {
    result.status = GLTANG_JIT_STATUS_REQUEST;
  }
  else {
    result.status = GRJIT_NATIVE_UNWIND;
  }
  return result;
}

/**
 * The execution a template-op thunk serves: compiled code passes it as the first argument, a
 * constant of the code (which is the execution's own, never shared), so the thunk does not look it
 * up in the context's keyed slots (gltang_vm_execution_of, about thirty instructions, which every
 * thunk paid: story 4e). The library-call thunks (`call_n`) still look it up: a call of fifteen
 * arguments and its callee already take all sixteen parameters runtime-jit allows a native.
 */
static GLTANG_Execution * execution_from(void * context, uint64_t execution) {
  // Not checked against the context here: the check is the lookup this saves. Compiled code is
  // made for one execution and entered only by it (its JIT state is the execution's), and the
  // tests that run every template op compiled compare each tier's output, fuel and frames.
  (void)context;
  return (GLTANG_Execution *)(uintptr_t)execution;
}

static GRJIT_NativeResult call_n(void * context, uint64_t callee, size_t argc, const uint64_t * args) {
  GLTANG_Execution * exec = gltang_vm_execution_of(context);
  // The CALL's own cost, charged now that the site's checks have passed.
  exec->pending_fuel += gltang_opcode_cost_table[GLTANG_OP_CALL];
  ++exec->jit_stats.native_calls;
  GLTANG_Value value = gltang_vm_call_native(exec, callee, argc, args, true);
  return finished(exec, value, true);
}

#define PARAMS_0
#define PARAMS_1 , uint64_t a0
#define PARAMS_2 PARAMS_1, uint64_t a1
#define PARAMS_3 PARAMS_2, uint64_t a2
#define PARAMS_4 PARAMS_3, uint64_t a3
#define PARAMS_5 PARAMS_4, uint64_t a4
#define PARAMS_6 PARAMS_5, uint64_t a5
#define PARAMS_7 PARAMS_6, uint64_t a6
#define PARAMS_8 PARAMS_7, uint64_t a7
#define PARAMS_9 PARAMS_8, uint64_t a8
#define PARAMS_10 PARAMS_9, uint64_t a9
#define PARAMS_11 PARAMS_10, uint64_t a10
#define PARAMS_12 PARAMS_11, uint64_t a11
#define PARAMS_13 PARAMS_12, uint64_t a12
#define PARAMS_14 PARAMS_13, uint64_t a13
#define PARAMS_15 PARAMS_14, uint64_t a14

#define VALUES_0 0
#define VALUES_1 a0
#define VALUES_2 VALUES_1, a1
#define VALUES_3 VALUES_2, a2
#define VALUES_4 VALUES_3, a3
#define VALUES_5 VALUES_4, a4
#define VALUES_6 VALUES_5, a5
#define VALUES_7 VALUES_6, a6
#define VALUES_8 VALUES_7, a7
#define VALUES_9 VALUES_8, a8
#define VALUES_10 VALUES_9, a9
#define VALUES_11 VALUES_10, a10
#define VALUES_12 VALUES_11, a11
#define VALUES_13 VALUES_12, a12
#define VALUES_14 VALUES_13, a13
#define VALUES_15 VALUES_14, a14

// `fn(context, callee, a0 .. a(N-1))`: the arguments gathered into an array the
// shared wrapper copies before anything can collect.
#define THUNK(N) \
  static GRJIT_NativeResult thunk_##N(void * context, uint64_t callee PARAMS_##N) { \
    const uint64_t args[N ? N : 1] = {VALUES_##N}; \
    return call_n(context, callee, N, args); \
  }

THUNK(0) THUNK(1) THUNK(2) THUNK(3) THUNK(4) THUNK(5) THUNK(6) THUNK(7)
THUNK(8) THUNK(9) THUNK(10) THUNK(11) THUNK(12) THUNK(13) THUNK(14) THUNK(15)

static GRJIT_NativeResult thunk_use(void * context, uint64_t execution, uint64_t block) {
  GLTANG_Execution * exec = execution_from(context, execution);
  exec->pending_fuel += gltang_opcode_cost_table[GLTANG_OP_USE];
  ++exec->jit_stats.member_loads;
  GLTANG_Value value = gltang_vm_resolve(exec, (const GLTANG_StringBlock *)(uintptr_t)block);
  return finished(exec, value, false);
}

/**
 * The interpreter's `ATTR`: the name made from its constant, then the attribute rule. In the
 * interpreter the container stays on the operand stack for the whole operation: here it is
 * held in the execution's `GLTANG_ROOT_HELD` root while the name is made (a GC point, which may
 * move the container: the copy in this frame is then stale, and the one in the root is updated),
 * and read back from it. The read itself is the interpreter's, given the container as the
 * interpreter gives it, and the call's frame state keeps the container alive across it. The root
 * is one the execution already has: the temp stack held it before story 4b, and its first push
 * allocated the temporaries' storage, which the interpreter's `ATTR` never does, so a memory budget
 * that refused the name on one tier made it on the other. The name is cached in the execution's
 * constants, which the collector reads, once it is made. Nothing between the store and the clear
 * runs guest code, so no other `ATTR` uses the root meanwhile.
 */
static GLTANG_Value attribute(GLTANG_Execution * exec, GLTANG_Value container, uint64_t constant, uint8_t mode, bool custom_hit) {
  exec->roots[GLTANG_ROOT_HELD] = container;
  GLTANG_Value name = gltang_vm_constant(exec, (uint32_t)constant);
  container = exec->roots[GLTANG_ROOT_HELD];
  exec->roots[GLTANG_ROOT_HELD] = 0;
  if (name == GLTANG_V_UNWIND) {
    return name;
  }
  // The interpreter's `ATTR` makes the name first and only then sets the suspend mode for the rule.
  exec->suspend_mode = mode;
  // An instance's attribute, with its name as a string value, is its type's (gltang_vm_op_attr's rule
  // sends every instance there): a hit of the inline cache calls it directly.
  return custom_hit ? gltang_vm_custom_attr(exec, container, name) : gltang_vm_op_attr(exec, container, name);
}

static GRJIT_NativeResult thunk_attr(void * context, uint64_t execution, uint64_t container, uint64_t constant) {
  GLTANG_Execution * exec = execution_from(context, execution);
  exec->pending_fuel += gltang_opcode_cost_table[GLTANG_OP_ATTR];
  ++exec->jit_stats.member_loads;
  // The interpreter's ATTR stands at the operation whatever its operand, so a poll inside a
  // library's `.name` (a refused allocation of its name or of the member it makes) reads the
  // `ATTR` on both tiers.
  exec->standing = true;
  GLTANG_Value result = attribute(exec, container, constant, 0, false);
  exec->standing = false;
  return finished(exec, result, false);
}

// The output operations (spec-template-compiled story 1): `PRINT` and `PRINT_CONST`
// call the interpreter's own functions, so output, its rollback, the sink, the pacing
// of a large print and the error a failed print makes are the interpreter's. Neither
// re-enters guest code: the sink runs inside with `in_host` set, as it does for the
// interpreter, and may not re-enter.

/*
 * An operation that may poll partway stands while its function runs, as the interpreter's does:
 * `exec->standing` is set before the call and cleared after it. A poll inside it (its pacing, a
 * refused allocation) first writes the guest frame's poll identity, the compiled caller's frame at
 * the offset compiled code stored before the call (gltang_vm_native_poll), so the identity a poll
 * inside reads is the operation's own. An operation that does not poll writes nothing.
 */

static GRJIT_NativeResult thunk_print(void * context, uint64_t execution, uint64_t value) {
  GLTANG_Execution * exec = execution_from(context, execution);
  exec->pending_fuel += gltang_opcode_cost_table[GLTANG_OP_PRINT];
  ++exec->jit_stats.output_calls;
  exec->standing = true;
  // The operand is in the call's frame state, as it is on the interpreter's operand
  // stack while its PRINT runs: the value is replaced by the result, null or an error.
  // An instance's print is its type's callback, which may ask for a guest call (as the
  // interpreter's `PRINT` of one, the suspend mode is 1 only for it).
  const bool custom = gltang_v_is_custom(value);
  if (custom) {
    ++exec->jit_stats.custom_calls;
    exec->suspend_mode = 1;
  }
  GLTANG_Value result = gltang_vm_op_print(exec, value);
  exec->standing = false;
  return custom ? answered(exec, result) : finished(exec, result, false);
}

static GRJIT_NativeResult thunk_print_const(void * context, uint64_t execution, uint64_t block) {
  GLTANG_Execution * exec = execution_from(context, execution);
  exec->pending_fuel += gltang_opcode_cost_table[GLTANG_OP_PRINT_CONST];
  ++exec->jit_stats.output_calls;
  exec->standing = true;
  // The interpreter's PRINT_CONST keeps nothing of the value but an unwind.
  GLTANG_Value result = gltang_vm_print_constant(exec, (const GLTANG_StringBlock *)(uintptr_t)block);
  exec->standing = false;
  return finished(exec, result, false);
}

// The value operations (spec-template-compiled story 3). Each charges its operation's fuel,
// as the interpreter charges an operation it runs (an exit before the call has charged
// nothing), and calls the interpreter's own function. Each operand is in the call's frame
// state, as it is on the interpreter's operand stack while the operation runs, so the
// collector keeps it; the vm functions hold what they need across their own allocations
// (the temporaries), as they do for the interpreter, and only `ATTR`, which makes its name
// first, holds its container here. An operand may be a host-defined value (spec-tang-host-
// extensibility story 10): each runs with the interpreter's suspend mode for its instruction,
// so the type's callback that asks for a guest call leaves compiled code before the call
// (answered) and the interpreter makes the call and runs the instruction again.

static GRJIT_NativeResult thunk_const(void * context, uint64_t execution, uint64_t index, uint64_t site) {
  GLTANG_Execution * exec = execution_from(context, execution);
  exec->pending_fuel += gltang_opcode_cost_table[GLTANG_OP_CONST];
  ++exec->jit_stats.value_calls;
  // The interpreter's CONST: the execution's cached string, made on first use. Only the
  // making records the position (its SYNC), so a cached constant changes nothing.
  GLTANG_Value v = exec->constants[index];
  if (!v) {
    exec->current_function = (uint32_t)(site >> 32);
    exec->current_offset = (uint32_t)site;
    v = gltang_vm_constant(exec, (uint32_t)index);
  }
  return finished(exec, v, false);
}

/**
 * A binary operator past compiled code's inline path, as the interpreter's: a long concatenation or
 * repetition polls inside (its pacing), and so may a host-defined type's operation, at the operator; a
 * sum of two numbers stands nowhere, as the interpreter's does not (gltang_vm_binary_may_pace, the one
 * predicate). A host-defined operand runs with the suspend mode, as the interpreter's operator does.
 */
static GRJIT_NativeResult binary(GLTANG_Execution * exec, GLTANG_Opcode op, GLTANG_Value a, GLTANG_Value b) {
  if (gltang_vm_binary_may_pace(a, b)) {
    exec->standing = true;
  }
  const bool custom = gltang_v_is_custom(a) || gltang_v_is_custom(b);
  if (custom) {
    ++exec->jit_stats.custom_calls;
    exec->suspend_mode = 1;
  }
  GLTANG_Value result = custom ? custom_binary(exec, op, a, b) : gltang_vm_op_binary(exec, op, a, b);
  exec->standing = false;
  return custom ? answered(exec, result) : finished(exec, result, false);
}

static GRJIT_NativeResult thunk_add(void * context, uint64_t execution, uint64_t a, uint64_t b) {
  GLTANG_Execution * exec = execution_from(context, execution);
  exec->pending_fuel += gltang_opcode_cost_table[GLTANG_OP_ADD];
  ++exec->jit_stats.value_calls;
  // A long concatenation polls inside (its pacing), at the `+`; a sum of two numbers stands
  // nowhere, as the interpreter's does not (gltang_vm_binary_may_pace, the one predicate).
  return binary(exec, GLTANG_OP_ADD, a, b);
}

static GRJIT_NativeResult thunk_index(void * context, uint64_t execution, uint64_t container, uint64_t index) {
  GLTANG_Execution * exec = execution_from(context, execution);
  exec->pending_fuel += gltang_opcode_cost_table[GLTANG_OP_INDEX];
  ++exec->jit_stats.value_calls;
  // A string's grapheme is a substring, paced by its bytes. The interpreter's `INDEX` runs with the
  // suspend mode whatever its operands.
  exec->standing = true;
  // Any index of an instance is its type's (gltang_vm_op_index's custom arm): a hit calls it directly.
  bool hit = false;
  if (gltang_v_is_custom(container)) {
    ++exec->jit_stats.custom_calls;
    hit = site_hit(exec, GLTANG_OP_INDEX, gltang_custom_type(gltang_vm_custom(container)), 0);
  }
  exec->suspend_mode = 1;
  GLTANG_Value result = hit ? gltang_vm_custom_index(exec, container, index) : gltang_vm_op_index(exec, container, index);
  exec->standing = false;
  return answered(exec, result);
}

static GRJIT_NativeResult thunk_slice(void * context, uint64_t execution, uint64_t flags, uint64_t container, uint64_t p0, uint64_t p1, uint64_t p2) {
  GLTANG_Execution * exec = execution_from(context, execution);
  exec->pending_fuel += gltang_opcode_cost_table[GLTANG_OP_SLICE];
  ++exec->jit_stats.value_calls;
  exec->standing = true;
  // The parts present, in the order the operand stack holds them (compiled code passes a
  // zero for each absent one, which the slice never reads); it copies them before it allocates.
  const GLTANG_Value parts[3] = {p0, p1, p2};
  // An instance's slice is its type's, with the parts as given (gltang_vm_op_slice): a hit calls it
  // directly, with the parts read by the same function.
  bool hit = false;
  if (gltang_v_is_custom(container)) {
    ++exec->jit_stats.custom_calls;
    hit = site_hit(exec, GLTANG_OP_SLICE, gltang_custom_type(gltang_vm_custom(container)), 0);
  }
  exec->suspend_mode = 1;
  GLTANG_Value result;
  if (hit) {
    GLTANG_Value values[3];
    gltang_vm_slice_parts((unsigned)flags, parts, values);
    result = gltang_vm_custom_slice(exec, container, values[0], values[1], values[2]);
  }
  else {
    result = gltang_vm_op_slice(exec, container, (unsigned)flags, parts);
  }
  exec->standing = false;
  return answered(exec, result);
}

static GRJIT_NativeResult thunk_value_attr(void * context, uint64_t execution, uint64_t container, uint64_t constant) {
  GLTANG_Execution * exec = execution_from(context, execution);
  exec->pending_fuel += gltang_opcode_cost_table[GLTANG_OP_ATTR];
  ++exec->jit_stats.value_calls;
  // A retag (`.html` and the others) and `.render` poll inside, at the `ATTR`.
  exec->standing = true;
  bool hit = false;
  if (gltang_v_is_custom(container)) {
    ++exec->jit_stats.custom_calls;
    hit = site_hit(exec, GLTANG_OP_ATTR, gltang_custom_type(gltang_vm_custom(container)), 0);
  }
  GLTANG_Value result = attribute(exec, container, constant, 1, hit);
  exec->standing = false;
  return answered(exec, result);
}

// The value-building operations (spec-template-compiled story 4), each its operation's fuel and
// the interpreter's own function, as above.

static GRJIT_NativeResult cast(GLTANG_Execution * exec, uint64_t value, uint64_t type) {
  exec->pending_fuel += gltang_opcode_cost_table[GLTANG_OP_CAST];
  ++exec->jit_stats.value_calls;
  // A cast to string renders its operand, paced by the bytes it renders (gltang_vm_to_string),
  // so it polls inside, at the `CAST`; the other casts neither poll nor stand, on either tier.
  // The cast of a host-defined value runs its type's callback, which may poll too.
  if (type == GLTANG_CAST_TYPE_STRING || gltang_v_is_custom(value)) {
    exec->standing = true;
  }
  const bool custom = gltang_v_is_custom(value);
  // Every instance's cast is gltang_vm_op_custom_cast (gltang_vm_op_cast tests the kind, which is custom
  // whatever the instance's flags): a hit calls it directly. The target is part of the entry.
  bool hit = false;
  if (custom) {
    ++exec->jit_stats.custom_calls;
    exec->suspend_mode = 1;
    hit = site_hit(exec, GLTANG_OP_CAST, gltang_custom_type(gltang_vm_custom(value)), (uint8_t)type);
  }
  GLTANG_Value result = hit ? gltang_vm_op_custom_cast(exec, value, (GLTANG_Cast_Type)type) : gltang_vm_op_cast(exec, value, (GLTANG_Cast_Type)type);
  exec->standing = false;
  return custom ? answered(exec, result) : finished(exec, result, false);
}

static GRJIT_NativeResult thunk_cast(void * context, uint64_t execution, uint64_t value, uint64_t type) {
  return cast(execution_from(context, execution), value, type);
}

/**
 * The answer of an operation whose result compiled code holds raw (a float operation, a cast to
 * float): a float object, which compiled code then reads, continues; any other value (a host type's
 * answer of another kind, or its error) cannot be held there, so it leaves compiled code after the
 * call with the value in the result's slot (GLTANG_JIT_STATUS_NOT_FLOAT), and the interpreter goes on
 * from the next instruction with it.
 */
static GRJIT_NativeResult float_result(GRJIT_NativeResult r) {
  if (r.status == GRJIT_NATIVE_OK && !gltang_v_is_kind(r.value, GLTANG_OBJ_FLOAT)) {
    r.status = GLTANG_JIT_STATUS_NOT_FLOAT;
  }
  return r;
}

/** A cast to float of a host-defined value (story 10): its type's cast, read raw if it is a float. Anything else leaves before the call. */
static GRJIT_NativeResult thunk_cast_float(void * context, uint64_t execution, uint64_t value) {
  GLTANG_Execution * exec = execution_from(context, execution);
  if (!gltang_jit_is_custom(value)) {
    return operand_guard(exec);
  }
  return float_result(cast(exec, value, GLTANG_CAST_TYPE_FLOAT));
}

/**
 * A binary operator other than `+` past its inline path (an operand that is no small integer, or a result
 * outside the inline range): the interpreter's operator, with its stand and its suspend mode, which
 * answers a host-defined operand from its type and any other as the interpreter does.
 */
static GRJIT_NativeResult thunk_binary(void * context, uint64_t execution, uint64_t op, uint64_t a, uint64_t b) {
  GLTANG_Execution * exec = execution_from(context, execution);
  exec->pending_fuel += gltang_opcode_cost_table[op];
  ++exec->jit_stats.value_calls;
  return binary(exec, (GLTANG_Opcode)op, a, b);
}

/**
 * A binary operator one of whose operands compiled code holds raw (a float, as its 64 bits: `raw_left`
 * says which side) and the other a host-defined value (story 10, AD-27). The helper boxes the float,
 * with the other operand held as a temporary across the allocation (a GC point), and both are held
 * while the interpreter's operator runs, as `binary` runs it. A box the memory budget refuses leaves
 * before the call (GLTANG_JIT_STATUS_REFUSED), where the exit boxes the float from its reservation
 * and the interpreter runs the operator, as it did before the helper existed; nothing has been charged
 * then. `raw_result` is set where compiled code holds the operator's value raw (`+ - * /` beside a raw
 * float): see float_result.
 */
static GRJIT_NativeResult thunk_binary_raw(void * context, uint64_t execution, uint64_t op, uint64_t a, uint64_t b, uint64_t raw_left, uint64_t raw_result) {
  GLTANG_Execution * exec = execution_from(context, execution);
  if (!gltang_jit_is_custom(raw_left ? b : a)) {
    // A value word that is no host-defined value: the inline guards' exit (the float is boxed by the rebuild).
    return operand_guard(exec);
  }
  const size_t mark = gltang_vm_temp_mark(exec);
  if (!gltang_vm_temp_push(exec, raw_left ? b : a)) {
    return (GRJIT_NativeResult){0, GLTANG_JIT_STATUS_REFUSED, 0};
  }
  const GLTANG_Value boxed = gltang_vm_make_float(exec, float_bits(raw_left ? a : b));
  if (boxed == GLTANG_V_UNWIND) {
    gltang_vm_temp_release(exec, mark);
    return finished(exec, boxed, false);
  }
  if (!gltang_v_is_kind(boxed, GLTANG_OBJ_FLOAT) || !gltang_vm_temp_push(exec, boxed)) {
    gltang_vm_temp_release(exec, mark);
    return (GRJIT_NativeResult){0, GLTANG_JIT_STATUS_REFUSED, 0};
  }
  exec->pending_fuel += gltang_opcode_cost_table[op];
  ++exec->jit_stats.value_calls;
  ++exec->jit_stats.helper_float_boxes;
  const GLTANG_Value other = gltang_vm_temp_at(exec, mark);
  const GLTANG_Value box = gltang_vm_temp_at(exec, mark + 1u);
  GRJIT_NativeResult r = binary(exec, (GLTANG_Opcode)op, raw_left ? box : other, raw_left ? other : box);
  gltang_vm_temp_release(exec, mark);
  return raw_result ? float_result(r) : r;
}

/** Unary minus of a host-defined value: the interpreter's `NEG`, which stands nowhere and runs with the suspend mode. Anything else leaves before the call. */
static GRJIT_NativeResult thunk_neg(void * context, uint64_t execution, uint64_t value) {
  GLTANG_Execution * exec = execution_from(context, execution);
  if (!gltang_jit_is_custom(value)) {
    return operand_guard(exec);
  }
  exec->pending_fuel += gltang_opcode_cost_table[GLTANG_OP_NEG];
  ++exec->jit_stats.value_calls;
  ++exec->jit_stats.custom_calls;
  exec->suspend_mode = 1;
  // An instance's `-x` is its type's (gltang_vm_op_neg tests for numbers first): a hit calls it directly.
  if (gltang_v_is_custom(value) && site_hit(exec, GLTANG_OP_NEG, gltang_custom_type(gltang_vm_custom(value)), 0)) {
    return answered(exec, gltang_vm_custom_neg(exec, value));
  }
  return answered(exec, gltang_vm_op_neg(exec, value));
}

/**
 * The truth of a host-defined value at a test (the interpreter's CUSTOM_TRUTH: its type's `truthy`,
 * standing at the instruction, with no suspend mode: a request there runs nested on both tiers), and
 * what the instruction then needs, which compiled code acts on:
 *   - `NOT`: the value of `!` (the inverse, or the error the type answered, which is falsy and the value);
 *   - `AND`: GLTANG_V_TRUE when the right side is evaluated (the operand popped), otherwise the value the
 *     left operand's slot then holds (the instance, or the error answered in its place) and the jump;
 *   - `OR`, `JMP_FALSE`, `JMP_TRUE`: GLTANG_V_TRUE or not; an error answered where it is the value of
 *     nothing (the jumps, and `OR` when the right side is the value) is recorded as discarded here, as
 *     the interpreter's CUSTOM_TRUTH_DISCARDED records it.
 */
static GRJIT_NativeResult custom_truth(GLTANG_Execution * exec, uint64_t op, uint64_t value);

static GRJIT_NativeResult thunk_truth(void * context, uint64_t execution, uint64_t op, uint64_t value) {
  GLTANG_Execution * exec = execution_from(context, execution);
  if (!gltang_jit_is_custom(value)) {
    return operand_guard(exec);  // no boolean and no instance: the test's guard exit
  }
  return custom_truth(exec, op, value);
}

/** thunk_truth past its operand's test: `value` is an instance, and `op` the instruction that tests it. */
static GRJIT_NativeResult custom_truth(GLTANG_Execution * exec, uint64_t op, uint64_t value) {
  exec->pending_fuel += gltang_opcode_cost_table[op];
  ++exec->jit_stats.value_calls;
  ++exec->jit_stats.custom_calls;
  exec->standing = true;
  const GLTANG_Value truth = gltang_vm_custom_truth(exec, value);
  exec->standing = false;
  if (truth == GLTANG_V_UNWIND) {
    return finished(exec, truth, false);
  }
  const bool is_error = truth != GLTANG_V_TRUE && truth != GLTANG_V_FALSE;
  GLTANG_Value answer = truth;
  switch ((GLTANG_Opcode)op) {
    case GLTANG_OP_NOT:
      answer = truth == GLTANG_V_TRUE ? GLTANG_V_FALSE : truth == GLTANG_V_FALSE ? GLTANG_V_TRUE : truth;
      break;
    case GLTANG_OP_AND:
      answer = truth == GLTANG_V_TRUE ? GLTANG_V_TRUE : is_error ? truth : value;
      break;
    case GLTANG_OP_OR:
    case GLTANG_OP_JMP_FALSE:
    case GLTANG_OP_JMP_TRUE:
      if (is_error && !(op == GLTANG_OP_OR && truth == GLTANG_V_TRUE)) {
        gltang_vm_error_swallowed(exec, GLTANG_ERROR_HOW_DISCARDED, truth, exec->act);
      }
      answer = truth == GLTANG_V_TRUE ? GLTANG_V_TRUE : GLTANG_V_FALSE;
      break;
    default:
      break;
  }
  return finished(exec, answer, false);
}

/**
 * A comparison and the conditional jump after it (`JMP_FALSE` or `JMP_TRUE`, `jump`), compiled as one past
 * their inline path (build.c, emit_compare_jump): the interpreter's comparison, as thunk_binary runs it
 * (with its stand and suspend mode: a request leaves before the call, at the comparison), then the
 * jump's test of its answer, as the jump's own slow path makes it. A boolean is the answer (the jump's
 * fuel charged); an instance's truth is its type's, standing at the jump (custom_truth, which charges the
 * jump's fuel); anything else (an error the comparison made) is the jump's guard exit, a leave after the
 * call with the comparison's value in its slot (GLTANG_JIT_STATUS_JUMP_GUARD), whose fuel the interpreter
 * charges when it runs the jump. Compiled code jumps on GLTANG_V_TRUE.
 */
static GRJIT_NativeResult thunk_compare_test(void * context, uint64_t execution, uint64_t op, uint64_t jump, uint64_t a, uint64_t b) {
  GLTANG_Execution * exec = execution_from(context, execution);
  exec->pending_fuel += gltang_opcode_cost_table[op];
  ++exec->jit_stats.value_calls;
  GRJIT_NativeResult r = binary(exec, (GLTANG_Opcode)op, a, b);
  if (r.status != GRJIT_NATIVE_OK) {
    return r;
  }
  if (r.value == GLTANG_V_TRUE || r.value == GLTANG_V_FALSE) {
    exec->pending_fuel += gltang_opcode_cost_table[jump];
    return r;
  }
  if (gltang_jit_is_custom(r.value)) {
    // The jump is the next instruction (one word on): its test stands there, as the interpreter's does.
    // The answer is in no frame slot while its type's truth runs (a host callback, which may collect):
    // it is held as a temporary, where the jump compiled on its own has it in the slot it tests.
    // Where it cannot be held, the jump is left to the interpreter, which tests it from its slot: the
    // leave after the call below, with nothing of the jump charged.
    const size_t mark = gltang_vm_temp_mark(exec);
    if (!gltang_vm_temp_push(exec, r.value)) {
      gltang_jit_note_operand_guard(exec);
      r.status = GLTANG_JIT_STATUS_JUMP_GUARD;
      return r;
    }
    ++exec->current_offset;
    r = custom_truth(exec, jump, r.value);
    gltang_vm_temp_release(exec, mark);
    return r;
  }
  gltang_jit_note_operand_guard(exec);
  r.status = GLTANG_JIT_STATUS_JUMP_GUARD;
  return r;
}

/**
 * The container of a literal, made empty with room for `count` elements (or pairs): the
 * interpreter's allocation, a GC point, and the literal's value even when it is the failure the
 * allocation made. The elements are in the call's frame state and in compiled code's registers,
 * which the stack map names, so the collector keeps them and a moving one updates them; compiled
 * code then stores them with the fill helpers, which do not allocate.
 */
/**
 * The status of a literal's allocation. The call's frame state after it names the container,
 * still unfilled, in the literal's slot (build.c, emit_literal): that is safe only because the one
 * status other than OK is an unwind, which pops the frame without reading or rebuilding it. A
 * status that leaves compiled code with the frame kept (a deopt) would rebuild a frame holding a
 * half-made literal, so none may come from here.
 */
static GRJIT_NativeResult literal_made(const GLTANG_Execution * exec, GLTANG_Value container) {
  GRJIT_NativeResult r = finished(exec, container, false);
  assert((r.status == GRJIT_NATIVE_OK || r.status == GRJIT_NATIVE_UNWIND) && "a literal's allocation may only continue or unwind");
  return r;
}

static GRJIT_NativeResult thunk_array(void * context, uint64_t execution, uint64_t count) {
  GLTANG_Execution * exec = execution_from(context, execution);
  exec->pending_fuel += gltang_opcode_cost_table[GLTANG_OP_ARRAY];
  ++exec->jit_stats.value_calls;
  return literal_made(exec, gltang_vm_array_new(exec, (size_t)count));
}

static GRJIT_NativeResult thunk_map(void * context, uint64_t execution, uint64_t count) {
  GLTANG_Execution * exec = execution_from(context, execution);
  exec->pending_fuel += gltang_opcode_cost_table[GLTANG_OP_MAP];
  ++exec->jit_stats.value_calls;
  return literal_made(exec, gltang_vm_map_new(exec, (size_t)count));
}

/**
 * `ADOPT` of a container or of an instance of a value type (compiled code tests that it is one: of anything else
 * `ADOPT` does nothing, and calls nothing): the interpreter's deep copy, which paces, and which for an instance may run
 * its type's `copy` (a callback that cannot ask for a guest call, so nothing here suspends). Given an instance of a
 * reference type, the copy answers it as it is.
 */
static GRJIT_NativeResult thunk_adopt(void * context, uint64_t execution, uint64_t value) {
  GLTANG_Execution * exec = execution_from(context, execution);
  exec->pending_fuel += gltang_opcode_cost_table[GLTANG_OP_ADOPT];
  ++exec->jit_stats.value_calls;
  exec->standing = true;
  GLTANG_Value result = gltang_vm_op_adopt(exec, value);
  exec->standing = false;
  return finished(exec, result, false);
}

// The operations of a raw float (spec-template-compiled story 4g). Compiled code holds a float it
// computed as a raw double and never boxes it (AD-27); these are given its 64 bits (a native's
// arguments are integer words), and each is the interpreter's function of a float object of that
// value, through the same formatting and the same output path or string builder (text.c, ops.c):
// its fuel, its stand, its counters, its value, as the thunks above for a value word. The float is
// in the call's frame state, raw, where the interpreter's frame holds its box, so a poll inside or
// an unwind after sees it there, and a rebuild boxes it from the pool.

static GRJIT_NativeResult thunk_print_float(void * context, uint64_t execution, uint64_t bits) {
  GLTANG_Execution * exec = execution_from(context, execution);
  exec->pending_fuel += gltang_opcode_cost_table[GLTANG_OP_PRINT];
  ++exec->jit_stats.output_calls;
  ++exec->jit_stats.raw_float_texts;
  exec->standing = true;
  GLTANG_Value result = gltang_vm_print_float(exec, float_bits(bits));
  exec->standing = false;
  return finished(exec, result, false);
}

static GRJIT_NativeResult thunk_concat_float(void * context, uint64_t execution, uint64_t s, uint64_t bits, uint64_t float_first) {
  GLTANG_Execution * exec = execution_from(context, execution);
  exec->pending_fuel += gltang_opcode_cost_table[GLTANG_OP_ADD];
  ++exec->jit_stats.value_calls;
  ++exec->jit_stats.raw_float_texts;
  // A string beside: the interpreter's `+` stands (gltang_vm_binary_may_pace), and a long string's
  // copy polls inside, at the `+`.
  exec->standing = true;
  GLTANG_Value result = gltang_vm_concat_float(exec, s, float_bits(bits), float_first != 0);
  exec->standing = false;
  return finished(exec, result, false);
}

static GRJIT_NativeResult thunk_float_string(void * context, uint64_t execution, uint64_t bits) {
  GLTANG_Execution * exec = execution_from(context, execution);
  exec->pending_fuel += gltang_opcode_cost_table[GLTANG_OP_CAST];
  ++exec->jit_stats.value_calls;
  ++exec->jit_stats.raw_float_texts;
  // A cast to string stands, as thunk_cast's does.
  exec->standing = true;
  GLTANG_Value result = gltang_vm_float_to_string(exec, float_bits(bits));
  exec->standing = false;
  return finished(exec, result, false);
}

// The instructions compiled code made no call for before spec-tang-host-extensibility story 10, each
// the interpreter's own function with the interpreter's suspend mode and stand for it: iteration of any
// value (`for (x : instance)` could not avoid an exit otherwise), the index and attribute stores of a
// host-defined container, and the call of an instance or of a resumable native.

/**
 * `ITER_INIT`: the iterator, which compiled code stores in the loop's first hidden local (and its position,
 * gltang_jit_iter_position, in the second), or `false`, when the loop's value is the error the interpreter
 * makes (already made the statement result here, as the interpreter's is): an iterator is an array or an
 * instance, never `false`. A host collection's `iterator_begin` runs as the interpreter's does, standing
 * at the instruction, and a request in it leaves before the call (answered).
 */
static GRJIT_NativeResult thunk_iter_init(void * context, uint64_t execution, uint64_t value) {
  GLTANG_Execution * exec = execution_from(context, execution);
  exec->pending_fuel += gltang_opcode_cost_table[GLTANG_OP_ITER_INIT];
  ++exec->jit_stats.value_calls;
  if (gltang_v_is_kind(value, GLTANG_OBJ_ARRAY)) {
    return finished(exec, value, false);
  }
  if (gltang_v_is_custom(value)) {
    ++exec->jit_stats.custom_calls;
    exec->standing = true;
    exec->suspend_mode = 1;
    GLTANG_Value it = gltang_vm_custom_iterator_begin(exec, value);
    exec->standing = false;
    if (it != GLTANG_V_UNWIND && !gltang_v_is_kind(it, GLTANG_OBJ_ARRAY) && !gltang_v_is_custom(it)) {
      gltang_vm_set_result(exec, it, true);
      it = GLTANG_V_FALSE;
    }
    return answered(exec, it);
  }
  // Only arrays and host collections are iterable; a string says so (interp.c).
  GLTANG_Value e = gltang_vm_make_error(exec, gltang_v_is_kind(value, GLTANG_OBJ_STRING) ? GLTANG_ERROR_NOT_IMPLEMENTED : GLTANG_ERROR_NOT_SUPPORTED);
  if (e != GLTANG_V_UNWIND) {
    gltang_vm_set_result(exec, e, true);
    e = GLTANG_V_FALSE;
  }
  return finished(exec, e, false);
}

/**
 * `ITER_NEXT` of a host type's iterator (compiled code's array path, gltang_jit_iter_next_fast, answered
 * GLTANG_JIT_ITER_SLOW): one step of its `iterator_next`, standing at the instruction. The element, or
 * GLTANG_JIT_ITER_END, or GLTANG_JIT_ITER_ERROR once the error is the statement result, as the interpreter
 * makes it.
 */
static GRJIT_NativeResult thunk_iter_next(void * context, uint64_t execution, uint64_t iterator) {
  GLTANG_Execution * exec = execution_from(context, execution);
  exec->pending_fuel += gltang_opcode_cost_table[GLTANG_OP_ITER_NEXT];
  ++exec->jit_stats.value_calls;
  ++exec->jit_stats.custom_calls;
  exec->standing = true;
  exec->suspend_mode = 1;
  GLTANG_Value item = GLTANG_V_NULL;
  GLTANG_IterStep step = gltang_vm_custom_iterator_next(exec, iterator, &item);
  exec->standing = false;
  switch (step) {
    case GLTANG_ITER_ITEM:
      break;
    case GLTANG_ITER_UNWIND:
      item = GLTANG_V_UNWIND;
      break;
    case GLTANG_ITER_ERROR:
      gltang_vm_set_result(exec, item, true);
      item = GLTANG_JIT_ITER_ERROR;
      break;
    default:
      item = GLTANG_JIT_ITER_END;
      break;
  }
  return answered(exec, item);
}

/** `SET_INDEX` of a host-defined container (any other leaves before the call, the exit it was): the interpreter's store, `adopt` its flag. */
static GRJIT_NativeResult thunk_set_index(void * context, uint64_t execution, uint64_t adopt, uint64_t container, uint64_t index, uint64_t value) {
  GLTANG_Execution * exec = execution_from(context, execution);
  if (!gltang_jit_is_custom(container)) {
    return operand_guard(exec);
  }
  exec->pending_fuel += gltang_opcode_cost_table[GLTANG_OP_SET_INDEX];
  ++exec->jit_stats.value_calls;
  ++exec->jit_stats.custom_calls;
  exec->suspend_mode = 1;
  // An instance's store is its type's, whatever the index and with no adoption (gltang_vm_op_set_index's
  // custom arm): a hit calls it directly.
  if (gltang_v_is_custom(container) && site_hit(exec, GLTANG_OP_SET_INDEX, gltang_custom_type(gltang_vm_custom(container)), 0)) {
    return answered(exec, gltang_vm_custom_set_index(exec, container, index, value));
  }
  return answered(exec, gltang_vm_op_set_index(exec, container, index, value, adopt != 0));
}

/**
 * `SET_ATTR` of a host-defined container: the name made from its constant (the instruction's operand
 * above its flag bit), then the interpreter's store. The container and the value are held as temporaries
 * while the name is made, which may collect and move them; if they cannot be held, nothing has been done
 * and the call leaves before itself for the interpreter to run the instruction.
 */
static GRJIT_NativeResult thunk_set_attr(void * context, uint64_t execution, uint64_t operand, uint64_t container, uint64_t value) {
  GLTANG_Execution * exec = execution_from(context, execution);
  if (!gltang_jit_is_custom(container)) {
    return operand_guard(exec);  // any other container: the exit it was
  }
  const size_t mark = gltang_vm_temp_mark(exec);
  if (!gltang_vm_temp_push(exec, container) || !gltang_vm_temp_push(exec, value)) {
    gltang_vm_temp_release(exec, mark);
    return (GRJIT_NativeResult){0, GLTANG_JIT_STATUS_REFUSED, 0};
  }
  exec->pending_fuel += gltang_opcode_cost_table[GLTANG_OP_SET_ATTR];
  ++exec->jit_stats.value_calls;
  ++exec->jit_stats.custom_calls;
  GLTANG_Value name = gltang_vm_constant(exec, (uint32_t)(operand >> 1));
  if (name == GLTANG_V_UNWIND) {
    gltang_vm_temp_release(exec, mark);
    return finished(exec, name, false);
  }
  exec->suspend_mode = 1;
  // An instance's attribute store is its type's, with no adoption (gltang_vm_op_set_attr's custom arm): a
  // hit calls it directly. The temporaries moved with any collection, the type with none.
  const GLTANG_Value held = gltang_vm_temp_at(exec, mark);
  GLTANG_Value r;
  if (gltang_v_is_custom(held) && site_hit(exec, GLTANG_OP_SET_ATTR, gltang_custom_type(gltang_vm_custom(held)), 0)) {
    r = gltang_vm_custom_set_attr(exec, held, name, gltang_vm_temp_at(exec, mark + 1u));
  }
  else {
    r = gltang_vm_op_set_attr(exec, held, name, gltang_vm_temp_at(exec, mark + 1u), (operand & 1u) != 0);
  }
  gltang_vm_temp_release(exec, mark);
  return answered(exec, r);
}

/**
 * The `CALL` of a value compiled code tested is an instance of a host type or a native value
 * (gltang_jit_value_callable; any other callee it does not name is the exit it was): the instance's
 * `call`, standing at the instruction, or the native as the interpreter calls it. An instance and a
 * resumable native run with the interpreter's suspend mode, so a request leaves before the call; a
 * native that is not resumable (a bound method an attribute answered, `account.can`) is entered as
 * call_n enters a library native. A native's own status (a native that asks to leave) is kept, as
 * call_n keeps a library native's.
 */
static GRJIT_NativeResult call_value(void * context, uint64_t callee, size_t argc, const uint64_t * args) {
  GLTANG_Execution * exec = gltang_vm_execution_of(context);
  if (!gltang_jit_value_callable(callee)) {
    return operand_guard(exec);  // a callee the thunk does not call: the exit this call was
  }
  exec->pending_fuel += gltang_opcode_cost_table[GLTANG_OP_CALL];
  if (gltang_v_is_custom(callee)) {
    ++exec->jit_stats.value_calls;
    ++exec->jit_stats.custom_calls;
    // The callee and the arguments together, as they are on the interpreter's operand stack
    // (gltang_vm_custom_call copies them before anything can collect).
    GLTANG_Value held[1u + GLTANG_JIT_MAX_CALL_ARGS];
    held[0] = callee;
    for (size_t k = 0; k < argc; ++k) {
      held[1u + k] = args[k];
    }
    exec->standing = true;
    exec->suspend_mode = 1;
    GLTANG_Value r = gltang_vm_custom_call(exec, held, argc);
    exec->standing = false;
    return answered(exec, r);
  }
  ++exec->jit_stats.native_calls;
  if (!(((const GLTANG_NativeObject *)gltang_object(callee))->builtin & GLTANG_NATIVE_RESUMABLE_BIT)) {
    return finished(exec, gltang_vm_call_native(exec, callee, argc, args, true), true);
  }
  exec->suspend_mode = 1;
  GLTANG_Value r = gltang_vm_call_native(exec, callee, argc, args, true);
  GRJIT_NativeResult result = answered(exec, r);
  if (result.status == GRJIT_NATIVE_OK) {
    result.status = exec->native_status;
  }
  return result;
}

#define VALUE_THUNK(N) \
  static GRJIT_NativeResult value_thunk_##N(void * context, uint64_t callee PARAMS_##N) { \
    const uint64_t args[N ? N : 1] = {VALUES_##N}; \
    return call_value(context, callee, N, args); \
  }

VALUE_THUNK(0) VALUE_THUNK(1) VALUE_THUNK(2) VALUE_THUNK(3) VALUE_THUNK(4) VALUE_THUNK(5) VALUE_THUNK(6) VALUE_THUNK(7)
VALUE_THUNK(8) VALUE_THUNK(9) VALUE_THUNK(10) VALUE_THUNK(11) VALUE_THUNK(12) VALUE_THUNK(13) VALUE_THUNK(14) VALUE_THUNK(15)

/** Registers one native that takes `count` parameters of `params` and has a status: its id must be `expected`. */
static GRJIT_Result add_native_flags(GRJIT_NativeTable * table, uint64_t address, const GRJIT_Type * params, size_t count, uint32_t expected, uint32_t flags);

static GRJIT_Result add_native(GRJIT_NativeTable * table, uint64_t address, const GRJIT_Type * params, size_t count, uint32_t expected) {
  return add_native_flags(table, address, params, count, expected, GRJIT_NATIVE_STATUS);
}

/** The same, for an operation whose host callback may ask for a guest call: it may leave before the call (answered). */
static GRJIT_Result add_suspending(GRJIT_NativeTable * table, uint64_t address, const GRJIT_Type * params, size_t count, uint32_t expected) {
  return add_native_flags(table, address, params, count, expected, GRJIT_NATIVE_STATUS | GRJIT_NATIVE_MAY_LEAVE_BEFORE | GRJIT_NATIVE_REENTERS);
}

static GRJIT_Result add_native_flags(GRJIT_NativeTable * table, uint64_t address, const GRJIT_Type * params, size_t count, uint32_t expected, uint32_t flags) {
  // The execution first (execution_from), then the operation's own parameters.
  GRJIT_Type with_execution[8];
  assert(count + 1u <= sizeof(with_execution) / sizeof(with_execution[0]) && "a template op's native takes at most seven parameters");
  with_execution[0] = GRJIT_TYPE_PTR;
  for (size_t k = 0; k < count; ++k) {
    with_execution[1u + k] = params[k];
  }
  GRJIT_NativeDesc desc;
  memset(&desc, 0, sizeof(desc));
  desc.address = address;
  desc.params = with_execution;
  desc.param_count = count + 1u;
  desc.result = GRJIT_TYPE_REF;
  desc.flags = flags;
  desc.stack_bytes = GLTANG_JIT_NATIVE_STACK;
  uint32_t id = 0;
  GRJIT_Result r = grjit_native_table_add(table, &desc, &id);
  return r == GRJIT_OK && id != expected ? GRJIT_ERR_INTERNAL : r;
}

GRJIT_Result gltang_jit_natives_create(GLTANG_Execution * exec, GRJIT_NativeTable ** out) {
  const uint64_t calls[16] = {
    (uint64_t)(uintptr_t)thunk_0, (uint64_t)(uintptr_t)thunk_1, (uint64_t)(uintptr_t)thunk_2, (uint64_t)(uintptr_t)thunk_3,
    (uint64_t)(uintptr_t)thunk_4, (uint64_t)(uintptr_t)thunk_5, (uint64_t)(uintptr_t)thunk_6, (uint64_t)(uintptr_t)thunk_7,
    (uint64_t)(uintptr_t)thunk_8, (uint64_t)(uintptr_t)thunk_9, (uint64_t)(uintptr_t)thunk_10, (uint64_t)(uintptr_t)thunk_11,
    (uint64_t)(uintptr_t)thunk_12, (uint64_t)(uintptr_t)thunk_13, (uint64_t)(uintptr_t)thunk_14, (uint64_t)(uintptr_t)thunk_15,
  };
  GRJIT_NativeTable * table = NULL;
  GRJIT_Result r = grjit_native_table_create(NULL, GLTANG_JIT_ALLOCATOR(exec), &table);
  if (r != GRJIT_OK) {
    return r;
  }
  GRJIT_Type refs[16];
  for (size_t i = 0; i < 16; ++i) {
    refs[i] = GRJIT_TYPE_REF;
  }
  for (uint32_t n = 0; n < 16 && r == GRJIT_OK; ++n) {
    GRJIT_NativeDesc desc;
    memset(&desc, 0, sizeof(desc));
    desc.address = calls[n];
    desc.params = refs;
    desc.param_count = (size_t)n + 1u;
    desc.result = GRJIT_TYPE_REF;
    // A host function that re-enters guest code does so under a record of its
    // own (the test natives); the flag is informational to runtime-jit.
    desc.flags = GRJIT_NATIVE_STATUS | GRJIT_NATIVE_REENTERS;
    desc.stack_bytes = GLTANG_JIT_NATIVE_STACK;
    uint32_t id = 0;
    r = grjit_native_table_add(table, &desc, &id);
    if (r == GRJIT_OK && id != GLTANG_JIT_NATIVE_CALL0 + n) {
      r = GRJIT_ERR_INTERNAL;
    }
  }
  if (r == GRJIT_OK) {
    const GRJIT_Type use_params[2] = {GRJIT_TYPE_PTR, GRJIT_TYPE_PTR};
    GRJIT_NativeDesc desc;
    memset(&desc, 0, sizeof(desc));
    desc.address = (uint64_t)(uintptr_t)thunk_use;
    desc.params = use_params;
    desc.param_count = 2;
    desc.result = GRJIT_TYPE_REF;
    desc.flags = GRJIT_NATIVE_STATUS;
    desc.stack_bytes = GLTANG_JIT_NATIVE_STACK;
    uint32_t id = 0;
    r = grjit_native_table_add(table, &desc, &id);
    if (r == GRJIT_OK && id != GLTANG_JIT_NATIVE_USE) {
      r = GRJIT_ERR_INTERNAL;
    }
  }
  if (r == GRJIT_OK) {
    const GRJIT_Type attr_params[3] = {GRJIT_TYPE_PTR, GRJIT_TYPE_REF, GRJIT_TYPE_I64};
    GRJIT_NativeDesc desc;
    memset(&desc, 0, sizeof(desc));
    desc.address = (uint64_t)(uintptr_t)thunk_attr;
    desc.params = attr_params;
    desc.param_count = 3;
    desc.result = GRJIT_TYPE_REF;
    desc.flags = GRJIT_NATIVE_STATUS;
    desc.stack_bytes = GLTANG_JIT_NATIVE_STACK;
    uint32_t id = 0;
    r = grjit_native_table_add(table, &desc, &id);
    if (r == GRJIT_OK && id != GLTANG_JIT_NATIVE_ATTR) {
      r = GRJIT_ERR_INTERNAL;
    }
  }
  if (r == GRJIT_OK) {
    const GRJIT_Type print_params[1] = {GRJIT_TYPE_REF};
    r = add_suspending(table, (uint64_t)(uintptr_t)thunk_print, print_params, 1, GLTANG_JIT_NATIVE_PRINT);
  }
  if (r == GRJIT_OK) {
    const GRJIT_Type print_const_params[1] = {GRJIT_TYPE_PTR};
    r = add_native(table, (uint64_t)(uintptr_t)thunk_print_const, print_const_params, 1, GLTANG_JIT_NATIVE_PRINT_CONST);
  }
  if (r == GRJIT_OK) {
    const GRJIT_Type const_params[2] = {GRJIT_TYPE_I64, GRJIT_TYPE_I64};
    r = add_native(table, (uint64_t)(uintptr_t)thunk_const, const_params, 2, GLTANG_JIT_NATIVE_CONST);
  }
  if (r == GRJIT_OK) {
    const GRJIT_Type add_params[2] = {GRJIT_TYPE_REF, GRJIT_TYPE_REF};
    r = add_suspending(table, (uint64_t)(uintptr_t)thunk_add, add_params, 2, GLTANG_JIT_NATIVE_ADD);
  }
  if (r == GRJIT_OK) {
    const GRJIT_Type index_params[2] = {GRJIT_TYPE_REF, GRJIT_TYPE_REF};
    r = add_suspending(table, (uint64_t)(uintptr_t)thunk_index, index_params, 2, GLTANG_JIT_NATIVE_INDEX);
  }
  if (r == GRJIT_OK) {
    const GRJIT_Type slice_params[5] = {GRJIT_TYPE_I64, GRJIT_TYPE_REF, GRJIT_TYPE_REF, GRJIT_TYPE_REF, GRJIT_TYPE_REF};
    r = add_suspending(table, (uint64_t)(uintptr_t)thunk_slice, slice_params, 5, GLTANG_JIT_NATIVE_SLICE);
  }
  if (r == GRJIT_OK) {
    const GRJIT_Type value_attr_params[2] = {GRJIT_TYPE_REF, GRJIT_TYPE_I64};
    r = add_suspending(table, (uint64_t)(uintptr_t)thunk_value_attr, value_attr_params, 2, GLTANG_JIT_NATIVE_VALUE_ATTR);
  }
  if (r == GRJIT_OK) {
    const GRJIT_Type cast_params[2] = {GRJIT_TYPE_REF, GRJIT_TYPE_I64};
    r = add_suspending(table, (uint64_t)(uintptr_t)thunk_cast, cast_params, 2, GLTANG_JIT_NATIVE_CAST);
  }
  if (r == GRJIT_OK) {
    const GRJIT_Type count_params[1] = {GRJIT_TYPE_I64};
    r = add_native(table, (uint64_t)(uintptr_t)thunk_array, count_params, 1, GLTANG_JIT_NATIVE_ARRAY);
    if (r == GRJIT_OK) {
      r = add_native(table, (uint64_t)(uintptr_t)thunk_map, count_params, 1, GLTANG_JIT_NATIVE_MAP);
    }
  }
  if (r == GRJIT_OK) {
    const GRJIT_Type adopt_params[1] = {GRJIT_TYPE_REF};
    r = add_native(table, (uint64_t)(uintptr_t)thunk_adopt, adopt_params, 1, GLTANG_JIT_NATIVE_ADOPT);
  }
  if (r == GRJIT_OK) {
    const GRJIT_Type bits_params[1] = {GRJIT_TYPE_I64};
    r = add_native(table, (uint64_t)(uintptr_t)thunk_print_float, bits_params, 1, GLTANG_JIT_NATIVE_PRINT_FLOAT);
    if (r == GRJIT_OK) {
      const GRJIT_Type concat_params[3] = {GRJIT_TYPE_REF, GRJIT_TYPE_I64, GRJIT_TYPE_I64};
      r = add_native(table, (uint64_t)(uintptr_t)thunk_concat_float, concat_params, 3, GLTANG_JIT_NATIVE_CONCAT_FLOAT);
    }
    if (r == GRJIT_OK) {
      r = add_native(table, (uint64_t)(uintptr_t)thunk_float_string, bits_params, 1, GLTANG_JIT_NATIVE_FLOAT_STRING);
    }
  }
  if (r == GRJIT_OK) {
    const GRJIT_Type binary_params[3] = {GRJIT_TYPE_I64, GRJIT_TYPE_REF, GRJIT_TYPE_REF};
    r = add_suspending(table, (uint64_t)(uintptr_t)thunk_binary, binary_params, 3, GLTANG_JIT_NATIVE_BINARY);
  }
  if (r == GRJIT_OK) {
    const GRJIT_Type neg_params[1] = {GRJIT_TYPE_REF};
    r = add_suspending(table, (uint64_t)(uintptr_t)thunk_neg, neg_params, 1, GLTANG_JIT_NATIVE_NEG);
  }
  if (r == GRJIT_OK) {
    // No suspend mode (a request in the type's `truthy` runs nested), but it leaves before the call for an
    // operand that is no host-defined value (GLTANG_JIT_STATUS_OPERAND_GUARD).
    const GRJIT_Type truth_params[2] = {GRJIT_TYPE_I64, GRJIT_TYPE_REF};
    r = add_native_flags(table, (uint64_t)(uintptr_t)thunk_truth, truth_params, 2, GLTANG_JIT_NATIVE_TRUTH, GRJIT_NATIVE_STATUS | GRJIT_NATIVE_MAY_LEAVE_BEFORE | GRJIT_NATIVE_REENTERS);
  }
  if (r == GRJIT_OK) {
    // The raw side's operand is its 64 bits, an integer word; the other is a value word.
    const GRJIT_Type left_raw_params[5] = {GRJIT_TYPE_I64, GRJIT_TYPE_I64, GRJIT_TYPE_REF, GRJIT_TYPE_I64, GRJIT_TYPE_I64};
    r = add_suspending(table, (uint64_t)(uintptr_t)thunk_binary_raw, left_raw_params, 5, GLTANG_JIT_NATIVE_BINARY_RAW_LEFT);
    if (r == GRJIT_OK) {
      const GRJIT_Type right_raw_params[5] = {GRJIT_TYPE_I64, GRJIT_TYPE_REF, GRJIT_TYPE_I64, GRJIT_TYPE_I64, GRJIT_TYPE_I64};
      r = add_suspending(table, (uint64_t)(uintptr_t)thunk_binary_raw, right_raw_params, 5, GLTANG_JIT_NATIVE_BINARY_RAW_RIGHT);
    }
  }
  if (r == GRJIT_OK) {
    const GRJIT_Type cast_float_params[1] = {GRJIT_TYPE_REF};
    r = add_suspending(table, (uint64_t)(uintptr_t)thunk_cast_float, cast_float_params, 1, GLTANG_JIT_NATIVE_CAST_FLOAT);
  }
  if (r == GRJIT_OK) {
    const GRJIT_Type one_ref[1] = {GRJIT_TYPE_REF};
    r = add_suspending(table, (uint64_t)(uintptr_t)thunk_iter_init, one_ref, 1, GLTANG_JIT_NATIVE_ITER_INIT);
    if (r == GRJIT_OK) {
      r = add_suspending(table, (uint64_t)(uintptr_t)thunk_iter_next, one_ref, 1, GLTANG_JIT_NATIVE_ITER_NEXT);
    }
  }
  if (r == GRJIT_OK) {
    const GRJIT_Type set_index_params[4] = {GRJIT_TYPE_I64, GRJIT_TYPE_REF, GRJIT_TYPE_REF, GRJIT_TYPE_REF};
    r = add_suspending(table, (uint64_t)(uintptr_t)thunk_set_index, set_index_params, 4, GLTANG_JIT_NATIVE_SET_INDEX);
  }
  if (r == GRJIT_OK) {
    const GRJIT_Type set_attr_params[3] = {GRJIT_TYPE_I64, GRJIT_TYPE_REF, GRJIT_TYPE_REF};
    r = add_suspending(table, (uint64_t)(uintptr_t)thunk_set_attr, set_attr_params, 3, GLTANG_JIT_NATIVE_SET_ATTR);
  }
  if (r == GRJIT_OK) {
    const uint64_t value_calls[16] = {
      (uint64_t)(uintptr_t)value_thunk_0, (uint64_t)(uintptr_t)value_thunk_1, (uint64_t)(uintptr_t)value_thunk_2, (uint64_t)(uintptr_t)value_thunk_3,
      (uint64_t)(uintptr_t)value_thunk_4, (uint64_t)(uintptr_t)value_thunk_5, (uint64_t)(uintptr_t)value_thunk_6, (uint64_t)(uintptr_t)value_thunk_7,
      (uint64_t)(uintptr_t)value_thunk_8, (uint64_t)(uintptr_t)value_thunk_9, (uint64_t)(uintptr_t)value_thunk_10, (uint64_t)(uintptr_t)value_thunk_11,
      (uint64_t)(uintptr_t)value_thunk_12, (uint64_t)(uintptr_t)value_thunk_13, (uint64_t)(uintptr_t)value_thunk_14, (uint64_t)(uintptr_t)value_thunk_15,
    };
    for (uint32_t n = 0; n < 16 && r == GRJIT_OK; ++n) {
      // The callee and its arguments, all sixteen parameters runtime-jit allows: no execution (call_value).
      GRJIT_NativeDesc desc;
      memset(&desc, 0, sizeof(desc));
      desc.address = value_calls[n];
      desc.params = refs;
      desc.param_count = (size_t)n + 1u;
      desc.result = GRJIT_TYPE_REF;
      desc.flags = GRJIT_NATIVE_STATUS | GRJIT_NATIVE_MAY_LEAVE_BEFORE | GRJIT_NATIVE_REENTERS;
      desc.stack_bytes = GLTANG_JIT_NATIVE_STACK;
      uint32_t id = 0;
      r = grjit_native_table_add(table, &desc, &id);
      if (r == GRJIT_OK && id != GLTANG_JIT_NATIVE_VALUE_CALL0 + n) {
        r = GRJIT_ERR_INTERNAL;
      }
    }
  }
  if (r == GRJIT_OK) {
    // Last: its id follows the value calls'.
    const GRJIT_Type compare_test_params[4] = {GRJIT_TYPE_I64, GRJIT_TYPE_I64, GRJIT_TYPE_REF, GRJIT_TYPE_REF};
    r = add_suspending(table, (uint64_t)(uintptr_t)thunk_compare_test, compare_test_params, 4, GLTANG_JIT_NATIVE_COMPARE_TEST);
  }
  if (r != GRJIT_OK) {
    grjit_native_table_free(table);
    return r;
  }
  *out = table;
  return GRJIT_OK;
}
