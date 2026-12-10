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
 * @file execution.h
 * @stability free
 *
 * Running a program: an execution, its entry function, its result and its
 * output.
 *
 * A host makes the group, the options, the context and the heap with
 * runtime-core and runtime-heap, creates an execution here for that context
 * and program, and calls ::grcore_run with ::gltang_execution_entry itself.
 * Everything the interpreter needs to continue lives in the context's guest
 * stack (function, program counter, locals and operand stack in each frame),
 * so a pause saves nothing outside it: ::grcore_resume calls the same entry
 * again, on this thread or another, and the run carries on.
 *
 * What the host gives the program is in library.h (`math`, `random`, values,
 * native functions and templates, attached with ::gltang_execution_set_libraries
 * or ::gltang_program_set_libraries). Its random numbers come from the seed of
 * its context, which is a draw of the group's master seed (::grcore_group_seed).
 * The setters here are refused with ::GLTANG_ERR_INVALID once the
 * execution has started, and from inside a host function (a native function or
 * a factory): see library.h for that contract.
 *
 * Threads: an execution belongs to its context. Call it from the thread that
 * owns the context, and let it migrate with the context
 * (::grcore_context_release and ::grcore_context_acquire).
 */

#ifndef GHOTI_IO_GLTANG_EXECUTION_H
#define GHOTI_IO_GLTANG_EXECUTION_H

#include <ghoti.io/lang-tang/macros.h>

#include <ghoti.io/lang-tang/core.h>
#include <ghoti.io/lang-tang/library.h>
#include <ghoti.io/lang-tang/program.h>
#include <ghoti.io/lang-tang/type.h>
#include <ghoti.io/lang-tang/value.h>
#include <ghoti.io/runtime-core/a/engine.h>
#include <ghoti.io/runtime-core/b/context.h>
#include <ghoti.io/runtime-core/b/run.h>
#include <ghoti.io/runtime-core/b/snapshot.h>

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/** @brief A program running in a context. Opaque; owned by its context. */
typedef struct GLTANG_Execution GLTANG_Execution;

/** @brief Where an execution is. */
typedef enum {
  GLTANG_EXECUTION_NEW = 0,   ///< Not started.
  GLTANG_EXECUTION_RUNNING,   ///< Inside ::grcore_run or ::grcore_resume.
  GLTANG_EXECUTION_PAUSED,    ///< A poll paused it; ::grcore_resume continues.
  GLTANG_EXECUTION_FINISHED,  ///< The program ran to its end.
  GLTANG_EXECUTION_UNWOUND    ///< A poll unwound it; the frames are gone.
} GLTANG_ExecutionState;

/**
 * @brief Creates the execution of `program` in `context`.
 *
 * Registers the engine descriptor `lang-tang` with the context (which creates
 * the guest stack), the execution's root source, and the execution itself as
 * the context's keyed state, so a context has at most one. The heap must
 * already exist (::grheap_heap_create). The execution takes a reference to the
 * program. Everything it allocates is charged to the context.
 *
 * It lives as long as the context: destroying the context frees it.
 *
 * @param context The context, parked, owned by the caller, with a heap.
 * @param program The program.
 * @param out_execution Receives the execution. Written only on success.
 * @return ::GLTANG_OK; ::GLTANG_ERR_INVALID for a NULL argument, a context
 *   with no heap, or one that already has an execution; ::GLTANG_ERR_LIMIT when
 *   the context's memory budget refuses an allocation; ::GLTANG_ERR_OOM. A
 *   refusal leaves the context as it was.
 */
GLTANG_API GLTANG_Result gltang_execution_create(GRCORE_Context * context,
    GLTANG_Program * program, GLTANG_Execution ** out_execution);

/**
 * @brief The entry function to give ::grcore_run.
 *
 * `state` is the execution. Runs the program until it finishes, pauses at a
 * poll (function entry or a loop back-edge) or is unwound. Call it only
 * through ::grcore_run and ::grcore_resume.
 *
 * @param context The context ::grcore_run was given.
 * @param state The execution.
 * @return The step the run ended with.
 */
GLTANG_API GRCORE_Step gltang_execution_entry(
    GRCORE_Context * context, void * state);

/**
 * @brief Ends the execution early: releases the program, the output and the
 *   execution's roots.
 *
 * Optional: destroying the context does the same. After it every accessor
 * answers as for a program that never ran, and the context cannot take another
 * execution.
 *
 * @param execution The execution, or NULL (ignored). The context must not be
 *   running. Called from inside a host callback (a native function or a
 *   factory) it does nothing.
 */
GLTANG_API void gltang_execution_destroy(GLTANG_Execution * execution);

/**
 * @brief Attaches the execution's libraries: the first layer of every `use`
 *   (language reference, section 9.1), ahead of the program's and the built-ins.
 *
 * This is how a host injects a context: one compiled program, many executions,
 * each with its own `user` library. The library is sealed and retained; a
 * second call replaces the first.
 *
 * @param execution The execution.
 * @param library The library, or NULL for none.
 * @return ::GLTANG_OK; ::GLTANG_ERR_INVALID for a NULL execution, one that has
 *   started, or a call from inside a host function.
 */
GLTANG_API GLTANG_Result gltang_execution_set_libraries(
    GLTANG_Execution * execution, GLTANG_Library * library);

