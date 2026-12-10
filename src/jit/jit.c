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
 * The baseline JIT's policy: what is hot, when to compile, the cache, and the
 * entry into compiled code and the exits from it.
 *
 * Tier-up is a poll handler registered by key (AD-19) in phase ACT (AD-5). The
 * interpreter's `POLL` counts the function's polls; crossing the threshold
 * queues the function and posts a request of this module's own kind, so the
 * poll that follows runs the handler. The handler acts only when the verdict
 * is continue, compiles every queued function synchronously, and clears the
 * request; on a pause or unwind it does nothing and the request stays pending
 * until a poll that continues. It allocates nothing in the GC heap: it uses
 * the context's counting allocator and the group's counting page provider: the
 * executable pages are the engine's, not the program's, so they are charged to
 * the group and not to the context's memory budget (they are counted in
 * `GLTANG_JitStats::code_bytes_mapped` instead).
 *
 * Feedback lives with the execution (AD-22): the counters, the queue and the
 * compiled code are the execution's, and compiled code bakes in the
 * execution's own addresses. Nothing is shared between contexts and there is
 * no compiler thread, which design.md records as not done.
 *
 * Every compiled function is registered with the context (`grcore_code_register`)
 * while it is installed, and has one entry slot (`GRCORE_EntrySlot`) that the
 * context owns, made when the function is first named and kept for the
 * execution. The slot's state mirrors the function's: empty while it is cold,
 * code once it is compiled, refused once it can never be (declined, failed or
 * discarded), so a call site that finds a refused slot exits at the cost of one
 * compare. Code is never destroyed directly: a function that is discarded
 * refuses its slot, unregisters its range and drops the cache's reference, and
 * the registry frees it once no JIT record is open, so a frame waiting in a
 * chain still returns into it.
 */

#include "../vm/test_hooks.h"
#include <ghoti.io/lang-tang/macros.h>

#include "jit_internal.h"

#include <string.h>
#include <ghoti.io/cutil/memory.h>

#define H GLTANG_FRAME_HEADER

// ---------------------------------------------------------------------------
// The tier-up handler
// ---------------------------------------------------------------------------

static void tierup_poll(GRCORE_Context * context, void * value, GRCORE_PollCall * call);

static const GRCORE_Key tierup_key = GRCORE_KEY_INIT(
  .name = "lang-tang tier-up",
  .cardinality = GRCORE_CARDINALITY_ONE,
  .phase = GRCORE_PHASE_ACT,
  .destroy = NULL,
  .poll = tierup_poll,
  .snapshot_identity = NULL, // no snapshot state
);

GLTANG_JitFn * gltang_jit_find_fn(GLTANG_Execution * exec, GLTANG_Jit * jit, uint64_t fword, bool create) {
  ++exec->jit_stats.record_lookups;
  uint32_t p = GLTANG_FN_PROGRAM(fword);
  uint32_t f = GLTANG_FN_INDEX(fword);
  if (p >= exec->program_count) {
    return NULL;
  }
  if (p >= jit->program_capacity) {
    if (!create) {
      return NULL;
    }
    size_t capacity = jit->program_capacity ? jit->program_capacity : 2u;
    while (capacity <= p) {
      capacity *= 2u;
    }
    GLTANG_JitProgram * grown = gcu_allocator_realloc(GLTANG_JIT_ALLOCATOR(exec), jit->programs, capacity * sizeof(GLTANG_JitProgram));
    if (!grown) {
      return NULL;
    }
    memset(grown + jit->program_capacity, 0, (capacity - jit->program_capacity) * sizeof(GLTANG_JitProgram));
    jit->programs = grown;
    jit->program_capacity = capacity;
  }
  GLTANG_JitProgram * program = &jit->programs[p];
  if (!program->fns) {
    if (!create) {
      return NULL;
    }
    uint32_t count = exec->programs[p].program->function_count;
    program->fns = gcu_allocator_calloc(GLTANG_JIT_ALLOCATOR(exec), count ? count : 1u, sizeof(GLTANG_JitFn));
    if (!program->fns) {
      return NULL;
    }
    program->count = count;
  }
  return f < program->count ? &program->fns[f] : NULL;
}

void gltang_jit_attach(GLTANG_Execution * exec) {
  if (exec->jit) {
    return;
  }
  GRCORE_Context * context = exec->context;
  GLTANG_Jit * jit = gcu_allocator_calloc(GLTANG_JIT_ALLOCATOR(exec), 1, sizeof(GLTANG_Jit));
  if (!jit) {
    return;
  }
  GRCORE_Result r = grcore_context_request_kind(context, &tierup_key, &jit->kind);
  if (r == GRCORE_OK) {
    // Made once, empty: each entry into compiled code and each compiled call
    // extends it by the callee's `max_converting` (the raw floats a frame of it can
    // hold at once, AD-27), and the pool of float boxes behind it is kept at least
    // that large. A function that holds no raw float extends it by zero.
    r = grcore_deopt_reserve(context, 0, &jit->reservation);
  }
  if (r == GRCORE_OK) {
    r = grcore_context_register(context, &tierup_key, exec);
    if (r != GRCORE_OK) {
      grcore_deopt_release(context, jit->reservation);
    }
  }
  if (r != GRCORE_OK) {
    gcu_allocator_free(GLTANG_JIT_ALLOCATOR(exec), jit);
    return;
  }
  // The natives compiled code calls are made at the first compile (gltang_jit_natives).
  exec->jit = jit;
  exec->jit_threshold = GLTANG_JIT_DEFAULT_THRESHOLD;
  exec->jit_settled_fword = UINT64_MAX;
}

