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
 * The execution: the object that ties a program to a context, the engine
 * descriptor runtime-core reads, the root source the collector pulls, and the
 * accessors a host reads results with.
 *
 * Everything the execution allocates comes from the context's counting
 * allocator, so the context's meter is exact (AD-13). It is the context's
 * keyed state (AD-19): destroying the context frees it, after the heap's own
 * destructor has not yet run (reverse registration order, AD-20).
 */

#include "test_hooks.h"
#include <ghoti.io/lang-tang/macros.h>

#include <stdio.h>
#include <string.h>
#include <ghoti.io/cutil/memory.h>
#include <ghoti.io/lang-tang/language.h>
#include "vm_internal.h"
#include <internal/gltang_build_id.h>
#ifdef GLTANG_WITH_JIT
#include "../jit/jit.h"
#endif

// ---------------------------------------------------------------------------
// Where the execution is
// ---------------------------------------------------------------------------

static GLTANG_Execution * execution_of(const GRCORE_Context * context) {
  return context ? grcore_context_slot(context, &gltang_execution_key) : NULL;
}

GLTANG_Execution * gltang_vm_execution_of(const GRCORE_Context * context) {
  return execution_of(context);
}

void gltang_vm_flush_fuel(GLTANG_Execution * exec) {
  if (exec->pending_fuel) {
    grcore_context_charge_fuel(exec->context, exec->pending_fuel);
    exec->pending_fuel = 0;
  }
}

GRCORE_Location gltang_vm_location(const GLTANG_Execution * exec) {
  GRCORE_Location where = {NULL, 0};
  const GLTANG_Program * program = exec->act ? gltang_exec_current_program(exec) : NULL;
  if (program) {
    where.file = program->file;
    int line = 0;
    if (gltang_program_locate(program, exec->current_function, exec->current_offset, &line) == GLTANG_OK) {
      where.line = line;
    }
  }
  return where;
}

/** Writes the identity of the operation being run into the top guest frame: its function, at `current_offset`. */
static void write_identity(GLTANG_Execution * exec, GRCORE_Stack * stack, GRCORE_FrameRef top) {
  const uint64_t * slots = grcore_stack_slots(stack, top);
  // A live top frame: the setter cannot refuse it.
  (void)grcore_stack_set_identity(stack, top, (GRCORE_PollIdentity){slots[GLTANG_F_FUNCTION], exec->current_offset, exec->engine});
}

/**
 * The poll identity of an operation that stands (`exec->standing`), written now that a poll inside it
 * is about to happen: the top guest frame, which is the operation's (the interpreter's frame, or the
 * guest frame of the compiled function calling the operation's helper), at the operation's offset,
 * which SYNC or the compiled call site stored in `current_offset`. Once is enough for the operation:
 * nothing else writes that frame's identity while it runs (a nested run writes its caller's to the
 * same offset), so later polls inside it find it written.
 */
static void stand_at_the_op(GLTANG_Execution * exec) {
  exec->standing = false;
  // The uncached lookup the entry into compiled code no longer makes (gltang_jit_stack_of): this
  // runs only when a poll happens inside an operation, once per operation, and the cache is the
  // JIT's, which a JIT=no build and an execution with the JIT off do not have.
  GRCORE_Stack * stack = grcore_context_stack(exec->context);
  GRCORE_FrameRef top = grcore_stack_top(stack);
  // A continuation record on top (a callee with no guest frame is running, pending.c) keeps the
  // position it took when it was made.
  if (top.offset && !gltang_vm_frame_is_record(stack, top)) {
    write_identity(exec, stack, top);
  }
}

/*
 * The top guest frame is inside dispatch step `step` of the operation at `current_offset`. The
 * identity is written first: core ends a callback's mark when the frame records another position,
 * so a later write of this same one keeps it. Outside a run there is no operation to name (a
 * paused frame must stay as it paused), and nothing is written.
 */
static bool mark_callback(GLTANG_Execution * exec, uint32_t step) {
  if (exec->state != GLTANG_EXECUTION_RUNNING) {
    return false;
  }
  GRCORE_Stack * stack = grcore_context_stack(exec->context);
  GRCORE_FrameRef top = grcore_stack_top(stack);
  // As in stand_at_the_op: a record's position is fixed, so a chained callback marks nothing.
  if (!top.offset || gltang_vm_frame_is_record(stack, top)) {
    return false;
  }
  exec->standing = false;
  write_identity(exec, stack, top);
  return grcore_stack_callback_begin(stack, top, step) == GRCORE_OK;
}

void gltang_vm_callback_unmark(GLTANG_Execution * exec) {
  GRCORE_Stack * stack = grcore_context_stack(exec->context);
  GRCORE_FrameRef top = grcore_stack_top(stack);
  if (top.offset) {
    (void)grcore_stack_callback_end(stack, top);
  }
}

bool gltang_vm_callback_wait(GLTANG_Execution * exec, uint32_t step) {
  return exec->callback == GLTANG_CALLBACK_NONE && mark_callback(exec, step);
}

/*
 * The poll of an operation whose work the program controls: a built-in's paced loop (a copy, a repetition, a
 * comparison, print, render, a description's materialization) or a host callback's gltang_call_poll. None of
 * them can pause in the middle (a pause is taken between instructions of the outermost run), so this is
 * runtime-core's opaque runtime poll: a pause verdict, or one an earlier runtime poll deferred, is a limit
 * unwind, and the run ends with the keys that asked as its reason. runtime-core's deferring poll (RC-4)
 * would let each of these run to its end before the pause is taken, which bounds nothing.
 */
