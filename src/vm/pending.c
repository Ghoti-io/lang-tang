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
 * Guest calls from host callbacks (AD-23, type.h), over runtime-core's call
 * request and continuation record.
 *
 * A callback that asks for a guest call (::gltang_call_guest) makes core's
 * request and returns, and its bracket closes: no scope, handle, pin, text
 * pointer, native-depth unit or activation record of it stays. The engine then
 * takes the request, which pushes core's record on the guest stack above the
 * frame whose instruction called the callback, and pushes the callee above it.
 * The record holds the callback id, the continuation's index, the dispatch step
 * and the saved values (vm_internal.h, GLTANG_SAVED_*); the collector, a pause,
 * a resume on any thread, a snapshot and an unwind find it with no C state,
 * because there is none.
 *
 * The callee's frame is the one `deliver_frame` names: when it returns, the
 * interpreter delivers the value to the record, copies the record into the
 * execution, pops it (gltang_vm_continuation_deliver) and runs the instruction
 * again. The operation replays its earlier dispatch steps as declines and calls
 * the continuation at the step the record held (custom.c, libvalue.c), so every
 * host hook runs once per logical operation.
 */

#include <ghoti.io/lang-tang/macros.h>

#include "test_hooks.h"
#include "vm_internal.h"

#include <string.h>

GRCORE_Result gltang_vm_request_make(GLTANG_NativeCall * call, GLTANG_Value callee, const GLTANG_Value * args, size_t argc, uint32_t continuation, GLTANG_Value state) {
  GLTANG_Execution * exec = call->exec;
  const bool native = call->owner_kind == 2u;
  uint64_t saved[GLTANG_SAVED_FIXED + GLTANG_CHAIN_OPERANDS_MAX];
  saved[GLTANG_SAVED_STATE] = state;
  saved[GLTANG_SAVED_OWNER] = call->self;
  saved[GLTANG_SAVED_DELIVER] = gltang_v_from_small_int((int64_t)exec->deliver_frame);
  size_t count = GLTANG_SAVED_FIXED;
  uint64_t id = native ? (uint64_t)GLTANG_TYPE_OP_COUNT : call->op;
  if (exec->suspend_mode == 2u) {
    // The call being continued is run again when this one's value is delivered: its callee
    // (the native's value is `self`, an instance is its first operand) and arguments.
    id |= GLTANG_CALLBACK_CHAINED;
    if (native) {
      saved[count++] = call->self;
    }
    for (size_t i = 0; i < call->argc; ++i) {
      saved[count++] = call->args[i];
    }
  }
  const GRCORE_CallRequest request = {
    .callee_engine = exec->engine, .callee = callee, .args = args, .arg_count = argc,
    .callback = id, .continuation = continuation, .saved = saved, .saved_count = count,
  };
  return grcore_call_request(grcore_context_stack(exec->context), &request);
}

void gltang_vm_request_drop(GLTANG_Execution * exec) {
  GRCORE_Stack * stack = grcore_context_stack(exec->context);
  if (grcore_call_request_pending(stack)) {
    (void)grcore_call_request_drop(stack);
  }
}