GRJIT_NativeTable * gltang_jit_natives(GLTANG_Execution * exec) {
  GLTANG_Jit * jit = exec->jit;
  if (!jit->natives_tried) {
    jit->natives_tried = true;
    // Optional: without the table no library call or member load is compiled (they stay
    // exits, and the statistic says so).
    if (gltang_jit_natives_create(exec, &jit->natives) != GRJIT_OK) {
      jit->natives = NULL;
    }
  }
  return jit->natives;
}

/**
 * Lets a function's code go: its slot is refused (so callers' calls become
 * remembered exits), its range unregistered, and the cache's reference dropped.
 * Nothing is destroyed here: the registry and the slot retire their references
 * and core frees the code when no JIT record is open.
 */
static void discard(GLTANG_Execution * exec, GLTANG_JitFn * f) {
  if (f->slot) {
    (void)grcore_entry_slot_refuse(exec->context, f->slot);
  }
  if (f->start) {
    (void)grcore_code_unregister(exec->context, f->start);
    f->start = 0;
  }
  grcore_code_release(f->code);
  f->code = NULL;
  f->max_converting = 0;
  f->jcode = NULL;
  f->entry = NULL;
  f->state = GLTANG_JITFN_NEVER;
}

void gltang_jit_release(GLTANG_Execution * exec) {
  GLTANG_Jit * jit = exec->jit;
  if (!jit) {
    return;
  }
  exec->jit = NULL;
  exec->jit_threshold = 0;
  for (size_t p = 0; p < jit->program_capacity; ++p) {
    GLTANG_JitFn * fns = jit->programs[p].fns;
    for (uint32_t f = 0; fns && f < jit->programs[p].count; ++f) {
      if (fns[f].slot) {
        // The slot stays with the context; the code it held is retired.
        (void)grcore_entry_slot_clear(exec->context, fns[f].slot);
      }
      if (fns[f].start) {
        (void)grcore_code_unregister(exec->context, fns[f].start);
        fns[f].start = 0;
      }
      if (fns[f].code) {
        grcore_code_release(fns[f].code);
        fns[f].code = NULL;
      }
      gcu_allocator_free(GLTANG_JIT_ALLOCATOR(exec), fns[f].ic);
    }
    gcu_allocator_free(GLTANG_JIT_ALLOCATOR(exec), fns);
  }
  // The pool's boxes are heap objects and go with the heap; the array that names
  // them goes now, with the reservation, before the execution's state does.
  (void)grcore_deopt_release(exec->context, jit->reservation);
  jit->reservation = NULL;
  gcu_allocator_free(GLTANG_JIT_ALLOCATOR(exec), jit->pool);
  gcu_allocator_free(GLTANG_JIT_ALLOCATOR(exec), jit->ext);
  grjit_native_table_free(jit->natives);
  gcu_allocator_free(GLTANG_JIT_ALLOCATOR(exec), jit->programs);
  gcu_allocator_free(GLTANG_JIT_ALLOCATOR(exec), jit->queue);
  grcore_port_release(jit->port);
  gcu_allocator_free(GLTANG_JIT_ALLOCATOR(exec), jit);
}

GRCORE_EntrySlot * gltang_jit_slot_for(GLTANG_Execution * exec, uint64_t fword) {
  GLTANG_Jit * jit = exec->jit;
  GLTANG_JitFn * f = jit ? gltang_jit_find_fn(exec, jit, fword, true) : NULL;
  if (!f) {
    return NULL;
  }
  if (!f->slot) {
    if ((jit->test_fail_slot_at != 0 && ++jit->test_slots_made == jit->test_fail_slot_at) ||
        grcore_entry_slot_create(exec->context, &f->slot) != GRCORE_OK) {
      f->slot = NULL;
      return NULL;
    }
    if (f->state == GLTANG_JITFN_NEVER) {
      (void)grcore_entry_slot_refuse(exec->context, f->slot);
    }
  }
  return f->slot;
}

bool gltang_jit_prepare_slots(GLTANG_Execution * exec, uint32_t program_index) {
  GLTANG_Jit * jit = exec->jit;
  const GLTANG_Program * program = gltang_exec_program(exec, program_index);
  if (jit == NULL || program == NULL) {
    return false;
  }
  if (program_index < jit->program_capacity && jit->programs[program_index].slots_ready) {
    return true;
  }
  for (uint32_t i = 0; i < program->function_count; ++i) {
    if (gltang_jit_slot_for(exec, GLTANG_FN_WORD(program_index, i)) == NULL) {
      return false;
    }
  }
  // Slots are only ever made, never removed, for the life of the execution. (A program
  // with no function has no record array to flag, and nothing to call.)
  if (program_index < jit->program_capacity) {
    jit->programs[program_index].slots_ready = true;
  }
  return true;
}

void gltang_jit_mark_never(GLTANG_Execution * exec, GLTANG_Jit * jit, GLTANG_JitFn * f) {
  (void)jit;
  f->max_converting = 0;
  f->state = GLTANG_JITFN_NEVER;
  if (f->slot) {
    (void)grcore_entry_slot_refuse(exec->context, f->slot);
  }
}