GLTANG_Status gltang_vm_native_poll(GLTANG_Execution * exec, uint64_t work) {
  // A callback's first poll: the frame is told before core counts it.
  if (exec->callback == GLTANG_CALLBACK_ENTERED && mark_callback(exec, exec->callback_step)) {
    exec->callback = GLTANG_CALLBACK_MARKED;
  }
  else if (exec->standing) {
    stand_at_the_op(exec);
  }
  gltang_vm_flush_fuel(exec);
  GRCORE_Result r = grcore_runtime_poll_opaque(exec->context, work, gltang_vm_location(exec));
  if (r != GRCORE_OK) {
    exec->unwinding = true;
    return GLTANG_ST_UNWIND;
  }
  return GLTANG_ST_OK;
}

GLTANG_Status gltang_vm_native_poll_as(GLTANG_Execution * exec, GLTANG_NativeId native, uint64_t work) {
  ++exec->native_polls[native];
  return gltang_vm_native_poll(exec, work);
}

GLTANG_Result gltang_execution_native_polls(const GLTANG_Execution * execution, const char * native, uint64_t * out_polls) {
  if (!execution || !native || !out_polls) {
    return GLTANG_ERR_INVALID;
  }
  static const char * const names[GLTANG_NATIVE_COUNT] = {
#define GLTANG_NATIVE(id, unbounded, text) #id,
#include "natives.def"
#undef GLTANG_NATIVE
  };
  for (size_t i = 0; i < GLTANG_NATIVE_COUNT; ++i) {
    if (strcmp(names[i], native) == 0) {
      *out_polls = execution->native_polls[i];
      return GLTANG_OK;
    }
  }
  return GLTANG_ERR_INVALID;
}

GLTANG_Status gltang_vm_alloc(GLTANG_Execution * exec, const GRHEAP_Type * type, size_t bytes, void ** out) {
  return gltang_vm_alloc_status(exec, grheap_alloc_sized(exec->heap, type, bytes, out));
}

GLTANG_Status gltang_vm_alloc_status(GLTANG_Execution * exec, GRHEAP_Result r) {
  if (r == GRHEAP_OK) {
    return GLTANG_ST_OK;
  }
  if (r == GRHEAP_ERR_LIMIT) {
    // The context's memory budget refused the allocation (AD-21): the reserve
    // is gone. The runtime poll turns that into a verdict, after the collector
    // has had its chance to reclaim; if it still says continue, the operation
    // fails as an allocation failure does.
    if (GLTANG_NATIVE_POLL(exec, ALLOCATION_REFUSED, 0) != GLTANG_ST_OK) {
      return GLTANG_ST_UNWIND;
    }
  }
  return GLTANG_ST_OOM;
}

bool gltang_vm_temp_push(GLTANG_Execution * exec, GLTANG_Value v) {
  if (exec->temp_count == exec->temp_capacity) {
    size_t capacity = exec->temp_capacity ? exec->temp_capacity * 2u : 64u;
    GLTANG_Value * temps = gcu_allocator_realloc(exec->allocator, exec->temps, capacity * sizeof(GLTANG_Value));
    if (!temps) {
      return false;
    }
    exec->temps = temps;
    exec->temp_capacity = capacity;
  }
  exec->temps[exec->temp_count++] = v;
  return true;
}

void gltang_vm_temp_pop(GLTANG_Execution * exec) {
  exec->temps[--exec->temp_count] = 0;
}

void gltang_vm_temp_release(GLTANG_Execution * exec, size_t mark) {
  assert(mark <= exec->temp_count && "a release above the top: a mark taken after the temporaries were already dropped");
  while (exec->temp_count > mark) {
    exec->temps[--exec->temp_count] = 0;
  }
}

GLTANG_Value gltang_vm_constant(GLTANG_Execution * exec, uint32_t index) {
  GLTANG_Value cached = exec->constants[index];
  if (cached) {
    return cached;
  }
  const GLTANG_Const * c = &gltang_exec_current_program(exec)->constants[index];
  GLTANG_Value v;
  switch (c->kind) {
    case GLTANG_CONST_INTEGER: v = gltang_vm_make_int(exec, c->integer); break;
    case GLTANG_CONST_FLOAT: v = gltang_vm_make_float(exec, c->number); break;
    default: v = gltang_vm_string_from_block(exec, c->block, c->block_size); break;
  }
  if (v == GLTANG_V_UNWIND || v == exec->roots[GLTANG_ROOT_OOM]) {
    return v;
  }
  exec->constants[index] = v;
  return v;
}

// ---------------------------------------------------------------------------
// The engine descriptor (AD-18)
// ---------------------------------------------------------------------------

static GRCORE_SlotKind descriptor_slot_kind(const GRCORE_AbstractFrame * frame, size_t index) {
  (void)frame;
  // The header words (function, pc, sp, flags) are plain bits. Everything
  // after is a local or an operand-stack slot, which holds a value.
  return index < GLTANG_FRAME_HEADER ? GRCORE_SLOT_RAW : GRCORE_SLOT_VALUE;
}

static GRCORE_Location descriptor_locate(const GRCORE_Context * context, uint64_t function, uint64_t offset) {
  GRCORE_Location where = {NULL, 0};
  GLTANG_Execution * exec = execution_of(context);
  if (!exec || exec->destroyed) {
    return where;
  }
  // The identity's function word carries the program index in its high half.
  const GLTANG_Program * program = gltang_exec_program(exec, GLTANG_FN_PROGRAM(function));
  if (!program) {
    return where;
  }
  where.file = program->file;
  int line = 0;
  if (gltang_program_locate(program, GLTANG_FN_INDEX(function), offset, &line) == GLTANG_OK) {
    where.line = line;
  }
  return where;
}