/**
 * @brief Names the main program for the error list (the template an error
 *   belongs to when no template call is above it).
 *
 * The default is the program's file name, and `main` for a program with no file
 * name. Copied.
 *
 * @param execution The execution.
 * @param name The name.
 * @return As ::gltang_execution_set_libraries; ::GLTANG_ERR_OOM.
 */
GLTANG_API GLTANG_Result gltang_execution_set_name(
    GLTANG_Execution * execution, const char * name);

/**
 * @brief How an error came to be in the error list.
 */
typedef enum {
  GLTANG_ERROR_HOW_PRINTED = 0,     ///< `print` of an error, which renders as nothing.
  GLTANG_ERROR_HOW_DISCARDED,       ///< An expression statement whose value was an error that nothing holds.
  GLTANG_ERROR_HOW_TEMPLATE_RESULT, ///< The final value of a called template was an error.
  GLTANG_ERROR_HOW_SCOPE_LIMIT,     ///< A template call was stopped by its budget scope.
  GLTANG_ERROR_HOW_CREATED          ///< Logged when created: the host's switch, or the halt option.
} GLTANG_ErrorHow;

/**
 * @brief One entry of the error list.
 *
 * `template_name` is the template the error came from: the main program's name
 * (::gltang_execution_set_name), or the name a template is registered under. The
 * chain of template calls above it is read with ::gltang_execution_error_chain.
 * `file`, `line`, `function` and `offset` are the origin the error carried from
 * where it was created (for a scope limit, where the stopped template was
 * when it was stopped). The strings are owned by the execution and valid until it
 * is destroyed.
 */
typedef struct GLTANG_ErrorEntry {
  GLTANG_ErrorKind kind;        ///< Which error.
  const char * message;         ///< Its text (`Divide by zero`).
  GLTANG_ErrorHow how;          ///< How it got into the list.
  const char * template_name;   ///< The template it came from.
  const char * file;            ///< The origin's file.
  int line;                     ///< The origin's 1-based line; 0 if unknown.
  uint64_t function;            ///< The origin's function index in that program.
  uint64_t offset;              ///< The origin's bytecode offset.
  size_t chain_count;           ///< How many template calls are above it.
} GLTANG_ErrorEntry;

/** @brief One template call above an error: the template, and where in it the call was made. */
typedef struct GLTANG_ErrorLink {
  const char * template_name;   ///< The calling template.
  const char * file;            ///< Its file.
  int line;                     ///< The line of the call.
} GLTANG_ErrorLink;

/**
 * @brief Logs every error value at creation, instead of only the swallowed ones.
 *
 * Errors stay values; the error list (CAP-1) records an error when it is
 * swallowed: printed (and so rendered as nothing), discarded by an expression
 * statement, lost as the final value of a called template, or, for a template
 * call, stopped by its budget scope. With this switch on, every error is entered
 * the moment it is created, as ::GLTANG_ERROR_HOW_CREATED, and the swallow rules
 * add nothing for it. An error is entered at most once.
 *
 * @param execution The execution.
 * @param enabled Whether to log at creation.
 * @return As ::gltang_execution_set_libraries.
 */
GLTANG_API GLTANG_Result gltang_execution_set_log_all_errors(
    GLTANG_Execution * execution, bool enabled);

/**
 * @brief Ends the run at the first error value that is created.
 *
 * The `Limit Exceeded` value of a template call stopped by its scope is not
 * created by an operation: it is entered as ::GLTANG_ERROR_HOW_SCOPE_LIMIT and
 * is subject to neither this option nor ::gltang_execution_set_log_all_errors.
 *
 * The error is entered in the list (as ::GLTANG_ERROR_HOW_CREATED), the run
 * unwinds, and ::grcore_run or ::grcore_resume returns ::GRCORE_ERR_GUEST with
 * the execution ::GLTANG_EXECUTION_UNWOUND. Nothing is printed after the error.
 * It is a request through runtime-core's poll, so a template call's budget scope
 * does not catch it: guest code cannot catch it (AD-5).
 *
 * @param execution The execution.
 * @param enabled Whether to halt.
 * @return As ::gltang_execution_set_libraries; ::GLTANG_ERR_OOM.
 */
GLTANG_API GLTANG_Result gltang_execution_set_halt_on_error(
    GLTANG_Execution * execution, bool enabled);

/**
 * @brief Asks the execution to poll at the start of every statement.
 *
 * Off by default, and then a statement boundary (the `LINE` instruction) does
 * nothing: polls, fuel, pause locations and frame traces are exactly what they
 * are without the instruction. On, each boundary is a poll like a function
 * entry or a loop back-edge, which is what a debugger needs for a breakpoint
 * on a line or a single step. The instruction costs no fuel either way, so the
 * fuel a program is charged does not depend on this option. The engine never
 * asks whether a debugger is attached (AD-2); the host that attaches one turns
 * this on.
 *
 * @param execution The execution.
 * @param enabled Whether statements poll.
 * @return As ::gltang_execution_set_libraries.
 */
GLTANG_API GLTANG_Result gltang_execution_set_statement_polls(
    GLTANG_Execution * execution, bool enabled);

/**
 * @brief The default threshold of ::gltang_execution_set_jit_threshold: the
 *   number of polls a function makes before it tiers up.
 *
 * A compile-time constant; a build that wants another value defines it first.
 */
#ifndef GLTANG_JIT_DEFAULT_THRESHOLD
#define GLTANG_JIT_DEFAULT_THRESHOLD 200u
#endif