bool gltang_jit_compile_function(GLTANG_Execution * exec, uint64_t fword) {
  GLTANG_Jit * jit = exec->jit;
  GLTANG_JitFn * f = jit ? gltang_jit_find_fn(exec, jit, fword, true) : NULL;
  if (!f) {
    return false;
  }
  if (f->state == GLTANG_JITFN_COMPILED && f->code) {
    return true;
  }
  if (f->state == GLTANG_JITFN_NEVER) {
    if (f->slot) {
      (void)grcore_entry_slot_refuse(exec->context, f->slot);
    }
    return false;
  }
  GRCORE_Code * handle = NULL;
  GLTANG_Result r = gltang_jit_build(exec, GLTANG_FN_PROGRAM(fword), GLTANG_FN_INDEX(fword), &handle);
  if (r != GLTANG_OK) {
    ++exec->jit_stats.compile_failures;
    gltang_jit_mark_never(exec, jit, f);
    return false;
  }
  if (!handle) {
    gltang_jit_mark_never(exec, jit, f);
    return false;
  }
  const GLTANG_JitCode * jc = grcore_code_payload(handle);
  uintptr_t start = (uintptr_t)grjit_code_address(jc->code);
  if (grcore_code_register(exec->context, exec->engine, handle, start, grjit_code_size(jc->code), grjit_code_meta(jc->code)) != GRCORE_OK) {
    grcore_code_release(handle);
    ++exec->jit_stats.compile_failures;
    gltang_jit_mark_never(exec, jit, f);
    return false;
  }
  GRCORE_EntrySlot * slot = gltang_jit_slot_for(exec, fword);
  // Tang functions have one result, and every call and tail call site is built for
  // that shape; the code's signature is checked once, here, where the slot is
  // bound to it, and not on every call by the hooks.
  if (!slot || grjit_code_result_count(jc->code) != 1u ||
      grjit_entry_slot_install(exec->context, slot, handle, jc->code, fword, (size_t)jc->parameter_count + 1u) != GRJIT_OK) {
    (void)grcore_code_unregister(exec->context, start);
    grcore_code_release(handle);
    ++exec->jit_stats.compile_failures;
    gltang_jit_mark_never(exec, jit, f);
    return false;
  }
  f->code = handle;
  f->start = start;
  f->max_converting = jc->max_converting;
  f->jcode = jc->code;
  f->entry = NULL;  // the first call is checked (gltang_jit_enter)
  f->out_words = (uint32_t)grjit_code_out_words(jc->code);
  f->parameter_count = jc->parameter_count;
  jit->floaty = jit->floaty || jc->max_converting != 0;
  f->state = GLTANG_JITFN_COMPILED;
  ++exec->jit_stats.functions_compiled;
  exec->jit_stats.code_bytes_mapped += grjit_code_mapped_size(jc->code);
  return true;
}

static void never(GLTANG_Execution * exec, GLTANG_JitFn * f) {
  gltang_jit_mark_never(exec, exec->jit, f);
}

void gltang_jit_note_poll(GLTANG_Execution * exec, uint64_t fword, bool at_entry) {
  if (fword == GLTANG_FN_WORD(0, 0) && !at_entry) {
    return;
  }
  GLTANG_Jit * jit = exec->jit;
  GLTANG_JitFn * f = jit->last_fn;
  if (!f || jit->last_fword != fword) {
    f = gltang_jit_find_fn(exec, jit, fword, true);
    if (!f) {
      // The bookkeeping could not be allocated: the interpreter runs alone from
      // here, which is always correct.
      exec->jit_threshold = 0;
      return;
    }
    jit->last_fword = fword;
    jit->last_fn = f;
  }
  if (f->state == GLTANG_JITFN_NEVER) {
    // Settled: the interpreter stops asking about this function.
    exec->jit_settled_fword = fword;
    return;
  }
  if (f->state != GLTANG_JITFN_COLD || ++f->polls < exec->jit_threshold) {
    return;
  }
  if (jit->queue_count == jit->queue_capacity) {
    size_t capacity = jit->queue_capacity ? jit->queue_capacity * 2u : 8u;
    uint64_t * grown = gcu_allocator_realloc(GLTANG_JIT_ALLOCATOR(exec), jit->queue, capacity * sizeof(uint64_t));
    if (!grown) {
      never(exec, f);
      return;
    }
    jit->queue = grown;
    jit->queue_capacity = capacity;
  }
  if (!jit->port && grcore_context_port(exec->context, &jit->port) != GRCORE_OK) {
    jit->port = NULL;
    never(exec, f);
    return;
  }
  if (grcore_port_post(jit->port, jit->kind) != GRCORE_OK) {
    never(exec, f);
    return;
  }
  f->state = GLTANG_JITFN_QUEUED;
  jit->queue[jit->queue_count++] = fword;
}

static void tierup_poll(GRCORE_Context * context, void * value, GRCORE_PollCall * call) {
  GLTANG_Execution * exec = value;
  if (!exec || exec->destroyed || !exec->jit) {
    return;
  }
  GLTANG_Jit * jit = exec->jit;
  if (!grcore_pollcall_pending(call, jit->kind)) {
    return;
  }
  // ACT carries a verdict out. This handler only ever acts on continue: a
  // pause or an unwind leaves the request pending and the queue as it is, and
  // the next poll that continues compiles (AD-5).
  if (grcore_pollcall_verdict(call) != GRCORE_VERDICT_CONTINUE) {
    return;
  }
  for (size_t i = 0; i < jit->queue_count; ++i) {
    uint64_t fword = jit->queue[i];
    GLTANG_JitFn * f = gltang_jit_find_fn(exec, jit, fword, false);
    if (!f || f->state != GLTANG_JITFN_QUEUED) {
      continue;
    }
    (void)gltang_jit_compile_function(exec, fword);
  }
  jit->queue_count = 0;
  (void)grcore_context_clear_request(context, jit->kind);
}

void gltang_jit_unwound(GLTANG_Execution * exec) {
  GLTANG_Jit * jit = exec->jit;
  if (!jit) {
    return;
  }
  jit->queue_count = 0;
  (void)grcore_context_clear_request(exec->context, jit->kind);
}

// ---------------------------------------------------------------------------
// Entering compiled code
// ---------------------------------------------------------------------------