static size_t descriptor_inspect(const GRCORE_Context * context, GRCORE_SlotKind kind, uint64_t value, char * buffer, size_t size) {
  if (kind == GRCORE_SLOT_RAW) {
    int n = snprintf(buffer, size, "%llu", (unsigned long long)value);
    return n < 0 ? 0 : (size_t)n;
  }
  GLTANG_Execution * exec = execution_of(context);
  if (!exec || exec->destroyed) {
    // Without a live execution there is no heap to read the value from.
    int n = snprintf(buffer, size, "%llu", (unsigned long long)value);
    return n < 0 ? 0 : (size_t)n;
  }
  GLTANG_Sink sink;
  gltang_sink_init_buffer(&sink, buffer, size);
  sink.exec = exec;
  sink.limit = 1024;
  sink.inspector = true;
  bool too_deep = false;
  // Printed as an element would be, a few levels deep: a debugger shows a
  // summary, not a megabyte. An instance shows its slots or its type's view.
  (void)gltang_vm_render(&sink, value, GLTANG_RENDER_ELEMENT, GLTANG_MAX_VALUE_DEPTH - 3, &too_deep);
  return sink.needed;
}

/*
 * For the tests only: the text of a float given as its bits, as the inspector
 * renders a boxed one. A throwaway object on the C stack stands for the box: the
 * renderer only reads it. Declared in vm/test_hooks.h.
 */
size_t gltang_vm_test_float_text(const GRCORE_Context * context, uint64_t bits, char * buffer, size_t size) {
  GLTANG_Execution * exec = execution_of(context);
  _Alignas(16) GLTANG_FloatObject stand_in = {GLTANG_OBJ_FLOAT, 0, 0.0};
  memcpy(&stand_in.value, &bits, sizeof(bits));
  if (!exec || exec->destroyed) {
    return 0;
  }
  GLTANG_Sink sink;
  gltang_sink_init_buffer(&sink, buffer, size);
  sink.exec = exec;
  sink.limit = 1024;
  bool too_deep = false;
  (void)gltang_vm_render(&sink, gltang_value_of(&stand_in), GLTANG_RENDER_ELEMENT, GLTANG_MAX_VALUE_DEPTH - 3, &too_deep);
  return sink.needed;
}

static GLTANG_Execution * frame_execution(const GRCORE_AbstractFrame * frame) {
  GLTANG_Execution * exec = execution_of(frame->context);
  return exec && !exec->destroyed ? exec : NULL;
}

/**
 * Reads a frame's function word and finds its program. Every slot of a frame is
 * read through `grcore_frame_slot`, which reads an interpreter frame from the
 * guest stack and a compiled frame from the native one by its site (the guest
 * frame a compiled frame stands for is stale until a rebuild, and the abstract
 * frame of a compiled frame names none).
 */
static bool frame_function(const GRCORE_AbstractFrame * frame, const GLTANG_Execution * exec, const GLTANG_Program ** program, uint64_t * function) {
  uint64_t word;
  if (grcore_frame_slot(frame, GLTANG_F_FUNCTION, NULL, &word) != GRCORE_OK) {
    return false;
  }
  *program = gltang_exec_program(exec, GLTANG_FN_PROGRAM(word));
  *function = GLTANG_FN_INDEX(word);
  return *program && *function < (*program)->function_count;
}

static size_t descriptor_scope_count(const GRCORE_AbstractFrame * frame) {
  GLTANG_Execution * exec = frame_execution(frame);
  const GLTANG_Program * program;
  uint64_t function;
  if (!exec || !frame_function(frame, exec, &program, &function)) {
    return 0;
  }
  return function == 0 ? 1u : 2u;
}

static size_t named_locals(const GLTANG_Function * f) {
  size_t n = 0;
  for (uint32_t i = 0; i < f->local_count; ++i) {
    n += f->local_names[i] != NULL;
  }
  return n;
}

static GRCORE_Result descriptor_scope(const GRCORE_AbstractFrame * frame, size_t index, GRCORE_ScopeInfo * out) {
  GLTANG_Execution * exec = frame_execution(frame);
  const GLTANG_Program * program;
  uint64_t function;
  if (!exec || !frame_function(frame, exec, &program, &function)) {
    return GRCORE_ERR_INVALID;
  }
  const GLTANG_Function * f = &program->functions[function];
  if (function != 0 && index == 0) {
    *out = (GRCORE_ScopeInfo){GRCORE_SCOPE_LOCAL, f->name, named_locals(f)};
    return GRCORE_OK;
  }
  if (index == (function == 0 ? 0u : 1u)) {
    *out = (GRCORE_ScopeInfo){GRCORE_SCOPE_GLOBAL, "program", program->global_count};
    return GRCORE_OK;
  }
  return GRCORE_ERR_INVALID;
}