bool gltang_vm_request_take(GLTANG_Execution * exec, uint32_t step, GLTANG_Value * callee_and_args, size_t * argc, GLTANG_Value * failed) {
  GRCORE_Context * context = exec->context;
  GRCORE_Stack * stack = grcore_context_stack(context);
  if (exec->test_fail_pending_at != 0 && ++exec->test_pending_made == exec->test_fail_pending_at) {
    // The tests' seam, gltang_vm_test_fail_pending_at: this record is refused as exhausted memory refuses one.
    (void)grcore_call_request_drop(stack);
    *failed = exec->roots[GLTANG_ROOT_OOM];
    return false;
  }
  // The record is a frame, and counts a level of guest depth as any frame does.
  if (grcore_context_depth(context, GRCORE_DEPTH_GUEST) >= grcore_context_guest_depth(context)) {
    (void)grcore_call_request_drop(stack);
    *failed = gltang_vm_make_error(exec, GLTANG_ERROR_RECURSION_LIMIT);
    return false;
  }
  GRCORE_CallTarget target = {0};
  GRCORE_FrameRef record;
  GRCORE_Result taken = grcore_call_request_peek(stack, &target);
  if (taken == GRCORE_OK) {
    callee_and_args[0] = target.callee;
    *argc = target.arg_count;
    taken = grcore_call_request_take(stack, step, &callee_and_args[1], GLTANG_GUEST_CALL_ARGS_MAX, &record);
  }
  if (taken != GRCORE_OK) {
    gltang_vm_request_drop(exec);
    // As a callee's frame that cannot be pushed: the memory budget's refusal goes through its poll.
    *failed = taken == GRCORE_ERR_LIMIT && GLTANG_NATIVE_POLL(exec, CALL_REFUSED, 0) != GLTANG_ST_OK ? GLTANG_V_UNWIND : exec->roots[GLTANG_ROOT_OOM];
    return false;
  }
  return true;
}

bool gltang_vm_request_suspend(GLTANG_Execution * exec, uint32_t step, GLTANG_Value * failed) {
  // The frame waits inside this step until the value is delivered (and the record takes its identity).
  const bool waiting = gltang_vm_callback_wait(exec, step);
  size_t argc = 0;
  // Straight into the roots the interpreter starts the callee from: nothing to copy, and no GC point after.
  if (!gltang_vm_request_take(exec, step, exec->callee, &argc, failed)) {
    if (waiting) {
      gltang_vm_callback_unmark(exec);
    }
    return false;
  }
  exec->callee_count = (uint32_t)argc + 1u;
  ++exec->handles->suspensions;
  exec->request_made = true;
  return true;
}

bool gltang_vm_request_call_nested(GLTANG_Execution * exec, uint32_t step, GLTANG_Value * value) {
  GRCORE_Stack * stack = grcore_context_stack(exec->context);
  const bool waiting = gltang_vm_callback_wait(exec, step);
  GLTANG_Value callee_and_args[GLTANG_CHAIN_OPERANDS_MAX];
  size_t argc = 0;
  if (!gltang_vm_request_take(exec, step, callee_and_args, &argc, value)) {
    if (waiting) {
      gltang_vm_callback_unmark(exec);
    }
    return false;
  }
  const size_t frames = grcore_stack_frame_count(stack);
  // Copies the arguments before anything can collect, so the unrooted words are enough.
  GLTANG_Value answer = gltang_vm_call_guest(exec, callee_and_args[0], argc, &callee_and_args[1]);
  if (answer == GLTANG_V_UNWIND) {
    // The record goes with the run's unwind, but an activation record under it can only be left without it.
    if (grcore_stack_frame_count(stack) == frames && gltang_vm_frame_is_record(stack, grcore_stack_top(stack))) {
      grcore_stack_pop(stack);
    }
    *value = answer;
    return false;
  }
  bool chained;
  gltang_vm_continuation_deliver(exec, answer, &chained);
  return true;
}