size_t gltang_jit_lend_depth(GLTANG_Execution * exec) {
  GLTANG_Jit * jit = exec->jit;
  if (!jit || jit->records_open <= jit->depth_lent) {
    return 0;
  }
  size_t want = jit->records_open - jit->depth_lent;
  size_t lent = 0;
  for (size_t i = 0; i < want; ++i) {
    // Only a unit that was handed back is counted as lent: a refusal leaves the
    // unit with the JIT record, and the hand-back below returns what was lent.
    if (grcore_context_leave_depth(exec->context, GRCORE_DEPTH_NATIVE) != GRCORE_OK) {
      break;
    }
    ++lent;
  }
  jit->depth_lent += lent;
  return lent;
}

void gltang_jit_return_depth(GLTANG_Execution * exec, size_t lent) {
  GLTANG_Jit * jit = exec->jit;
  if (!jit || !lent) {
    return;
  }
  for (size_t i = 0; i < lent; ++i) {
    if (grcore_context_enter_depth(exec->context, GRCORE_DEPTH_NATIVE) != GRCORE_OK) {
      // The units were handed back for the call, so the budget has room for them
      // again unless something else took it: counted, never expected.
      ++exec->jit_stats.depth_handback_failures;
    }
  }
  jit->depth_lent -= lent;
}

/**
 * The call of compiled code from the interpreter, with the arguments (the parameters, then the
 * hidden flag: 1 from here, because the interpreter has made this function's entry poll; a
 * compiled call passes 0 and the callee makes its own) and the words an exit writes (`out`, of
 * grjit_code_out_words) in arrays of this function's own frame. A function with no parameters (a
 * template's function 0, a program's top level) reads nothing of the guest frame. Only `out[0]`
 * is read after the call (the value returned, or the exit's cause), into `*out0`.
 *
 * Two sizes, so that what the arrays need is paid only by the functions that need it: arrays for
 * the largest frame (GLTANG_JIT_MAX_SLOTS, 16 KiB) put compiled code, and every native and helper it
 * calls, 16 KiB below the interpreter's frame on every entry, on stack pages and data-TLB entries
 * the interpreter never touches (story 4e: the per-call working set of a compiled template's call
 * was a quarter more pages than the interpreted one's, which a 32-entry TLB does not hold). Each is
 * its own function, not inlined into gltang_jit_enter, so the large one's frame exists only while
 * it runs.
 */
#define GLTANG_JIT_SMALL_FRAME 32u
#if defined(__GNUC__) || defined(__clang__)
#define GLTANG_JIT_NOINLINE __attribute__((noinline))
#else
#define GLTANG_JIT_NOINLINE
#endif

#define GLTANG_JIT_CALL_BODY(words) \
  uint64_t args[(words)]; \
  uint64_t out[(words)]; \
  if (call->parameter_count != 0) { \
    const uint64_t * S = grcore_stack_slots(stack, grcore_stack_top(stack)); \
    for (uint32_t k = 0; k < call->parameter_count; ++k) { \
      args[k] = S[H + k]; \
    } \
  } \
  args[call->parameter_count] = 1u; \
  out[0] = 0; \
  const uint32_t exit = call->entry ? call->entry(context, exec, args, out) : grjit_code_call(call->jcode, context, exec, args, out); \
  *out0 = out[0]; \
  return exit

// The entry is generated code, which carries no type signature in front of it: clang's
// -fsanitize=function would read one at the indirect call (grjit_code_call says the same of its own).
#if defined(__clang__)
#define GLTANG_JIT_NO_FUNCTION_SANITIZER __attribute__((no_sanitize("function")))
#else
#define GLTANG_JIT_NO_FUNCTION_SANITIZER
#endif

GLTANG_JIT_NOINLINE GLTANG_JIT_NO_FUNCTION_SANITIZER static uint32_t call_small(const GLTANG_JitFn * call, GRCORE_Stack * stack, GRCORE_Context * context, GLTANG_Execution * exec, uint64_t * out0) {
  GLTANG_JIT_CALL_BODY(GLTANG_JIT_SMALL_FRAME);
}

GLTANG_JIT_NOINLINE GLTANG_JIT_NO_FUNCTION_SANITIZER static uint32_t call_large(const GLTANG_JitFn * call, GRCORE_Stack * stack, GRCORE_Context * context, GLTANG_Execution * exec, uint64_t * out0) {
  GLTANG_JIT_CALL_BODY(GLTANG_JIT_MAX_SLOTS + 2u);
}

#undef GLTANG_JIT_CALL_BODY
#undef GLTANG_JIT_NOINLINE
#undef GLTANG_JIT_NO_FUNCTION_SANITIZER