static GRCORE_Result descriptor_variable(const GRCORE_AbstractFrame * frame, size_t scope, size_t index, GRCORE_Variable * out) {
  GLTANG_Execution * exec = frame_execution(frame);
  const GLTANG_Program * program;
  uint64_t function;
  if (!exec || !frame_function(frame, exec, &program, &function)) {
    return GRCORE_ERR_INVALID;
  }
  const GLTANG_Function * f = &program->functions[function];
  if (function != 0 && scope == 0) {
    size_t seen = 0;
    for (uint32_t i = 0; i < f->local_count; ++i) {
      if (!f->local_names[i]) {
        continue;
      }
      if (seen++ == index) {
        // A local of a compiled frame that is a raw double is reported as raw bits and
        // never as a value (read as one it is a wild pointer): the abstract frame
        // says what the word is, and a pause rebuilds before a debugger reads values.
        uint64_t value;
        GRCORE_SlotKind kind;
        GRCORE_Representation representation;
        if (grcore_frame_slot_tagged(frame, GLTANG_FRAME_HEADER + i, &kind, &value, &representation) != GRCORE_OK) {
          return GRCORE_ERR_INVALID;
        }
        *out = (GRCORE_Variable){f->local_names[i], representation != GRCORE_REPR_BITS ? GRCORE_SLOT_RAW : GRCORE_SLOT_VALUE, value};
        return GRCORE_OK;
      }
    }
    return GRCORE_ERR_INVALID;
  }
  if (scope == (function == 0 ? 0u : 1u) && index < program->global_count) {
    // The globals of the activation this frame belongs to: its depth is in
    // the frame's flags word.
    const GLTANG_Value * globals = NULL;
    uint64_t depth = 0;
    if (grcore_frame_slot(frame, GLTANG_F_FLAGS, NULL, &depth) != GRCORE_OK) {
      return GRCORE_ERR_INVALID;
    }
    for (const GLTANG_Activation * a = exec->act; a; a = a->parent) {
      if (a->depth == depth) {
        globals = a->globals;
        break;
      }
    }
    if (!globals) {
      return GRCORE_ERR_INVALID;
    }
    *out = (GRCORE_Variable){program->global_names[index], GRCORE_SLOT_VALUE, globals[index]};
    return GRCORE_OK;
  }
  return GRCORE_ERR_INVALID;
}

static void descriptor_unwind(GRCORE_Context * context, const GRCORE_AbstractFrame * frame) {
  (void)frame;
  // A frame holds only values, which the collector owns, so there is nothing
  // to release; the hook counts the frames the unwinder pops.
  GLTANG_Execution * exec = execution_of(context);
  if (exec) {
    ++exec->frames_unwound;
  }
}

// The conversions of AD-27: a raw double in compiled code is boxed when a frame is
// rebuilt, and a boxed one is accepted back only if it is exactly a float. Only the
// JIT has a raw value, so only its builds supply them (and an interpreter-only
// build binds nothing that converts).
#ifdef GLTANG_WITH_JIT
#define DESCRIPTOR_CONVERT gltang_jit_convert
#define DESCRIPTOR_REVERSE gltang_jit_reverse
#else
#define DESCRIPTOR_CONVERT NULL
#define DESCRIPTOR_REVERSE NULL
#endif

const GRCORE_EngineDescriptor gltang_engine_descriptor = {
  .size = sizeof(GRCORE_EngineDescriptor),
  .name = "lang-tang",
  .slot_kind = descriptor_slot_kind,
  .locate = descriptor_locate,
  .inspect = descriptor_inspect,
  .scopes = {descriptor_scope_count, descriptor_scope, descriptor_variable},
  .decoder = {UINT64_MAX, 0, 0},
  .roots = NULL,
  .unwind = descriptor_unwind,
  .convert = DESCRIPTOR_CONVERT,
  .reverse = DESCRIPTOR_REVERSE,
  .function_name = NULL,
  .memory = {NULL, NULL, NULL},
  // Frame slots, compiled stack-map slots and deoptimization cells are read
  // with this, whatever the heap's own codec is.
  .codec = &gltang_codec,
};

// ---------------------------------------------------------------------------
// Roots
// ---------------------------------------------------------------------------

static void enumerate_roots(GRCORE_Context * context, void * value, const GRCORE_RootVisitor * visitor) {
  (void)context;
  GLTANG_Execution * exec = value;
  if (!visitor->slot) {
    return;
  }
  for (size_t i = 0; i < exec->root_count; ++i) {
    visitor->slot(visitor->user, &exec->roots[i]);
  }
  for (size_t i = 0; i < exec->temp_count; ++i) {
    visitor->slot(visitor->user, &exec->temps[i]);
  }
  // A guest call a host callback asked for, between its record being made and its
  // callee being started, and between a record being popped and its continuation
  // being called (pending.c). The records themselves are frames: core's roots.
  for (uint32_t i = 0; i < exec->callee_count; ++i) {
    visitor->slot(visitor->user, &exec->callee[i]);
  }
  if (exec->resume_active) {
    visitor->slot(visitor->user, &exec->resume.owner);
    visitor->slot(visitor->user, &exec->resume.state);
    visitor->slot(visitor->user, &exec->resume.result);
    for (uint32_t i = 0; i < exec->resume.operand_count; ++i) {
      visitor->slot(visitor->user, &exec->resume.operands[i]);
    }
  }
#ifdef GLTANG_WITH_JIT
  // The float boxes made ahead of time for the rebuild's conversions.
  gltang_jit_enumerate_roots(exec, visitor);
#endif
  // The persistent handles of the host (handle.c).
  gltang_vm_handles_enumerate(exec, visitor);
  // Every running program: its result, and (for a template call) its own
  // variables. The main program's variables are in `roots`.
  for (GLTANG_Activation * a = exec->act; a; a = a->parent) {
    visitor->slot(visitor->user, &a->result);
    if (a->owns_globals) {
      uint32_t count = gltang_exec_program(exec, a->program_index)->global_count;
      for (uint32_t i = 0; i < count; ++i) {
        visitor->slot(visitor->user, &a->globals[i]);
      }
    }
  }
  // The constants of the templates that have run.
  for (size_t p = 1; p < exec->program_count; ++p) {
    uint32_t count = exec->programs[p].program->constant_count;
    for (uint32_t i = 0; i < count; ++i) {
      visitor->slot(visitor->user, &exec->programs[p].constants[i]);
    }
  }
}

static const GRCORE_RootSource root_source = GRCORE_ROOT_SOURCE_INIT_CODEC("lang-tang execution", enumerate_roots, &gltang_codec);