/**
 * @brief What the baseline JIT has done for one execution, as plain counters.
 *
 * All zero in a build without the JIT (::gltang_jit_built is false), and for
 * an execution that has not tiered anything up.
 */
typedef struct GLTANG_JitStats {
  uint64_t functions_compiled;  ///< Functions compiled to machine code.
  uint64_t compile_failures;    ///< Compiles that failed (memory, a limit, an unsupported shape); each marks the function never-compile.
  uint64_t functions_discarded; ///< Compiled functions thrown away after eight deoptimizations, never compiled again.
  uint64_t entries;             ///< Entries into compiled code.
  uint64_t returns;             ///< Compiled calls that returned to the interpreter's caller frame.
  uint64_t deopts;              ///< Exits from compiled code to the interpreter at an operation (a failed guard or an operation compiled code leaves to the interpreter).
  uint64_t refused_pauses;      ///< Polls inside compiled code that paused the run.
  uint64_t refused_unwinds;     ///< Polls inside compiled code that unwound the run.
  uint64_t slow_polls;          ///< Polls inside compiled code that took the slow path (a request was pending).
  // Calls between compiled functions (spec-runtime-calls, AD-28). A call site is
  // a call through the callee's entry slot, behind a guard on the callee value.
  uint64_t calls;               ///< Calls made from compiled code to compiled code (a guest frame pushed by the push hook).
  uint64_t call_exits_remembered;   ///< Exits at a call site whose callee cannot be compiled (remembered: later ones cost one compare and no hook).
  uint64_t call_exits_push_refused; ///< Exits at a call site because the push was refused (guest depth, memory); the interpreter then makes the call.
  uint64_t call_exits_callee_guard; ///< Exits at a call site because the callee value was not the function the site names.
  uint64_t call_exits_native_stack; ///< Exits at a call site because the native stack would have run out.
  uint64_t compile_at_call;     ///< Callees compiled by the compile hook, at their first call from compiled code.
  uint64_t compile_hook_calls;  ///< Times a call site found an empty slot and asked the compile hook (a callee that cannot be compiled asks once: its slot is then refused).
  uint64_t deepest_chain;       ///< The most compiled calls open at once.
  uint64_t hook_argument_errors; ///< Hooks handed arguments they refuse (a token that names no function, a wrong count, a flag that is not 0). Zero in any correct run.
  uint64_t rebuild_failures;    ///< Chain deoptimizations whose rebuild was refused (the run then ends unwound, never continued).
  uint64_t last_exit_cause;     ///< The cause of the last exit from compiled code: 0 a guard or a call exit, 1 a pause, 2 an unwind, or the deopt hook's code after a refused rebuild.
  uint64_t code_bytes_mapped;   ///< Bytes of executable pages mapped for compiled code (whole pages), summed over every compile. They are charged to the group's meter, not to the context's memory budget: the executable pages are the engine's, not the program's.
  // Library calls (spec-runtime-calls story 9, CAP-7): a call of a library native
  // and the load of a library member are compiled as calls to the engine's own
  // operations, with no exit, through the wrapper the interpreter uses.
  uint64_t native_calls;        ///< Calls of a library native made from compiled code (through the shared wrapper).
  uint64_t member_loads;        ///< Loads of a library member (`use` and `.name`) made from compiled code.
  uint64_t native_call_exits_guard; ///< Exits at a library call site because the callee value was not the native the site names (counts toward the discard limit).
  uint64_t native_exits_stack;  ///< Exits before a library call or member load because the native stack would have run out (not counted toward the discard limit).
  uint64_t native_status_deopts; ///< Exits after a native asked compiled code to leave (the interpreter goes on after the call).
  uint64_t native_status_unwinds; ///< Exits after a native or a member load reported that the run is unwinding.
  uint64_t native_enters_refused; ///< Calls of a library native from compiled code whose activation record the native-depth or memory budget refused (the call's value is the error; the interpreter's call is refused the same).
  uint64_t native_sites_unsupported; ///< Library call and member load sites left as exits because natives cannot be called from compiled code here (a backend that refuses them, or no table).
  uint64_t depth_handback_failures; ///< Native-depth units a native call lent back from the open compiled-code records that the budget then refused to take again. Zero in any correct run.
  // Floats carried raw (spec-runtime-float story 6, AD-27). Compiled code holds a
  // float constant as a raw double and boxes it only when a frame is rebuilt, from
  // boxes made ahead of time.
  uint64_t values_boxed;        ///< Raw floats converted into a float box by a rebuild: one per live raw value at each rebuild, never more.
  uint64_t box_pool_made;       ///< Float boxes made ahead of time for the pool (heap allocations, charged to the guest's memory budget).
  uint64_t reservation_refusals; ///< Entries and compiled calls refused because the reservation could not be extended (the interpreter runs the function, or makes the call).
  uint64_t box_pool_refusals;   ///< The same because the pool could not be topped up (the memory budget or the system refused the boxes).
  uint64_t conversion_errors;   ///< Conversions asked of a representation the engine does not convert, or with an empty pool. Zero in any correct run.
  uint64_t reservation_peak;    ///< The most cells the reservation has held at once.
  uint64_t extension_lookups;   ///< Compiled calls whose push looked the callee's raw floats up (only once some compiled function holds any). Zero across a program with no float in compiled code.
  uint64_t extension_mismatches; ///< Pops that found a record at their depth made for another function and gave nothing back (zero in any correct run).
  uint64_t extension_records;   ///< Extensions of the reservation recorded (each entry or call whose callee holds raw floats). Zero across a program with no float in compiled code.
  // Appended after the fields above, which keep their offsets (the exit rule of 2026-10-12).
  uint64_t exits_expected;      ///< Exits from compiled code that only box a raw float for its consumer (a return, a print, a global store, a call argument, a cast to string, an instruction compiled code does not do). Designed, so not counted toward the discard limit.
  uint64_t exits_counted;       ///< Exits of a kind that counts toward a function's discard limit (a failed guard, an unconditional exit that is not the boxing of a raw float, a callee-value guard), whether or not the function was still compiled to be charged. With no rebuild failure, `deopts` is `exits_expected` + `exits_counted` + `call_exits_native_stack` + `call_exits_push_refused` + `call_exits_remembered` + `native_exits_stack`.
  uint64_t functions_declined_expected; ///< Functions declined at compile time because every path ends at an exit that only boxes a raw float and they have no loop: they cannot repay the compile.
  uint64_t record_lookups;      ///< Lookups of a function's JIT record by its token (`gltang_jit_find_fn`, and the push hook's look at its callee's raw floats). Made when a function is polled, compiled or discarded, never per compiled call: across a run of calls it does not grow with the number of calls, which a test holds it to.
  // The output operations (spec-template-compiled story 1): `PRINT`, `PRINT_CONST` and
  // `CLEAR_RESULT` run in compiled code as calls to the interpreter's own functions (a short
  // text or string's print by a fast path instead, story 4d: `fast_prints`).
  uint64_t output_calls;        ///< `PRINT` and `PRINT_CONST` made from compiled code (each a call of the interpreter's print, through the native table, or a fast path: `fast_prints`).
  uint64_t result_clears;       ///< `CLEAR_RESULT` made from compiled code.
  // The value operations (spec-template-compiled story 3): a string constant, `+` past the
  // small-integer path, `INDEX`, `SLICE` and the `ATTR` of a value that is not a library run
  // in compiled code as calls of the interpreter's own operations; and those of story 4: a `CAST`
  // the inline path does not do, the allocation of an `ARRAY` or `MAP` literal (its fill is no
  // call of the table and is not counted) and the copy `ADOPT` makes of a container. A map's
  // `ATTR` may be done by a fast path instead (story 4d: `fast_attrs`).
  uint64_t value_calls;         ///< Those operations made from compiled code (each a call through the native table, or a fast path below).
  // The fast paths (spec-template-compiled story 4d): the common case of a text, of a print of a
  // short string and of a map's attribute by a constant name, done in compiled code without the
  // call through the native table. Each is also counted in `output_calls` or `value_calls`.
  uint64_t fast_prints;         ///< `PRINT_CONST` and `PRINT` done by the fast path (a copy into the output that could not poll, allocate or deliver).
  uint64_t fast_attrs;          ///< `ATTR` of a map that held the key, done by the fast path.
  // A raw float's text (spec-template-compiled story 4g): its print, its `+` with a string and its
  // cast to string, made from compiled code given the double, with no exit to box it.
  uint64_t raw_float_texts;     ///< Those operations made from compiled code (each also counted in `output_calls` or `value_calls`, and a print done by its fast path in `fast_prints`).
  // Host-defined values in compiled code (spec-tang-host-extensibility story 10).
  uint64_t custom_calls;        ///< Operations on a host-defined value made from compiled code through a helper (each a host callback's dispatch, also counted in `value_calls` or `output_calls`).
  uint64_t request_leaves;      ///< Leaves from compiled code because a host callback inside an operation asked for a guest call: in the state before the operation, which the interpreter then starts and runs again. Designed, so not in `deopts` and never toward a discard limit.
  uint64_t helper_float_boxes;  ///< Floats compiled code held raw that a helper boxed, to give them to a host-defined value's operator beside them.
  uint64_t float_result_leaves; ///< Leaves from compiled code after an operation on a host-defined value whose result compiled code holds raw (a float operation, a cast to float) answered something other than a float, which the interpreter then goes on with. Designed, so not in `deopts` and never toward a discard limit.
  uint64_t ic_hits;             ///< Operations on a host-defined value from compiled code whose site's inline cache held their operand types: the type's dispatch was called directly.
  uint64_t ic_misses;           ///< Those whose site's cache did not (its first run, or other types since): the generic operation ran, and the entry was filled from it.
} GLTANG_JitStats;