GLTANG_JitExit gltang_jit_enter(GLTANG_Execution * exec, GRCORE_Context * context, uint64_t fword, GLTANG_Value * out_value) {
  GLTANG_Jit * jit = exec->jit;
  if (!jit) {
    return GLTANG_JIT_NOT_ENTERED;
  }
  // The poll that has just run left this function in the one-entry cache, so
  // the common answer (a function that is not compiled) costs no lookup.
  GLTANG_JitFn * f = jit->last_fn != NULL && jit->last_fword == fword ? jit->last_fn : gltang_jit_find_fn(exec, jit, fword, false);
  if (!f || f->state != GLTANG_JITFN_COMPILED) {
    return GLTANG_JIT_NOT_ENTERED;
  }
  // The context's stack, as the hooks keep it: an entry is made for every call of a compiled
  // function from the interpreter (a template's every call), so what it pays is paid per call.
  GRCORE_Stack * stack = gltang_jit_stack_of(jit, context);
  // The reservation and the pool (AD-27): this entry extends them by the
  // function's most raw floats at one site, here, where a refusal can still be
  // answered: the interpreter runs the function this time. A function with no raw
  // float extends by zero and costs nothing, not even the call. Topping up allocates,
  // so it is before the arguments are read from the guest frame (a collection updates
  // them there).
  const size_t ext_base = jit->ext_count;
  const size_t ext_outer_floor = jit->ext_floor;
  if (f->max_converting != 0 && !gltang_jit_extend(exec, f->max_converting, 0, fword)) {
    return GLTANG_JIT_NOT_ENTERED;
  }
  // The native-depth budget (AD-21): a refusal means "not this time", and the
  // interpreter runs the function. Nothing else about the budget is touched.
  GRCORE_ActivationRef record;
  if (grcore_activation_enter(stack, GRCORE_ACTIVATION_JIT, exec->engine, false, NULL, &record) != GRCORE_OK) {
    if (jit->ext_count != ext_base) {  // as at the exit below: only what this entry extended
      gltang_jit_retract_to(exec, ext_base);
    }
    return GLTANG_JIT_NOT_ENTERED;
  }
  ++jit->records_open;
  // No reference of its own is taken for the call: code discarded while it runs (a nested
  // run's deopt that was the eighth) loses only the cache's reference, and the registry's and
  // the slot's are retired, not released, while this JIT record is open (registry.h), so the code
  // outlives the call. What the call needs of the code was copied into `f` when it was
  // installed (gltang_jit_compile_function), and `f` itself does not move (a program's records
  // are allocated once), so neither the handle nor its payload is read on the way in or out.
  ++exec->jit_stats.entries;
  // A nested entry (a native re-entering guest code, AD-23) runs inside the
  // chain of an outer run: its own count starts at zero and the outer's is put
  // back.
  const uint64_t outer_chain = jit->chain;
  jit->chain = 0;
  jit->exit_valid = false;
  jit->refusal = GLTANG_REFUSAL_NONE;
  jit->ext_floor = jit->ext_count;  // this run's calls extend above its entry's own
  uint64_t out0 = 0;
  const GRJIT_Code * const called = f->jcode;
  const bool checked = f->entry != NULL;
  const uint32_t exit = f->out_words <= GLTANG_JIT_SMALL_FRAME && f->parameter_count < GLTANG_JIT_SMALL_FRAME
      ? call_small(f, stack, context, exec, &out0)
      : call_large(f, stack, context, exec, &out0);
  if (!checked && exit != GRJIT_EXIT_REFUSED && f->state == GLTANG_JITFN_COMPILED && f->jcode == called) {
    // The first call went through grjit_code_call, which refuses code built against another
    // layout of the context than the runtime-core loaded (a core and a JIT of different
    // versions). It did not refuse, and the layout does not change while the process runs, so
    // later calls take the entry point itself (grjit_code_entry, the same calling convention),
    // without reading the code's record and the core's layout again on every call.
    f->entry = grjit_code_entry(called);
  }
  // Every exit gives back everything the run opened, the entry's own included
  // (nothing, for a run that extended nothing).
  if (jit->ext_count != ext_base) {
    gltang_jit_retract_to(exec, ext_base);
  }
  jit->ext_floor = ext_outer_floor;
  jit->chain = outer_chain;
  --jit->records_open;
  // Left before the interpreter acts on the exit, with the rebuilt guest frames
  // in place (core allows that for a rebuilt JIT record: never fewer frames than
  // it began with).
  (void)grcore_activation_leave(stack, record);

  GLTANG_JitExit result = GLTANG_JIT_NOT_ENTERED;
  bool counted = false;
  switch (exit) {
    case GRJIT_EXIT_RETURNED:
      ++exec->jit_stats.returns;
      *out_value = out0;
      result = GLTANG_JIT_RETURNED;
      break;
    case GRJIT_EXIT_DEOPT: {
      // Every compiled frame of the chain has been rebuilt into its guest frame
      // by the deopt hook; the cause is the poll helper's answer, or 0 for a
      // guard or an exit at a call, or a native's status with the native bit.
      uint64_t cause = out0;
      if (cause == (GRJIT_CAUSE_NATIVE | GLTANG_JIT_STATUS_OPERAND_GUARD) || cause == (GRJIT_CAUSE_NATIVE | GLTANG_JIT_STATUS_JUMP_GUARD)) {
        // A helper's leave for an operand that is no host-defined value, and a fused comparison's for an
        // answer its jump cannot test, are the guard exits they replace.
        cause = 0;
      }
      exec->jit_stats.last_exit_cause = cause;
      if (cause == 0) {
        ++exec->jit_stats.deopts;
        // Where every exit is classified, once, after its rebuild succeeded (`exit_valid`). An
        // exit is of one of three kinds: designed (`exits_expected`), of a kind that counts
        // toward a discard limit (`exits_counted`, whether or not its function is still there to
        // be charged), or one that counts nowhere by design (`call_exits_native_stack`,
        // `call_exits_push_refused`, `call_exits_remembered`, `native_exits_stack`, which the
        // hook counts where it knows why). So, with no rebuild failure,
        //   deopts == exits_expected + exits_counted + those four.
        if (jit->exit_valid) {
          if (jit->exit_expected) {
            ++exec->jit_stats.exits_expected;
          }
          else if (jit->exit_counted) {
            ++exec->jit_stats.exits_counted;
          }
        }
        result = GLTANG_JIT_DEOPTED;
      }
      else if (cause == 1u) {
        ++exec->jit_stats.refused_pauses;
        result = GLTANG_JIT_PAUSED;
      }
      else if ((cause & GRJIT_CAUSE_NATIVE) != 0u) {
        // A native's status (counted by the deopt hook): an unwind in progress ends
        // the run as a poll's does, anything else leaves the interpreter to go on
        // after the call, with its value in place.
        // A host callback's request leaves in the state before its operation: the interpreter
        // starts the request, then runs the operation again (GLTANG_JIT_REQUESTED).
        result = (uint32_t)cause == GRJIT_NATIVE_UNWIND ? GLTANG_JIT_UNWOUND
          : (uint32_t)cause == GLTANG_JIT_STATUS_REQUEST ? GLTANG_JIT_REQUESTED : GLTANG_JIT_DEOPTED;
      }
      else {
        ++exec->jit_stats.refused_unwinds;
        result = GLTANG_JIT_UNWOUND;
      }
      counted = jit->exit_valid && jit->exit_counted;
      break;
    }
    case GRJIT_EXIT_REBUILD_FAILED:
      // Nothing was rebuilt: the guest frames are as the compiled calls left them,
      // which is not a state anything can finish. The run ends as an unwind of its
      // own (every frame it pushed is popped, nothing is interpreted on them, no
      // value is made), never continued.
      ++exec->jit_stats.rebuild_failures;
      exec->jit_stats.last_exit_cause = out0;
      result = GLTANG_JIT_UNWOUND;
      break;
    default:
      // GRJIT_EXIT_REFUSED or a code this version does not know: neither can
      // occur for callable code (the entry has no hook of its own), so the same
      // fatal end.
      ++exec->jit_stats.rebuild_failures;
      exec->jit_stats.last_exit_cause = out0;
      result = GLTANG_JIT_UNWOUND;
      break;
  }
  jit->exit_valid = false;
  jit->exit_expected = false;
  if (counted) {
    // The function whose frame was innermost at the exit is charged for it. At the
    // eighth it is let go: its slot is refused, its range unregistered and the
    // cache's reference dropped, and core frees the code when no record is open.
    GLTANG_JitFn * g = gltang_jit_find_fn(exec, jit, jit->exit_fword, false);
    if (g && g->state == GLTANG_JITFN_COMPILED && ++g->deopts >= GLTANG_JIT_DEOPT_LIMIT) {
      discard(exec, g);
      ++exec->jit_stats.functions_discarded;
    }
  }
  return result;
}