// ---------------------------------------------------------------------------
// Create and destroy
// ---------------------------------------------------------------------------

void gltang_vm_outbuf_free(GLTANG_Execution * exec, GLTANG_OutBuf * out) {
  gcu_allocator_free(exec->allocator, out->bytes);
  gcu_allocator_free(exec->allocator, out->segments);
  memset(out, 0, sizeof(*out));
}

void gltang_vm_set_activation(GLTANG_Execution * exec, GLTANG_Activation * act) {
  exec->act = act;
  exec->globals = act->globals;
  exec->constants = exec->programs[act->program_index].constants;
  exec->out = &act->out;
}

static void release_parts(GLTANG_Execution * exec) {
  if (exec->destroyed) {
    return;
  }
  exec->destroyed = true;
  grcore_context_remove_root_source(exec->context, &root_source, exec);
  // Any template activations still open (a destroyed run): their parts.
  while (exec->act && exec->act != &exec->main_act) {
    GLTANG_Activation * act = exec->act;
    exec->act = act->parent;
    gltang_vm_outbuf_free(exec, &act->out);
    gcu_allocator_free(exec->allocator, act->globals);
    gcu_allocator_free(exec->allocator, act);
  }
  gltang_vm_outbuf_free(exec, &exec->main_act.out);
  gltang_vm_errors_free(exec);
  gcu_allocator_free(exec->allocator, exec->snapshot_refused_name);
  exec->snapshot_refused_name = NULL;
  grcore_port_release(exec->port);
  exec->port = NULL;
#ifdef GLTANG_WITH_JIT
  // The compiled code goes first: it was made against the programs below, and
  // its pages are returned to the context's meter while the context is valid.
  gltang_jit_release(exec);
#endif
  for (size_t p = 1; p < exec->program_count; ++p) {
    gcu_allocator_free(exec->allocator, exec->programs[p].constants);
    gltang_program_release(exec->programs[p].program);
  }
  gcu_allocator_free(exec->allocator, exec->programs);
  gcu_allocator_free(exec->allocator, exec->roots);
  gcu_allocator_free(exec->allocator, exec->temps);
  gltang_vm_handles_destroy(exec);
  exec->programs = NULL;
  exec->program_count = 0;
  exec->roots = exec->globals = exec->constants = exec->temps = NULL;
  exec->out = NULL;
  exec->act = NULL;
  exec->main_act.result = 0;
  exec->main_act.globals = NULL;
  exec->root_count = exec->temp_count = 0;
  gltang_library_release(exec->libraries);
  exec->libraries = NULL;
  gltang_library_release(exec->language);
  exec->language = NULL;
  gcu_allocator_free(exec->allocator, exec->name_storage);
  exec->name_storage = NULL;
  exec->name = NULL;
  gltang_program_release(exec->program);
  exec->program = NULL;
}

/*
 * The context destroys its keys in reverse order of registration, so this runs before the heap's destructor, which
 * runs the destroy hook of every object left in it: the finalizers of host-defined instances (custom.c) run after the
 * execution has released its type registries here. Each such instance holds a reference to its registry of its own
 * for that, so nothing here forces a collection first (which could not reach a pinned or conservatively found object
 * anyway).
 */
static void key_destroy(GRCORE_Context * context, void * value) {
  (void)context;
  GLTANG_Execution * exec = value;
  release_parts(exec);
  // The registries whose types the heap has registered (custom.c) are not let go here: this key was registered after
  // the heap's, so it is destroyed first, and the heap reads a registered type until its last finalizer has run. The
  // heap lets each go itself, after that (grheap_host_type_hold).
  gcu_allocator_free(exec->allocator, exec);
}

const GRCORE_Key gltang_execution_key = GRCORE_KEY_INIT(
  .name = "lang-tang execution",
  .cardinality = GRCORE_CARDINALITY_ONE,
  .phase = GRCORE_PHASE_NONE,
  .destroy = key_destroy,
  .poll = NULL,
  .snapshot = gltang_vm_exec_snapshot,
  .restore = gltang_vm_exec_restore,
  .settle = gltang_vm_exec_settle,
  // This build's digest (Makefile): core refuses an execution blob another
  // build wrote, before the restore hook reads a byte of it.
  .snapshot_identity = GLTANG_BUILD_ID,
);

static GLTANG_Result map_core_result(GRCORE_Result r) {
  switch (r) {
    case GRCORE_OK: return GLTANG_OK;
    case GRCORE_ERR_LIMIT: return GLTANG_ERR_LIMIT;
    case GRCORE_ERR_OOM: return GLTANG_ERR_OOM;
    default: return GLTANG_ERR_INVALID;
  }
}