/**
 * @brief Sets how many polls a function makes before it tiers up (the baseline
 *   JIT, AD-9).
 *
 * Every execution counts the polls each function makes. When a function's
 * count reaches `threshold`, the next poll that continues compiles it, and the
 * interpreter enters the compiled code at the next function entry, or at once
 * if the function was just entered. Compiled code is context-specialised,
 * owned by this execution, and gives the same results, output, errors, fuel
 * and polls as the interpreter (the frame differential and the fuel-parity
 * tests are what say so). The default is ::GLTANG_JIT_DEFAULT_THRESHOLD; 0
 * turns tier-up off for this execution.
 *
 * A call of a declared function from compiled code is a call between compiled
 * functions, through the callee's entry slot, and is compiled only when the
 * context has a native-stack byte budget (`grcore_options_set_native_stack_bytes`,
 * AD-28): compiled recursion is measured in bytes, and with no budget there is
 * nothing to measure it against, so every `CALL` stays an exit to the interpreter.
 * Recursion that needs more than the budget leaves compiled code once, at the
 * call, and the interpreter finishes with the same output.
 *
 * A call of a library native (a host function the program `use`s, or reads from a
 * library with `.name`) and the load of the member are calls to the engine's own
 * operations from compiled code, with no exit: the interpreter's `CALL` and compiled
 * code enter the native through the same function, which opens an activation record
 * for it (so it draws on the native-depth budget, `grcore_options_set_native_depth`,
 * in both tiers alike: a call the budget refuses is an error value, the recursion
 * limit, in both). A host function is still opaque (it cannot pause or call guest
 * code).
 *
 * Stability: like the rest of this header, `free` (tools/check-labels.sh keeps
 * `execution.h` with the engine's other headers). The story that added it asked
 * for `stable`; the gate does not allow that for this file, so a consumer
 * requires the exact version it was built against, as for every function here.
 *
 * @param execution The execution.
 * @param threshold The polls before tier-up, or 0 for never.
 * @return ::GLTANG_OK; ::GLTANG_ERR_INVALID for NULL, an execution that has
 *   started, or a call from inside a host function; ::GLTANG_ERR_OOM when the
 *   execution has no JIT state (its creation could not make it) and making it
 *   now fails; ::GLTANG_ERR_UNSUPPORTED in a build without the JIT (`JIT=no`).
 */