/*
 * For the tests only: three switches over the compiled calls of an execution
 * before it runs. `calls_off` compiles no call site (every `CALL` stays an exit,
 * as in milestone 1, which is the control of a measurement); `fail_rebuild`
 * makes the deopt hook's rebuild fail, which the library says an engine must
 * survive without continuing on unrebuilt frames; `gc_at_push` makes the push
 * hook collect after its push, which is the frame-push GC point GC torture
 * needs (the heap owns the GC points it has, not this one). Not declared in any
 * header but test_hooks.h.
 */
void gltang_vm_set_jit_test_switches_unchecked(GLTANG_Execution * execution, bool calls_off, bool fail_rebuild, bool gc_at_push) {
  if (execution && execution->jit) {
    execution->jit->test_calls_off = calls_off;
    execution->jit->test_fail_rebuild = fail_rebuild;
    execution->jit->gc_at_push = gc_at_push;
  }
}

/*
 * For the tests only: two switches over native calls. `natives_off` compiles no
 * library call or member load (as a backend that refuses natives would: they stay
 * exits, and the statistic counts them); `gc_seam` makes the shared wrapper (and a
 * native's nested activation) collect once its record is open, which is the
 * nested-activation GC point of AD-17 that the heap's own torture mode does not
 * reach. Declared in vm/test_hooks.h.
 */
/** For the tests only: turns the inline cache off, the control its on/off test compares with. Declared in vm/test_hooks.h. */
void gltang_vm_set_jit_ic_off_unchecked(GLTANG_Execution * execution, bool off) {
  if (execution && execution->jit) {
    execution->jit->test_ic_off = off;
  }
}

void gltang_vm_set_native_switches_unchecked(GLTANG_Execution * execution, bool natives_off, bool gc_seam) {
  if (!execution) {
    return;
  }
  execution->native_gc_seam = gc_seam;
  if (execution->jit) {
    execution->jit->test_natives_off = natives_off;
  }
}

/*
 * For the tests only: refuses the Nth nonzero extension of the reservation (an
 * entry or a compiled call whose callee holds raw floats), or the top-up of the
 * pool after the Nth (the memory budget's refusal, made deterministic). 0 for
 * never. Not declared in any header but test_hooks.h.
 */
void gltang_vm_set_float_test_switches_unchecked(GLTANG_Execution * execution, uint64_t fail_extend_at, uint64_t fail_pool_at) {
  if (execution && execution->jit) {
    execution->jit->test_fail_extend_at = fail_extend_at;
    execution->jit->test_fail_pool_at = fail_pool_at;
    execution->jit->test_extends = 0;
  }
}

/*
 * For the tests only: the reservation the entries and compiled calls extend, its
 * capacity, the boxes the pool holds and the extensions open now. Returns 1 if the
 * execution has a JIT. Declared in vm/test_hooks.h.
 */
int gltang_vm_jit_test_boxes(GLTANG_Execution * execution, uint64_t * pool, uint64_t * capacity, uint64_t * extensions) {
  GLTANG_Jit * jit = execution ? execution->jit : NULL;
  *pool = *capacity = *extensions = 0;
  if (!jit) {
    return 0;
  }
  *pool = jit->pool_count;
  *capacity = grcore_deopt_reservation_capacity(jit->reservation);
  *extensions = jit->ext_count;
  return 1;
}

/*
 * For the tests only: refuses the stack push of the Nth push hook that has extended
 * the reservation (0: never), and reports the reservation's capacity and the open
 * extensions right after the refusal was undone, and how many were refused. Declared
 * in vm/test_hooks.h.
 */
void gltang_vm_set_slot_failure_unchecked(GLTANG_Execution * execution, uint64_t fail_at) {
  if (execution && execution->jit) {
    execution->jit->test_fail_slot_at = fail_at;
    execution->jit->test_slots_made = 0;
  }
}