GLTANG_Result gltang_execution_create(GRCORE_Context * context, GLTANG_Program * program, GLTANG_Execution ** out_execution) {
  if (!context || !program || !out_execution || !grcore_context_is_owner(context)) {
    return GLTANG_ERR_INVALID;
  }
  GRHEAP_Heap * heap = grheap_heap_get(context);
  if (!heap || grcore_context_slot(context, &gltang_execution_key)) {
    return GLTANG_ERR_INVALID;
  }
  const GRCORE_Allocator * allocator = grcore_context_allocator(context);
  GLTANG_Execution * exec = gcu_allocator_calloc(allocator, 1, sizeof(GLTANG_Execution));
  if (!exec) {
    return GLTANG_ERR_OOM;
  }
  exec->context = context;
  exec->heap = heap;
  exec->allocator = allocator;
  exec->root_count = GLTANG_ROOT_FIXED + program->global_count + program->constant_count;
  exec->roots = gcu_allocator_calloc(allocator, exec->root_count, sizeof(GLTANG_Value));
  exec->programs = gcu_allocator_calloc(allocator, 1, sizeof(GLTANG_ProgramEntry));
  if (!exec->roots || !exec->programs) {
    gcu_allocator_free(allocator, exec->roots);
    gcu_allocator_free(allocator, exec->programs);
    gcu_allocator_free(allocator, exec);
    return GLTANG_ERR_OOM;
  }
  exec->program = gltang_program_retain(program);
  exec->program_capacity = 1;
  exec->program_count = 1;
  // The main program is entry 0 and is retained once, by `program`.
  exec->programs[0].program = exec->program;
  exec->programs[0].constants = exec->roots + GLTANG_ROOT_FIXED + program->global_count;
  exec->main_act.program_index = 0;
  exec->main_act.globals = exec->roots + GLTANG_ROOT_FIXED;
  exec->main_act.name = NULL;
  gltang_vm_set_activation(exec, &exec->main_act);
  exec->run_base_act = &exec->main_act;
  exec->name = NULL;
  exec->error_limit = GLTANG_ERROR_LIMIT_DEFAULT;

  // The engine is registered once per context. A create that failed after
  // this point leaves it registered, so a second attempt finds it again.
  GRCORE_EngineId engine = 0;
  for (GRCORE_EngineId id = 1; id <= grcore_engine_count(context); ++id) {
    if (grcore_engine_descriptor(context, id) == &gltang_engine_descriptor) {
      engine = id;
    }
  }
  GLTANG_Result result = GLTANG_OK;
  if (!engine) {
    result = map_core_result(grcore_engine_register(context, &gltang_engine_descriptor, &engine));
  }
  bool root_added = false;
  if (result == GLTANG_OK) {
    exec->engine = engine;
    result = map_core_result(grcore_context_add_root_source(context, &root_source, exec));
    root_added = result == GLTANG_OK;
  }
  if (result == GLTANG_OK) {
    // The Out of memory value is made now, once, so that running out of
    // memory never has to allocate to say so.
    void * object;
    GLTANG_Status st = gltang_vm_alloc(exec, &gltang_type_error, sizeof(GLTANG_ErrorObject), &object);
    if (st != GLTANG_ST_OK) {
      result = st == GLTANG_ST_UNWIND ? GLTANG_ERR_LIMIT : GLTANG_ERR_OOM;
    }
    else {
      GLTANG_ErrorObject * error = object;
      error->kind = GLTANG_OBJ_ERROR;
      error->error_kind = GLTANG_ERROR_OUT_OF_MEMORY;
      error->flags = GLTANG_ERROR_FLAG_LOGGED;
      exec->roots[GLTANG_ROOT_OOM] = gltang_value_of(error);
    }
  }
  if (result == GLTANG_OK) {
    result = map_core_result(grcore_context_register(context, &gltang_execution_key, exec));
  }
  if (result != GLTANG_OK) {
    if (root_added) {
      grcore_context_remove_root_source(context, &root_source, exec);
    }
    exec->destroyed = true;  // the root source is already gone
    gcu_allocator_free(allocator, exec->roots);
    gcu_allocator_free(allocator, exec->programs);
    gltang_program_release(exec->program);
    gcu_allocator_free(allocator, exec);
    return result;
  }
  // The language layer as it is now: kept for the execution's life.
  exec->language = gltang_language_library();
#ifdef GLTANG_WITH_JIT
  // Last, and never a reason to refuse the execution: without the JIT's state
  // and its registration the threshold stays 0 and the interpreter runs alone.
  gltang_jit_attach(exec);
#endif
  *out_execution = exec;
  return GLTANG_OK;
}

void gltang_execution_destroy(GLTANG_Execution * execution) {
  if (execution && !execution->in_host) {
    release_parts(execution);
  }
}

/** A setter is refused once the run has started, and from inside a host function. */
static bool settable(const GLTANG_Execution * execution) {
  return execution && !execution->destroyed && !execution->in_host && execution->state == GLTANG_EXECUTION_NEW;
}

GLTANG_Result gltang_execution_set_libraries(GLTANG_Execution * execution, GLTANG_Library * library) {
  if (!settable(execution)) {
    return GLTANG_ERR_INVALID;
  }
  GLTANG_Library * attached = gltang_library_attach(library);
  gltang_library_release(execution->libraries);
  execution->libraries = attached;
  return GLTANG_OK;
}

GLTANG_Result gltang_execution_set_host_context(GLTANG_Execution * execution, void * context) {
  if (!settable(execution)) {
    return GLTANG_ERR_INVALID;
  }
  execution->host_context = context;
  return GLTANG_OK;
}

void * gltang_execution_host_context(const GLTANG_Execution * execution) {
  return execution && !execution->destroyed ? execution->host_context : NULL;
}

GRCORE_Context * gltang_call_context(const GLTANG_NativeCall * call) {
  return call && call->exec ? call->exec->context : NULL;
}

GRCORE_EngineId gltang_execution_engine(const GLTANG_Execution * execution) {
  return execution && !execution->destroyed ? execution->engine : 0;
}

GLTANG_Result gltang_execution_set_output_sink(GLTANG_Execution * execution, GLTANG_OutputSinkFn sink, void * user) {
  if (!settable(execution)) {
    return GLTANG_ERR_INVALID;
  }
  execution->sink = sink;
  execution->sink_user = user;
  return GLTANG_OK;
}

GLTANG_Result gltang_execution_set_name(GLTANG_Execution * execution, const char * name) {
  if (!settable(execution) || !name) {
    return GLTANG_ERR_INVALID;
  }
  size_t length = strlen(name);
  char * copy = gcu_allocator_malloc(execution->allocator, length + 1u);
  if (!copy) {
    return GLTANG_ERR_OOM;
  }
  memcpy(copy, name, length + 1u);
  gcu_allocator_free(execution->allocator, execution->name_storage);
  execution->name_storage = copy;
  execution->name = copy;
  return GLTANG_OK;
}