GLTANG_API GLTANG_Result gltang_execution_set_jit_threshold(
    GLTANG_Execution * execution, uint32_t threshold);

/**
 * @brief Reads the execution's JIT counters.
 *
 * @param execution The execution.
 * @param out_stats Receives the counters. Written only on success; all zeros
 *   in a build without the JIT.
 * @return ::GLTANG_OK, or ::GLTANG_ERR_INVALID for a NULL argument.
 */
GLTANG_API GLTANG_Result gltang_execution_jit_stats(
    const GLTANG_Execution * execution, GLTANG_JitStats * out_stats);

/**
 * @brief How many times the engine polled the runtime on behalf of one of its
 *   natives (src/vm/natives.def), by the native's name.
 *
 * A diagnostic for the native budget gate, which uses it to show that the
 * poll of a native is made under that native's name. The names are the ids in
 * natives.def (`STRING_CONCAT`, `ARRAY_GROW`, ...).
 *
 * @param execution The execution.
 * @param native The id.
 * @param out_polls Receives the count. Written only on success.
 * @return ::GLTANG_OK, or ::GLTANG_ERR_INVALID for a NULL argument or a name
 *   that is not an id.
 */
GLTANG_API GLTANG_Result gltang_execution_native_polls(
    const GLTANG_Execution * execution, const char * native, uint64_t * out_polls);

/**
 * @brief Whether this build has the baseline JIT (`JIT=yes`).
 *
 * @return True for a build with it, false for the interpreter-only build.
 */
GLTANG_API bool gltang_jit_built(void);

/**
 * @brief Sets the two limits of the handle API (handle.h).
 *
 * @param execution The execution. Refused while a host function runs.
 * @param scope_handles The most handles one callback's scope holds (0: the
 *   default, 1,024; at most 1,048,576).
 * @param persistent_handles The most persistent handles the execution holds (0:
 *   the default, 4,096; at most 1,048,576).
 * @return As ::gltang_execution_set_libraries; ::GLTANG_ERR_LIMIT past a maximum.
 */
GLTANG_API GLTANG_Result gltang_execution_set_handle_limits(
    GLTANG_Execution * execution, size_t scope_handles, size_t persistent_handles);

/**
 * @brief Sets the execution's host context: a pointer the engine never reads.
 *
 * Every callback reaches it through its call object
 * (::gltang_call_host_context, ::gltang_description_host_context), so that a
 * native, a factory or a sink registered once serves every execution and finds
 * its own request. It is not part of a snapshot: a snapshot applied to an
 * execution leaves that execution's context as it is.
 *
 * @param execution The execution.
 * @param context The pointer, or NULL for none.
 * @return As ::gltang_execution_set_libraries.
 */
GLTANG_API GLTANG_Result gltang_execution_set_host_context(
    GLTANG_Execution * execution, void * context);

/** @brief The pointer given to ::gltang_execution_set_host_context, or NULL. */
GLTANG_API void * gltang_execution_host_context(
    const GLTANG_Execution * execution);

/**
 * @brief The runtime-core context of the execution that is running this call:
 *   the one given to ::gltang_execution_create.
 *
 * Every callback can reach it: a native, a factory, a template, an operation of
 * a host-defined type, a continuation. It is how a callback finds state the
 * host keeps per context rather than per execution, such as a value in one of
 * the context's key slots (::grcore_context_slot), which a host bridging Tang
 * to another engine on the same context uses to find that engine's live
 * instance on each call. The call may use it only as runtime-core allows from
 * inside a running engine: reading slots and the context's own state, not
 * running, releasing or destroying it.
 *
 * @no_gc
 * @return The context; NULL for a NULL call.
 */
GLTANG_API GRCORE_Context * gltang_call_context(const GLTANG_NativeCall * call);