void gltang_vm_set_stack_push_failure_unchecked(GLTANG_Execution * execution, uint64_t fail_at) {
  if (execution && execution->jit) {
    execution->jit->test_fail_stack_push_at = fail_at;
    execution->jit->test_stack_pushes = 0;
  }
}

void gltang_vm_jit_test_failed_push(GLTANG_Execution * execution, uint64_t * capacity, uint64_t * extensions, uint64_t * count) {
  GLTANG_Jit * jit = execution ? execution->jit : NULL;
  *capacity = jit ? jit->test_failed_capacity : 0;
  *extensions = jit ? jit->test_failed_extensions : 0;
  *count = jit ? jit->test_failed_count : 0;
}

/*
 * For the tests only: marks a function never-compile as a failed compile or a decline does (the
 * record's count of raw floats must go to zero with it). Returns 1 if the function has a record.
 * Declared in vm/test_hooks.h.
 */
int gltang_vm_jit_test_mark_never(GLTANG_Execution * execution, uint64_t fword) {
  GLTANG_Jit * jit = execution ? execution->jit : NULL;
  GLTANG_JitFn * f = jit ? gltang_jit_find_fn(execution, jit, fword, false) : NULL;
  if (!f) {
    return 0;
  }
  gltang_jit_mark_never(execution, jit, f);
  return 1;
}

/*
 * For the tests only: lets a compiled function go as the eighth counted exit does (its slot is refused, its range
 * unregistered, the cache's reference dropped), whenever the test chooses, so that an exit can be taken from code
 * whose function was discarded while its record was open. Returns 1 if the function was compiled. Declared in
 * vm/test_hooks.h.
 */
int gltang_vm_jit_test_discard(GLTANG_Execution * execution, uint64_t fword) {
  GLTANG_Jit * jit = execution ? execution->jit : NULL;
  GLTANG_JitFn * f = jit ? gltang_jit_find_fn(execution, jit, fword, false) : NULL;
  if (!f || f->state != GLTANG_JITFN_COMPILED) {
    return 0;
  }
  discard(execution, f);
  return 1;
}

/* For tests only: observe which program-qualified function owns a counted exit. */
int gltang_vm_jit_test_function_deopts(GLTANG_Execution * execution, uint64_t fword) {
  GLTANG_Jit * jit = execution ? execution->jit : NULL;
  GLTANG_JitFn * f = jit ? gltang_jit_find_fn(execution, jit, fword, false) : NULL;
  return f ? (int)f->deopts : -1;
}

/* For the tests only: the stray words (raw words where a value belongs) the failed rebuild left in the guest frames. Declared in vm/test_hooks.h. */
uint64_t gltang_vm_jit_test_stray_words(GLTANG_Execution * execution) {
  return execution && execution->jit ? execution->jit->test_stray_words : 0;
}

/* For the tests only: the reservation itself, for a hand-made site's rebuild. Declared in vm/test_hooks.h. */
GRCORE_DeoptReservation * gltang_vm_jit_test_reservation(GLTANG_Execution * execution) {
  return execution && execution->jit ? execution->jit->reservation : NULL;
}

/* For the tests only: the engine's id, for the core's deopt functions. Declared in vm/test_hooks.h. */
GRCORE_EngineId gltang_vm_test_engine_id(const GLTANG_Execution * execution) {
  return execution->engine;
}

/* For the tests only: extends the reservation as an entry does (level 0) and gives it all back. Declared in vm/test_hooks.h. */
bool gltang_vm_jit_test_extend(GLTANG_Execution * execution, size_t cells) {
  return execution && execution->jit && gltang_jit_extend(execution, cells, 0, 0);
}

void gltang_vm_jit_test_retract_all(GLTANG_Execution * execution) {
  if (execution && execution->jit) {
    gltang_jit_retract_to(execution, 0);
  }
}

/* For the tests only: the native-depth units lent to callbacks and not yet taken back (0 when none is running). Declared in vm/test_hooks.h. */
size_t gltang_vm_jit_test_depth_lent(const GLTANG_Execution * execution) {
  return execution && execution->jit ? execution->jit->depth_lent : 0;
}

/*
 * For the tests only: offers the compiled code of one function of the main
 * program to the entry slot of another, with the token and the parameter count
 * `mode` picks, and says whether the install was refused and what the slot held
 * before and after. 0 uses the slot's token and count (so the token is another
 * function's), 1 the code's own token with one parameter too many, 2 the slot's
 * token and count with the other function's code, and 3 is the control: the
 * code's own token and count into its own slot. Returns 1 for a refusal, 0 for an
 * install, -1 when there is nothing to offer.
 */
int gltang_vm_jit_test_forged_install(GLTANG_Execution * execution, uint32_t code_fn, uint32_t slot_fn, int mode, uintptr_t * before, uintptr_t * after);
int gltang_vm_jit_test_forged_install(GLTANG_Execution * execution, uint32_t code_fn, uint32_t slot_fn, int mode, uintptr_t * before, uintptr_t * after) {
  GLTANG_Jit * jit = execution ? execution->jit : NULL;
  if (!jit || execution->program_count == 0 || code_fn >= execution->programs[0].program->function_count ||
      slot_fn >= execution->programs[0].program->function_count) {
    return -1;
  }
  GLTANG_JitFn * code_record = jit ? gltang_jit_find_fn(execution, jit, GLTANG_FN_WORD(0, code_fn), false) : NULL;
  GLTANG_JitFn * slot_record = jit ? gltang_jit_find_fn(execution, jit, GLTANG_FN_WORD(0, slot_fn), false) : NULL;
  if (!code_record || !code_record->code || !slot_record || !slot_record->slot) {
    return -1;
  }
  const GLTANG_JitCode * jc = grcore_code_payload(code_record->code);
  const GLTANG_Function * slot_function = &execution->programs[0].program->functions[slot_fn];
  uint64_t token = GLTANG_FN_WORD(0, mode == 1 || mode == 3 ? code_fn : slot_fn);
  size_t count = mode == 1 ? (size_t)jc->parameter_count + 2u : mode == 3 ? (size_t)jc->parameter_count + 1u : (size_t)slot_function->parameter_count + 1u;
  *before = slot_record->slot->entry;
  GRJIT_Result r = grjit_entry_slot_install(execution->context, slot_record->slot, code_record->code, jc->code, token, count);
  *after = slot_record->slot->entry;
  return r == GRJIT_OK ? 0 : 1;
}