bool gltang_jit_built(void) {
#ifdef GLTANG_WITH_JIT
  return true;
#else
  return false;
#endif
}

GLTANG_Result gltang_execution_set_jit_threshold(GLTANG_Execution * execution, uint32_t threshold) {
#ifdef GLTANG_WITH_JIT
  if (!settable(execution)) {
    return GLTANG_ERR_INVALID;
  }
  if (threshold != 0 && !execution->jit) {
    // The attach at creation failed (memory, or a budget): try again, and say
    // so if it still cannot be done.
    gltang_jit_attach(execution);
    if (!execution->jit) {
      return GLTANG_ERR_OOM;
    }
  }
  execution->jit_threshold = threshold;
  return GLTANG_OK;
#else
  (void)execution;
  (void)threshold;
  return GLTANG_ERR_UNSUPPORTED;
#endif
}

GLTANG_Result gltang_execution_jit_stats(const GLTANG_Execution * execution, GLTANG_JitStats * out_stats) {
  if (!execution || !out_stats) {
    return GLTANG_ERR_INVALID;
  }
#ifdef GLTANG_WITH_JIT
  *out_stats = execution->jit_stats;
#else
  memset(out_stats, 0, sizeof(*out_stats));
#endif
  return GLTANG_OK;
}

GLTANG_ExecutionState gltang_execution_state(const GLTANG_Execution * execution) {
  return execution ? execution->state : GLTANG_EXECUTION_NEW;
}

uint64_t gltang_execution_unwound_frames(const GLTANG_Execution * execution) {
  return execution ? execution->frames_unwound : 0;
}

// ---------------------------------------------------------------------------
// The result and the output
// ---------------------------------------------------------------------------

static GLTANG_Value result_of(const GLTANG_Execution * execution) {
  if (!execution || execution->destroyed || !execution->roots) {
    return GLTANG_V_NULL;
  }
  return execution->main_act.result;
}

GLTANG_ValueKind gltang_execution_result_kind(const GLTANG_Execution * execution) {
  return gltang_vm_kind(result_of(execution));
}

bool gltang_execution_result_bool(const GLTANG_Execution * execution) {
  return result_of(execution) == GLTANG_V_TRUE;
}

int64_t gltang_execution_result_integer(const GLTANG_Execution * execution) {
  GLTANG_Value v = result_of(execution);
  return gltang_vm_kind(v) == GLTANG_KIND_INTEGER ? gltang_vm_int(v) : 0;
}

double gltang_execution_result_float(const GLTANG_Execution * execution) {
  GLTANG_Value v = result_of(execution);
  return gltang_vm_kind(v) == GLTANG_KIND_FLOAT ? gltang_vm_float(v) : 0.0;
}

const char * gltang_execution_result_text(const GLTANG_Execution * execution, size_t * out_length) {
  GLTANG_Value v = result_of(execution);
  if (gltang_v_is_kind(v, GLTANG_OBJ_STRING)) {
    if (out_length) {
      *out_length = (size_t)gltang_vm_string(v)->byte_length;
    }
    return gltang_string_bytes(gltang_vm_string(v));
  }
  if (gltang_vm_is_error(v)) {
    const char * message = gltang_error_kind_message(gltang_vm_error_kind(v));
    if (out_length) {
      *out_length = strlen(message);
    }
    return message;
  }
  if (gltang_vm_kind(v) == GLTANG_KIND_LIBRARY) {
    const char * name = gltang_library_name(((const GLTANG_LibraryObject *)gltang_object(v))->library);
    if (!name) {
      name = "";
    }
    if (out_length) {
      *out_length = strlen(name);
    }
    return name;
  }
  return NULL;
}

size_t gltang_execution_result_size(const GLTANG_Execution * execution) {
  GLTANG_Value v = result_of(execution);
  switch (gltang_vm_kind(v)) {
    case GLTANG_KIND_ARRAY: return (size_t)gltang_vm_array(v)->length;
    case GLTANG_KIND_MAP: return (size_t)gltang_vm_map(v)->count;
    case GLTANG_KIND_STRING: return (size_t)gltang_vm_string(v)->grapheme_length;
    case GLTANG_KIND_CUSTOM: return 0;  // its type has no size to give yet (story 6)
    default: return 0;
  }
}

GLTANG_Result gltang_execution_result_describe(const GLTANG_Execution * execution, char ** out_text, size_t * out_length) {
  if (!execution || !out_text) {
    return GLTANG_ERR_INVALID;
  }
  GLTANG_Value v = result_of(execution);
  GLTANG_Sink sink;
  // Two passes: the first measures, the second fills.
  gltang_sink_init_buffer(&sink, NULL, 0);
  sink.exec = (GLTANG_Execution *)(uintptr_t)execution;
  bool too_deep = false;
  (void)gltang_vm_render(&sink, v, GLTANG_RENDER_ELEMENT, 0, &too_deep);
  size_t needed = sink.needed;
  char * buffer = gcu_malloc(needed + 1u);
  if (!buffer) {
    return GLTANG_ERR_OOM;
  }
  gltang_sink_init_buffer(&sink, buffer, needed + 1u);
  sink.exec = (GLTANG_Execution *)(uintptr_t)execution;
  too_deep = false;
  (void)gltang_vm_render(&sink, v, GLTANG_RENDER_ELEMENT, 0, &too_deep);
  *out_text = buffer;
  if (out_length) {
    *out_length = needed;
  }
  return GLTANG_OK;
}