/**
 * @brief The engine id Tang was registered under in the execution's context.
 *
 * Tang's engine descriptor is registered once per context, by the first
 * execution created there, so a later execution on the same context (after the
 * earlier one is destroyed) answers with the same id. A host
 * that runs several engines on one context uses it to tell Tang's frames,
 * handles and errors from another engine's (for example, a cross-heap handle's
 * owning engine).
 *
 * @no_gc
 * @return The id, which is never 0; 0 for a NULL or destroyed execution.
 */
GLTANG_API GRCORE_EngineId gltang_execution_engine(
    const GLTANG_Execution * execution);

/**
 * @brief Receives the program's output as it is produced.
 *
 * Called, in order, once for each run of one tag in a print, after the print has
 * finished building (so a print that fails inside the engine, or is cut off,
 * delivers nothing; a print the sink itself refuses is the one exception, below).
 * `bytes` are
 * the raw, unencoded bytes of one run of one tag and are valid for the call
 * only; `type` says how they are to be encoded (::gltang_execution_output_render
 * encodes the whole output the same way). Runs on the thread that owns the
 * context, inside the run, as a host function does: anything it calls on the
 * execution is refused.
 *
 * @return true to go on. False refuses: the print is rolled back and its value
 *   is the ::GLTANG_ERROR_HOST_FAILED error, and the run continues. Segments of
 *   that print the sink had already been given stay given: delivery is never
 *   retracted.
 */
typedef bool (*GLTANG_OutputSinkFn)(
    void * user, const char * bytes, size_t length, GLTANG_String_Type type);

/**
 * @brief Attaches an output sink: the execution gives it each print's tagged
 *   segments as they are produced, as well as keeping them in the output
 *   buffer (::gltang_execution_output_raw), which is unchanged.
 *
 * Only the program's own output is delivered; what a template call prints is
 * the value that call returns, and is delivered when that value is printed.
 * Delivery starts at the first print after the sink is attached, and after a
 * snapshot is applied it starts from the restored output.
 *
 * @param execution The execution.
 * @param sink The sink, or NULL for none.
 * @param user Handed to every call of `sink`.
 * @return As ::gltang_execution_set_libraries.
 */
GLTANG_API GLTANG_Result gltang_execution_set_output_sink(
    GLTANG_Execution * execution, GLTANG_OutputSinkFn sink, void * user);

/**
 * @brief Caps the error list (default 1,024 entries).
 *
 * Entries past the cap are counted in ::gltang_execution_errors_dropped and not
 * stored.
 *
 * @param execution The execution.
 * @param limit The most entries to keep.
 * @return As ::gltang_execution_set_libraries.
 */
GLTANG_API GLTANG_Result gltang_execution_set_error_limit(
    GLTANG_Execution * execution, size_t limit);

/**
 * @brief How many entries the error list holds.
 *
 * @param execution The execution.
 * @return The count; 0 for NULL.
 */
GLTANG_API size_t gltang_execution_error_count(const GLTANG_Execution * execution);

/**
 * @brief Reads an entry of the error list, oldest first.
 *
 * @param execution The execution.
 * @param index From zero.
 * @param out_entry Receives the entry. Written only when this returns true.
 * @return True when there is such an entry.
 */
GLTANG_API bool gltang_execution_error(const GLTANG_Execution * execution,
    size_t index, GLTANG_ErrorEntry * out_entry);

/**
 * @brief How many template calls are above entry `index`.
 *
 * @param execution The execution.
 * @param index The entry.
 * @return The count; 0 for none or out of range.
 */
GLTANG_API size_t gltang_execution_error_chain_count(
    const GLTANG_Execution * execution, size_t index);

/**
 * @brief One template call above an entry, outermost first.
 *
 * @param execution The execution.
 * @param index The entry.
 * @param link From zero.
 * @param out_link Receives the call. Written only when this returns true.
 * @return True when there is such a link.
 */
GLTANG_API bool gltang_execution_error_chain(const GLTANG_Execution * execution,
    size_t index, size_t link, GLTANG_ErrorLink * out_link);

/**
 * @brief How many entries were turned away: by the cap, or because memory ran
 *   short when one was made.
 *
 * @param execution The execution.
 * @return The count; 0 for NULL.
 */
GLTANG_API uint64_t gltang_execution_errors_dropped(
    const GLTANG_Execution * execution);

/**
 * @brief Where the execution is.
 *
 * @param execution The execution.
 * @return The state; ::GLTANG_EXECUTION_NEW for NULL.
 */
GLTANG_API GLTANG_ExecutionState gltang_execution_state(
    const GLTANG_Execution * execution);

/**
 * @brief The kind of the program's result: the value of the last statement
 *   executed (language reference, section 11).
 *
 * @param execution The execution.
 * @return The kind; ::GLTANG_KIND_NULL before the program has produced one,
 *   after an unwind, and for NULL.
 */
GLTANG_API GLTANG_ValueKind gltang_execution_result_kind(
    const GLTANG_Execution * execution);

/**
 * @brief The result as a boolean.
 *
 * @param execution The execution.
 * @return The value; false unless the result is a boolean that is true.
 */
GLTANG_API bool gltang_execution_result_bool(const GLTANG_Execution * execution);

/**
 * @brief The result as an integer.
 *
 * @param execution The execution.
 * @return The value; 0 unless the result is an integer.
 */
GLTANG_API int64_t gltang_execution_result_integer(
    const GLTANG_Execution * execution);

/**
 * @brief The result as a float.
 *
 * @param execution The execution.
 * @return The value; 0 unless the result is a float.
 */