void gltang_vm_continuation_deliver(GLTANG_Execution * exec, GLTANG_Value result, bool * chained) {
  GRCORE_Stack * stack = grcore_context_stack(exec->context);
  GRCORE_Continuation read;
  uint64_t values[GLTANG_SAVED_FIXED + GLTANG_CHAIN_OPERANDS_MAX];
  *chained = false;
  memset(&exec->resume, 0, sizeof(exec->resume));
  // Delivers, reads and pops the record on top. What was copied out are roots from `resume_active` on
  // (execution.c), with no GC point between.
  if (grcore_continuation_finish(stack, GRCORE_CALLEE_RETURNED, result, &read, values,
          GLTANG_SAVED_FIXED + GLTANG_CHAIN_OPERANDS_MAX, NULL) != GRCORE_OK) {
    return;  // not reached: a value is delivered to a record on top, once
  }
  GLTANG_Resumption * resume = &exec->resume;
  *chained = (read.callback & GLTANG_CALLBACK_CHAINED) != 0;
  resume->op = (uint8_t)(read.callback & GLTANG_CALLBACK_OP_MASK);
  resume->step = read.step;
  resume->continuation = (uint32_t)read.continuation;
  resume->result = read.delivered;
  // The counts are a restored image's to lie about: read no more than was copied.
  const size_t count = read.value_count < GLTANG_SAVED_FIXED + GLTANG_CHAIN_OPERANDS_MAX
    ? read.value_count : GLTANG_SAVED_FIXED + GLTANG_CHAIN_OPERANDS_MAX;
  if (count >= GLTANG_SAVED_FIXED) {
    resume->state = values[GLTANG_SAVED_STATE];
    resume->owner = values[GLTANG_SAVED_OWNER];
    exec->deliver_frame = (size_t)gltang_v_small_int(values[GLTANG_SAVED_DELIVER]);
    resume->operand_count = (uint32_t)(count - GLTANG_SAVED_FIXED);
    memcpy(resume->operands, &values[GLTANG_SAVED_FIXED], (count - GLTANG_SAVED_FIXED) * sizeof(uint64_t));
  }
  else {
    exec->deliver_frame = 0;
  }
  exec->resume_active = true;
}

void gltang_vm_continuation_unconsumed(GLTANG_Execution * exec) {
  // The value was delivered (resume_active) and no continuation took it: nothing is left to
  // continue, and the frame leaves the continuation core's resume entered it in.
  exec->resume_active = false;
  gltang_vm_callback_unmark(exec);
}

void gltang_vm_continuation_reset(GLTANG_Execution * exec) {
  exec->resume_active = false;
  exec->request_made = false;
  exec->callee_count = 0;
  gltang_vm_request_drop(exec);
}

size_t gltang_vm_continuation_callee_frame(const GLTANG_Execution * exec) {
  const GRCORE_Stack * stack = grcore_context_stack(exec->context);
  size_t above = 0;
  for (GRCORE_FrameRef frame = grcore_stack_top(stack); frame.offset; frame = grcore_stack_caller(stack, frame)) {
    if (gltang_vm_frame_is_record(stack, frame)) {
      return above;
    }
    above = frame.offset;
  }
  return 0;
}

/*
 * For the tests only: how many records are on the guest stack, and how many requests were run nested and suspended.
 * Declared in vm/test_hooks.h.
 */
uint64_t gltang_vm_test_pending_depth(const GLTANG_Execution * execution) {
  if (!execution) {
    return 0;
  }
  const GRCORE_Stack * stack = grcore_context_stack(execution->context);
  uint64_t count = 0;
  for (GRCORE_FrameRef frame = grcore_stack_top(stack); frame.offset; frame = grcore_stack_caller(stack, frame)) {
    count += gltang_vm_frame_is_record(stack, frame);
  }
  return count;
}

void gltang_vm_test_fail_pending_at(GLTANG_Execution * execution, uint32_t at) {
  if (execution) {
    execution->test_fail_pending_at = at;
    execution->test_pending_made = 0;
  }
}

void gltang_vm_test_set_request_made(GLTANG_Execution * execution, bool made) {
  execution->request_made = made;
}

uint64_t gltang_vm_test_replayed_copies(const GLTANG_Execution * execution) {
  const GLTANG_HandleState * hs = execution ? execution->handles : NULL;
  return hs ? hs->replayed_copies : 0;
}

void gltang_vm_test_request_counts(const GLTANG_Execution * execution, uint64_t * nested, uint64_t * suspended) {
  const GLTANG_HandleState * hs = execution ? execution->handles : NULL;
  if (nested) {
    *nested = hs ? hs->nested_requests : 0;
  }
  if (suspended) {
    *suspended = hs ? hs->suspensions : 0;
  }
}