bool gltang_execution_result_error(const GLTANG_Execution * execution, GLTANG_ErrorKind * out_kind, GLTANG_ErrorOrigin * out_origin) {
  GLTANG_Value v = result_of(execution);
  if (!gltang_vm_is_error(v)) {
    return false;
  }
  const GLTANG_ErrorObject * error = gltang_object(v);
  if (out_kind) {
    *out_kind = (GLTANG_ErrorKind)error->error_kind;
  }
  if (out_origin) {
    const GLTANG_Program * program = execution->destroyed ? NULL : gltang_exec_program(execution, error->program);
    out_origin->file = program ? program->file : NULL;
    out_origin->function = error->function;
    out_origin->offset = error->offset;
    int line = 0;
    if (program && gltang_program_locate(program, error->function, error->offset, &line) != GLTANG_OK) {
      line = 0;
    }
    out_origin->line = line;
  }
  return true;
}

static void fill_item(GLTANG_Value v, GLTANG_ResultItem * out) {
  memset(out, 0, sizeof(*out));
  out->kind = gltang_vm_kind(v);
  out->boolean = v == GLTANG_V_TRUE;
  switch (out->kind) {
    case GLTANG_KIND_INTEGER: out->integer = gltang_vm_int(v); break;
    case GLTANG_KIND_FLOAT: out->number = gltang_vm_float(v); break;
    case GLTANG_KIND_STRING:
      out->text = gltang_string_bytes(gltang_vm_string(v));
      out->length = (size_t)gltang_vm_string(v)->byte_length;
      out->size = (size_t)gltang_vm_string(v)->grapheme_length;
      break;
    case GLTANG_KIND_ARRAY: out->size = (size_t)gltang_vm_array(v)->length; break;
    case GLTANG_KIND_MAP: out->size = (size_t)gltang_vm_map(v)->count; break;
    case GLTANG_KIND_ERROR:
      out->error = gltang_vm_error_kind(v);
      out->text = gltang_error_kind_message(out->error);
      out->length = strlen(out->text);
      break;
    case GLTANG_KIND_LIBRARY:
      out->text = gltang_library_name(((const GLTANG_LibraryObject *)gltang_object(v))->library);
      out->length = out->text ? strlen(out->text) : 0;
      break;
    case GLTANG_KIND_CUSTOM:
      // The kind only: a host reads an instance through a callback's handles.
      break;
    default: break;
  }
}

bool gltang_execution_result_element(const GLTANG_Execution * execution, size_t index, GLTANG_ResultItem * out_item) {
  GLTANG_Value v = result_of(execution);
  if (!out_item || !gltang_v_is_kind(v, GLTANG_OBJ_ARRAY) || index >= gltang_vm_array(v)->length) {
    return false;
  }
  fill_item(gltang_vm_array(v)->store.typed->slots[index], out_item);
  return true;
}

bool gltang_execution_result_member(const GLTANG_Execution * execution, const char * key, GLTANG_ResultItem * out_item) {
  GLTANG_Value v = result_of(execution);
  if (!out_item || !key || !gltang_v_is_kind(v, GLTANG_OBJ_MAP)) {
    return false;
  }
  bool found;
  GLTANG_Value member = gltang_vm_map_get(v, key, strlen(key), &found);
  if (!found) {
    return false;
  }
  fill_item(member, out_item);
  return true;
}

const char * gltang_execution_output_raw(const GLTANG_Execution * execution, size_t * out_length) {
  if (!execution || execution->destroyed || !execution->main_act.out.bytes) {
    if (out_length) {
      *out_length = 0;
    }
    return "";
  }
  if (out_length) {
    *out_length = execution->main_act.out.length;
  }
  return execution->main_act.out.bytes;
}

GLTANG_Result gltang_execution_output_render(const GLTANG_Execution * execution, char ** out_text, size_t * out_length) {
  if (!execution || !out_text) {
    return GLTANG_ERR_INVALID;
  }
  char * rendered;
  size_t length;
  if (execution->destroyed || !execution->main_act.out.bytes) {
    rendered = gcu_malloc(1);
    if (!rendered) {
      return GLTANG_ERR_OOM;
    }
    rendered[0] = '\0';
    length = 0;
  }
  else if (!gltang_vm_render_segments(execution->main_act.out.bytes, execution->main_act.out.length, execution->main_act.out.segments, execution->main_act.out.segment_count, &rendered, &length)) {
    return GLTANG_ERR_OOM;
  }
  *out_text = rendered;
  if (out_length) {
    *out_length = length;
  }
  return GLTANG_OK;
}

void gltang_buffer_free(void * buffer) {
  gcu_free(buffer);
}

#ifndef GLTANG_WITH_JIT
// The tests' switches over compiled calls (src/jit/jit.c): a build without the JIT
// has nothing to switch, and the harness that sets them for every execution it
// makes still links.
void gltang_vm_set_jit_test_switches_unchecked(GLTANG_Execution * execution, bool calls_off, bool fail_rebuild, bool gc_at_push) {
  (void)execution;
  (void)calls_off;
  (void)fail_rebuild;
  (void)gc_at_push;
}

// The same for the switches over native calls (src/jit/jit.c): the shared wrapper's
// collection is the engine's, so it stays; the compiled half has nothing to switch.
void gltang_vm_set_native_switches_unchecked(GLTANG_Execution * execution, bool natives_off, bool gc_seam) {
  (void)natives_off;
  if (execution) {
    execution->native_gc_seam = gc_seam;
  }
}

void gltang_vm_set_jit_ic_off_unchecked(GLTANG_Execution * execution, bool off) {
  (void)execution;
  (void)off;
}
#endif