GLTANG_API double gltang_execution_result_float(
    const GLTANG_Execution * execution);

/**
 * @brief The result's text: a string's bytes (every segment unencoded), or an
 *   error's message.
 *
 * The pointer is valid until the execution next runs. The bytes are
 * NUL-terminated as well as counted.
 *
 * @param execution The execution.
 * @param out_length Receives the byte count; may be NULL.
 * @return The text; NULL when the result is neither a string nor an error.
 */
GLTANG_API const char * gltang_execution_result_text(
    const GLTANG_Execution * execution, size_t * out_length);

/**
 * @brief The result's size: an array's length, a map's entry count, a string's
 *   length in graphemes.
 *
 * @param execution The execution.
 * @return The size; 0 for any other kind.
 */
GLTANG_API size_t gltang_execution_result_size(const GLTANG_Execution * execution);

/**
 * @brief The result as `as string` shows it: `3`, `3.5`, `[1, 2]`, `Error:
 *   Divide by zero`, `[INTEGER TOO LARGE]`.
 *
 * @param execution The execution.
 * @param out_text Receives a NUL-terminated buffer, to release with
 *   ::gltang_buffer_free. Written only on success.
 * @param out_length Receives the byte count; may be NULL.
 * @return ::GLTANG_OK, ::GLTANG_ERR_OOM, or ::GLTANG_ERR_INVALID for NULL.
 */
GLTANG_API GLTANG_Result gltang_execution_result_describe(
    const GLTANG_Execution * execution, char ** out_text, size_t * out_length);

/**
 * @brief Reads the result as an error value, with where it was made.
 *
 * @param execution The execution.
 * @param out_kind Receives the error; may be NULL.
 * @param out_origin Receives where it was created; may be NULL.
 * @return True when the result is an error value; false (and nothing written)
 *   otherwise.
 */
GLTANG_API bool gltang_execution_result_error(const GLTANG_Execution * execution,
    GLTANG_ErrorKind * out_kind, GLTANG_ErrorOrigin * out_origin);

/**
 * @brief One value inside the result, as plain data.
 *
 * The same reading the result accessors give, for an element of an array or a
 * member of a map: a kind, and the member of it that kind has.
 */
typedef struct GLTANG_ResultItem {
  GLTANG_ValueKind kind;  ///< What it is.
  bool boolean;           ///< ::GLTANG_KIND_BOOL.
  int64_t integer;        ///< ::GLTANG_KIND_INTEGER.
  double number;          ///< ::GLTANG_KIND_FLOAT.
  const char * text;      ///< A string's bytes, an error's message, or a library's name; else NULL.
  size_t length;          ///< The byte count of `text`.
  size_t size;            ///< An array's length, a map's count, a string's graphemes.
  GLTANG_ErrorKind error; ///< ::GLTANG_KIND_ERROR: which one.
} GLTANG_ResultItem;

/**
 * @brief Reads element `index` of an array result.
 *
 * `text` is valid until the execution next runs.
 *
 * @param execution The execution.
 * @param index From zero.
 * @param out_item Receives the element. Written only when this returns true.
 * @return True when the result is an array with that element.
 */
GLTANG_API bool gltang_execution_result_element(const GLTANG_Execution * execution,
    size_t index, GLTANG_ResultItem * out_item);

/**
 * @brief Reads the member of a map result under a key.
 *
 * @param execution The execution.
 * @param key The key, NUL-terminated.
 * @param out_item Receives the member. Written only when this returns true.
 * @return True when the result is a map holding that key.
 */
GLTANG_API bool gltang_execution_result_member(const GLTANG_Execution * execution,
    const char * key, GLTANG_ResultItem * out_item);

/**
 * @brief The raw output: every segment's bytes, unencoded.
 *
 * This is the wrong thing to send to a browser: use
 * ::gltang_execution_output_render for that.
 *
 * @param execution The execution.
 * @param out_length Receives the byte count; may be NULL.
 * @return The bytes, NUL-terminated, owned by the execution and valid until
 *   it next runs; an empty string for NULL.
 */
GLTANG_API const char * gltang_execution_output_raw(
    const GLTANG_Execution * execution, size_t * out_length);

/**
 * @brief The output with every segment encoded per its tag (language
 *   reference, section 8): the thing to send to a browser.
 *
 * Template text outside tags is TRUSTED and passes through unchanged.
 *
 * @param execution The execution.
 * @param out_text Receives a NUL-terminated buffer, to release with
 *   ::gltang_buffer_free. Written only on success.
 * @param out_length Receives the byte count; may be NULL.
 * @return ::GLTANG_OK, ::GLTANG_ERR_OOM, or ::GLTANG_ERR_INVALID for NULL.
 */
GLTANG_API GLTANG_Result gltang_execution_output_render(
    const GLTANG_Execution * execution, char ** out_text, size_t * out_length);

/**
 * @brief Releases a buffer this library returned.
 *
 * @param buffer The buffer, or NULL (ignored).
 */
GLTANG_API void gltang_buffer_free(void * buffer);

/**
 * @brief How many guest frames the unwinder has popped for this execution.
 *
 * Counted by the engine's `unwind` hook, one per frame.
 *
 * @param execution The execution.
 * @return The count; 0 for NULL.
 */
GLTANG_API uint64_t gltang_execution_unwound_frames(
    const GLTANG_Execution * execution);