/*
 * For the tests only: the sites, the derived pointers and the converting
 * locations of every compiled function's metadata. A frame holds plain words,
 * values and raw floats, so there is no derived pointer, and a converting location
 * is a raw double (see gltang_vm_jit_test_converting). Returns 1 if anything is
 * compiled.
 */
int gltang_vm_jit_test_metadata(GLTANG_Execution * execution, uint64_t * sites, uint64_t * derived, uint64_t * converting);
int gltang_vm_jit_test_metadata(GLTANG_Execution * execution, uint64_t * sites, uint64_t * derived, uint64_t * converting) {
  GLTANG_Jit * jit = execution ? execution->jit : NULL;
  int any = 0;
  *sites = *derived = *converting = 0;
  for (size_t p = 0; jit && p < jit->program_capacity; ++p) {
    for (uint32_t f = 0; jit->programs[p].fns && f < jit->programs[p].count; ++f) {
      GLTANG_JitFn * fn = &jit->programs[p].fns[f];
      if (!fn->code) {
        continue;
      }
      const GRCORE_CodeMeta * meta = grjit_code_meta(((const GLTANG_JitCode *)grcore_code_payload(fn->code))->code);
      any = 1;
      for (size_t s = 0; s < meta->site_count; ++s) {
        ++*sites;
        *derived += meta->sites[s].derived_count;
        *converting += grcore_deopt_converting_count(&meta->sites[s]);
      }
    }
  }
  return any;
}

/*
 * For the tests only: the converting locations of every compiled function's
 * metadata, split into the ones that are a raw `F64` on a raw slot (the only kind
 * lang-tang emits) and any other, with the most at any one site and the largest
 * `max_converting` the payloads record (the two must agree). Returns 1 if anything
 * is compiled. Declared in vm/test_hooks.h.
 */
int gltang_vm_jit_test_converting(GLTANG_Execution * execution, uint64_t * f64, uint64_t * other, uint64_t * max_site, uint64_t * max_recorded);
int gltang_vm_jit_test_converting(GLTANG_Execution * execution, uint64_t * f64, uint64_t * other, uint64_t * max_site, uint64_t * max_recorded) {
  GLTANG_Jit * jit = execution ? execution->jit : NULL;
  int any = 0;
  *f64 = *other = *max_site = *max_recorded = 0;
  for (size_t p = 0; jit && p < jit->program_capacity; ++p) {
    for (uint32_t f = 0; jit->programs[p].fns && f < jit->programs[p].count; ++f) {
      GLTANG_JitFn * fn = &jit->programs[p].fns[f];
      if (!fn->code) {
        continue;
      }
      const GLTANG_JitCode * jc = grcore_code_payload(fn->code);
      const GRCORE_CodeMeta * meta = grjit_code_meta(jc->code);
      any = 1;
      if (jc->max_converting > *max_recorded) {
        *max_recorded = jc->max_converting;
      }
      for (size_t s = 0; s < meta->site_count; ++s) {
        uint64_t here = 0;
        for (size_t l = 0; l < meta->sites[s].frame_state_count; ++l) {
          const GRCORE_CodeLocation * loc = &meta->sites[s].frame_state[l];
          if (loc->representation == GRCORE_REPR_BITS) {
            continue;
          }
          ++here;
          if (loc->representation == GRCORE_REPR_F64 && loc->slot_kind == GRCORE_SLOT_RAW) {
            ++*f64;
          }
          else {
            ++*other;
          }
        }
        if (here > *max_site) {
          *max_site = here;
        }
      }
    }
  }
  return any;
}

/*
 * For the tests only: calls one of the call hooks (0 push, 1 pop, 2 compile, 3
 * deopt, 4 tail) as compiled code would, with arguments the test chooses, so that the
 * checks a hook makes of its own arguments are seen to refuse. Returns the hook's
 * result: push, compile and tail return their refusal word (0 is success), pop returns 0,
 * and deopt returns its result word with `token` as the cause. -1 means nothing was
 * called (no JIT, or no such hook), which is not a refusal.
 */
int gltang_vm_jit_test_hook(GLTANG_Execution * execution, void * callee_environment, int hook, uint64_t token, const uint64_t * args, uint64_t count, uint64_t result_count);
int gltang_vm_jit_test_hook(GLTANG_Execution * execution, void * callee_environment, int hook, uint64_t token, const uint64_t * args, uint64_t count, uint64_t result_count) {
  if (!execution || !execution->jit) {
    return -1;
  }
  switch (hook) {
    case 0: return (int)gltang_jit_hooks.push(execution->context, callee_environment, token, args, count, result_count);
    case 1: gltang_jit_hooks.pop(execution->context); return 0;
    case 2: return (int)gltang_jit_hooks.compile(execution->context, token);
    case 3: return (int)gltang_jit_hooks.deopt(execution->context, token);
    case 4: return (int)gltang_jit_hooks.tail(execution->context, callee_environment, token, args, count, result_count);
    default: return -1;
  }
}