/**
 * @brief A frozen image of an execution that is paused or has not started
 *   (CAP-11): an immutable, reference-counted object that holds no host pointer
 *   and may be restored any number of times, into executions on any thread,
 *   concurrently, and may outlive the execution it came from.
 *
 * It is runtime-core's snapshot (the context's keys write their parts: the
 * guest stack's frames, the heap's objects, and this engine's state), so
 * `grcore_snapshot_retain` and the rest work on it too.
 *
 * *Captured:* the guest stack's frames, the heap's live objects with their
 * stable IDs, the execution's state (`PAUSED` or `NEW`), its roots,
 * temporaries and constants cache, where it paused, the output written so far
 * and the error list (entries, chains and counts), and, by name, every
 * library, native function and template the program holds. The JIT's code and
 * feedback are not captured: the destination's own execution has its own, and a
 * restored run is correct with or without it.
 *
 * *Not captured, supplied again by the host on the destination exactly as for
 * a fresh run:* the group, the options and budgets (the limits are the
 * destination's; the fuel used is not supplied again but carried on from the
 * source's, so a restored run counts as if it had not stopped), the page
 * provider and allocator, the port and requests, the program (the destination
 * is created for the same program: a different one is refused, by a count of
 * functions and a hash of the content), the libraries
 * (::gltang_execution_set_libraries, before the restore: a library, native
 * function or template the snapshot holds is found again by the library's name
 * and the member's), the seed sequence, the name, the halt and logging
 * switches, the statement polls and the JIT threshold. A generator
 * `random.global` that had been created continues from where it was; one that
 * had not is made from the destination's sequence when first used.
 *
 * *Not done:* a snapshot is an in-memory object. There is no byte format and
 * no file.
 */
typedef GRCORE_Snapshot GLTANG_Snapshot;

/**
 * @brief Takes a snapshot of an execution.
 *
 * Allowed only when the execution is paused, or `NEW` and parked outside `run`,
 * from the context's owning thread, with no host or native frame above `run`, no
 * template call in flight and no open budget scope (AD-20); the heap must hold no
 * C root (`grheap_root_add`), handle or pin, and no root source may
 * report a conservative range. A library, native function or template the
 * program holds must be findable again by name: a library with no name, or a
 * name that does not find that library, refuses the snapshot. A template that
 * has already run must be a member of a library the execution can reach.
 * Anything else is ::GLTANG_ERR_INVALID and nothing is changed or left
 * allocated.
 *
 * @param execution The execution.
 * @param out_snapshot Receives the snapshot, with a count of one. Written only
 *   on success.
 * @return ::GLTANG_OK; ::GLTANG_ERR_INVALID as above or for a NULL argument;
 *   ::GLTANG_ERR_UNSUPPORTED while the execution holds a persistent handle, a
 *   library or a native function a callback made, or an instance of a
 *   host-defined type (::gltang_snapshot_refused_type names it);
 *   ::GLTANG_ERR_LIMIT or ::GLTANG_ERR_OOM when an allocation failed.
 */
GLTANG_API GLTANG_Result gltang_snapshot_take(
    GLTANG_Execution * execution, GLTANG_Snapshot ** out_snapshot);

/**
 * @brief Restores a snapshot into a `NEW` execution.
 *
 * The host creates the destination context, heap and execution as it would for
 * a fresh run (the same program, the same engines registered in the same order, a
 * heap, whose own value codec may be any), attaches the libraries, and calls
 * this. If the
 * snapshot was of a paused execution, the destination is then paused at the same
 * place and `grcore_resume` carries on (give it fuel first if the destination's
 * budget is smaller than what the run needs); if it was of a `NEW` one, the
 * destination is `NEW` and `grcore_run` starts it.
 *
 * Instantiating charges the destination's memory budget like any allocation.
 * Any failure, including a mismatch found part way, leaves the destination
 * exactly as it was: a fresh, runnable execution.
 *
 * @param execution The destination, `NEW`.
 * @param snapshot The snapshot.
 * @return ::GLTANG_OK; ::GLTANG_ERR_INVALID for a NULL argument, an execution
 *   that is not `NEW`, a different program, engine table or set of keys, a
 *   library, native function or template that does not resolve by name,
 *   or a root layout that differs; ::GLTANG_ERR_UNSUPPORTED for a snapshot
 *   another build of this library wrote (the execution's blob carries this
 *   build's identity, and runtime-core refuses another's before reading it) or
 *   whose heap image this build cannot use; ::GLTANG_ERR_LIMIT when the
 *   destination's memory or depth budget was too small; ::GLTANG_ERR_OOM.
 */
GLTANG_API GLTANG_Result gltang_snapshot_restore(
    GLTANG_Execution * execution, const GLTANG_Snapshot * snapshot);

/** @brief Adds a reference. Safe from any thread. NULL is a no-op. */
GLTANG_API GLTANG_Snapshot * gltang_snapshot_retain(GLTANG_Snapshot * snapshot);

/** @brief Drops a reference; at zero, frees the snapshot. Safe from any thread. */
GLTANG_API void gltang_snapshot_release(GLTANG_Snapshot * snapshot);

/** @brief The bytes the snapshot holds in all its parts; 0 for NULL. */
GLTANG_API size_t gltang_snapshot_size(const GLTANG_Snapshot * snapshot);

#ifdef __cplusplus
}
#endif

#endif /* GHOTI_IO_GLTANG_EXECUTION_H */
