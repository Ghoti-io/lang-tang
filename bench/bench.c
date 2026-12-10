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
 * The benchmark harness (AD-26).
 *
 * Every library ships one from its first commit, so that "performant" is a
 * claim with a way to check it. Besides the calibration case it holds the
 * cases of the front end (parsing a small script, parsing a 1 MiB generated
 * template, destroying the tree that template made, compiling both) and of
 * the engine (a tight integer loop, a recursive function, string building,
 * array building, and a loop that is paused and resumed on a small fuel
 * budget) and of the host API (a `use` with a member access, a native function
 * called in a loop, a template call that opens and closes a budget scope, a
 * loop of swallowed errors with the error list at its cap, and a generator
 * drawn in a loop), and of the baseline JIT (a 10-million-iteration integer loop
 * interpreted and compiled, the same loop with four statements an iteration so
 * that the cost of a poll can be read from the difference, and a small function
 * run once interpreted and once with a threshold of one, the difference being
 * the compile; the cases exist only when the library has the JIT), and of the opt-in statement poll (a loop of four statements
 * an iteration with statement polls off, and on with nothing pending), and of snapshots (the time from creating a context to its being paused right after a heavy prologue, started from scratch and started by restoring a snapshot taken there; CAP-11). An engine case's unit is one run of a fixed program; the
 * clock covers the run and not the building or the tearing down of the context.
 *
 * The calibration case is a fixed amount of integer work that touches no
 * library code, run the same way every real case will be, so a figure from a
 * real case can be read against the machine it was taken on. A budget recorded
 * without the calibration beside it cannot be compared across hosts or
 * compilers.
 *
 * Usage:
 *   bench           run every case: several repeats, report min and median
 *   bench --smoke   run every case once with a tiny workload (what `make
 *                   test` does); proves the harness builds, links and runs
 *
 * No numeric budget is asserted here; the first measurements are recorded in
 * documentation/design.md.
 */

/* clock_gettime(CLOCK_MONOTONIC) is POSIX, and -std=c17 hides it. */
#define _POSIX_C_SOURCE 200809L

#include "../src/vm/test_hooks.h"
#include <ghoti.io/lang-tang/compile.h>
#include <ghoti.io/lang-tang/execution.h>
#include <ghoti.io/lang-tang/lang-tang.h>
#include <ghoti.io/lang-tang/language.h>
#include <ghoti.io/lang-tang/library.h>
#include <ghoti.io/lang-tang/program.h>
#include <ghoti.io/lang-tang/type.h>
#include <ghoti.io/lang-tang/value.h>
#include <ghoti.io/runtime-core/runtime-core.h>
#include <ghoti.io/runtime-heap/runtime-heap.h>

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* A row of a macro-generated table that some build leaves out. */
#define BENCH_UNUSED __attribute__((unused))

typedef struct {
  const char * name;
  /** Performs @p iterations units of work; returns a value derived from all
   *  of it so the compiler cannot discard the loop, and stores in @p elapsed
   *  the nanoseconds the measured part took (setup is not in it). */
  uint64_t (*run)(uint64_t iterations, double * elapsed);
  uint64_t iterations;       /* per repeat, full run */
  uint64_t smoke_iterations; /* per repeat, --smoke */
} Case;

/* A case that cannot set itself up must not report a short, fast run as a
 * measurement. */
static _Noreturn void setup_failed(const char * what) {
  fprintf(stderr, "bench: setup failed: %s\n", what);
  abort();
}

static double now_ns(void) {
  struct timespec ts;
  if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
    return 0.0;
  }
  return (double)ts.tv_sec * 1e9 + (double)ts.tv_nsec;
}

/* xorshift64: one dependent chain of shifts and xors per step. The chain is
 * serial on purpose, so the figure is latency-bound and does not move with
 * how wide the host's execution units are. */
static uint64_t calibration_run(uint64_t iterations, double * elapsed) {
  uint64_t x = 0x9E3779B97F4A7C15ull;
  double start = now_ns();
  for (uint64_t i = 0; i < iterations; i++) {
    x ^= x << 13;
    x ^= x >> 7;
    x ^= x << 17;
  }
  *elapsed = now_ns() - start;
  return x;
}

static const char small_script[] =
  "use math.floor as floor;\n"
  "z = 3;\n"
  "function f(x) {\n"
  "  function inner(floor) {\n"
  "    global z;\n"
  "    return floor < z ? floor : z;\n"
  "  }\n"
  "  return inner(x);\n"
  "}\n"
  "for (i = 0; i < 10; i = i + 1) {\n"
  "  print(f(i) * 2 + [1, 2, 3][1]);\n"
  "}\n";

/* One unit of work is one parse and the release of its tree. */
static uint64_t parse_small_script_run(uint64_t iterations, double * elapsed) {
  uint64_t sink = 0;
  double start = now_ns();
  for (uint64_t i = 0; i < iterations; i++) {
    GLTANG_Tree * tree = NULL;
    if (gltang_parse(small_script, GLTANG_PARSE_SCRIPT, NULL, &tree) != GLTANG_OK) {
      setup_failed("parse of the small script");
    }
    sink += gltang_tree_node_count(tree);
    gltang_tree_destroy(tree);
  }
  *elapsed = now_ns() - start;
  return sink;
}

/* A template of about 1 MiB: repeated text and tags, so the scanner's text
 * mode, its code mode and the print rules all see load. */
static char * make_big_template(size_t * length_out) {
  static const char piece[] = "<p>Row <%= row %> of <%= rows %>: <% if (row % 2 == 0) { %>even<% } else { %>odd<% } %></p>\n";
  size_t piece_length = sizeof(piece) - 1;
  size_t count = (1024u * 1024u) / piece_length + 1;
  char * text = malloc(count * piece_length + 1);
  if (!text) {
    setup_failed("memory for the template");
  }
  for (size_t i = 0; i < count; i++) {
    memcpy(text + i * piece_length, piece, piece_length);
  }
  text[count * piece_length] = '\0';
  *length_out = count * piece_length;
  return text;
}

/* The time to parse (and release) one such template; an iteration is one. */
static uint64_t parse_big_template_run(uint64_t iterations, double * elapsed) {
  size_t length;
  char * text = make_big_template(&length);
  uint64_t sink = 0;
  double start = now_ns();
  for (uint64_t i = 0; i < iterations; i++) {
    GLTANG_Tree * tree = NULL;
    if (gltang_parse(text, GLTANG_PARSE_TEMPLATE, NULL, &tree) != GLTANG_OK) {
      setup_failed("parse of the big template");
    }
    sink += gltang_tree_node_count(tree);
    gltang_tree_destroy(tree);
  }
  *elapsed = now_ns() - start;
  free(text);
  return sink;
}

/* The time to release that template's tree alone: the trees are parsed
 * outside the measured region, the clock covers only the destroys. */
static uint64_t destroy_big_tree_run(uint64_t iterations, double * elapsed) {
  size_t length;
  char * text = make_big_template(&length);
  GLTANG_Tree * trees[8];
  uint64_t sink = 0;
  double total = 0.0;
  uint64_t done = 0;
  while (done < iterations) {
    uint64_t batch = iterations - done < 8 ? iterations - done : 8;
    for (uint64_t k = 0; k < batch; k++) {
      if (gltang_parse(text, GLTANG_PARSE_TEMPLATE, NULL, &trees[k]) != GLTANG_OK) {
        setup_failed("parse of the big template");
      }
      sink += gltang_tree_node_count(trees[k]);
    }
    double start = now_ns();
    for (uint64_t k = 0; k < batch; k++) {
      gltang_tree_destroy(trees[k]);
    }
    total += now_ns() - start;
    done += batch;
  }
  *elapsed = total;
  free(text);
  return sink;
}


/* Compiles a source; a case that cannot do this has nothing to measure. */
static GLTANG_Program * compile_source(const char * source, GLTANG_ParseMode mode) {
  GLTANG_Tree * tree = NULL;
  GLTANG_Program * program = NULL;
  if (gltang_parse(source, mode, NULL, &tree) != GLTANG_OK) {
    setup_failed("parse of an engine case");
  }
  if (gltang_compile(tree, "bench", NULL, &program) != GLTANG_OK) {
    setup_failed("compile of an engine case");
  }
  gltang_tree_destroy(tree);
  return program;
}

static uint64_t compile_small_script_run(uint64_t iterations, double * elapsed) {
  GLTANG_Tree * tree = NULL;
  if (gltang_parse(small_script, GLTANG_PARSE_SCRIPT, NULL, &tree) != GLTANG_OK) {
    setup_failed("parse of the small script");
  }
  uint64_t sink = 0;
  double start = now_ns();
  for (uint64_t i = 0; i < iterations; i++) {
    GLTANG_Program * program = NULL;
    if (gltang_compile(tree, "bench", NULL, &program) != GLTANG_OK) {
      setup_failed("compile of the small script");
    }
    sink += gltang_program_function_count(program) + gltang_program_function_size(program, 0);
    gltang_program_release(program);
  }
  *elapsed = now_ns() - start;
  gltang_tree_destroy(tree);
  return sink;
}

static uint64_t compile_big_template_run(uint64_t iterations, double * elapsed) {
  size_t length;
  char * text = make_big_template(&length);
  GLTANG_Tree * tree = NULL;
  if (gltang_parse(text, GLTANG_PARSE_TEMPLATE, NULL, &tree) != GLTANG_OK) {
    setup_failed("parse of the big template");
  }
  uint64_t sink = 0;
  double start = now_ns();
  for (uint64_t i = 0; i < iterations; i++) {
    GLTANG_Program * program = NULL;
    if (gltang_compile(tree, "bench", NULL, &program) != GLTANG_OK) {
      setup_failed("compile of the big template");
    }
    sink += gltang_program_function_size(program, 0);
    gltang_program_release(program);
  }
  *elapsed = now_ns() - start;
  gltang_tree_destroy(tree);
  free(text);
  return sink;
}

/* One engine: a group, a context with the given fuel, a heap, an execution. */
typedef struct {
  GRCORE_Group * group;
  GRCORE_Context * context;
  GRHEAP_Heap * heap;
  GLTANG_Execution * execution;
} Engine;

/* Fills the execution's library before the run: a case's own host API. */
typedef void (*Setup)(GLTANG_Execution * execution);

/* The context of the execution a Setup is being called for, for a case whose
 * setup needs the context (the profiler attaches to it). */
static GRCORE_Context * setup_context;

static void engine_open(Engine * e, GLTANG_Program * program, uint64_t fuel) {
  GRCORE_Options * options = NULL;
  GRHEAP_Options * heap_options = NULL;
  if (grcore_group_create(NULL, NULL, &e->group) != GRCORE_OK
      || grcore_group_seed(e->group, 1) != GRCORE_OK /* the random cases draw the same numbers every run */
      || grcore_options_create(NULL, &options) != GRCORE_OK
      || grheap_options_create(NULL, &heap_options) != GRHEAP_OK) {
    setup_failed("a group");
  }
  grcore_options_set_fuel(options, fuel);
  grcore_options_set_guest_depth(options, 1024);
  /* Calls between compiled functions are compiled only under a native-stack
   * budget (AD-28); a case that measures them needs one. 1 MiB is the `tang`
   * command's default. */
  grcore_options_set_native_stack_bytes(options, (uint64_t)1 << 20);
  gltang_heap_options_configure(heap_options);
  if (grcore_context_create(e->group, options, &e->context) != GRCORE_OK
      || grheap_heap_create(e->context, heap_options, &e->heap) != GRHEAP_OK
      || gltang_execution_create(e->context, program, &e->execution) != GLTANG_OK) {
    setup_failed("a context");
  }
  grheap_options_destroy(heap_options);
  grcore_options_destroy(options);
}

static void engine_close(Engine * e) {
  grcore_context_destroy(e->context);
  grcore_group_destroy(e->group);
}

/* Runs the source @p iterations times; the clock covers only the runs. A
 * result of the wrong kind means the program did not do what the case says it
 * does, so the figure would be of something else. */
#ifdef GLTANG_WITH_JIT
/* The JIT's counters at the end of the last run of the last case that asked
 * (a call-heavy case prints them: the figure is only the compiled calls' if
 * calls were made, and no call between compiled functions left compiled code). */
static GLTANG_JitStats last_jit_stats;
#ifdef BENCH_NO_EXIT_STATS
#define EXITSTAT(f) 0ull
#else
#define EXITSTAT(f) ((unsigned long long)last_jit_stats.f)
#endif
/* What a case says its JIT did. Every compiled row is checked against the rule it follows:
 *   NORMAL    compiled and entered, no exit but the top level's one (which counts);
 *   EXPECTED  compiled and entered, and every call of the function leaves compiled code once at the
 *             exit that only boxes a raw float: exits_expected is the number of calls, none counts, the
 *             function is never discarded;
 *   COUNTED   compiled and entered, and every call leaves at an exit that counts toward the limit
 *             (a failed guard, a merge that leaves a raw source as an exit): the eighth discards it;
 *   DECLINED  the compile declines the function (it has no loop and every path ends at the exit that only
 *             boxes a raw float): never compiled, not a failure, never entered (the top level's one entry
 *             is the only entry), no expected exit;
 *   REMEMBERED a compiled caller of a declined callee: the caller is compiled and entered, the callee is declined,
 *             and each call of the caller leaves at the call site as a remembered exit, which counts nowhere
 *             and discards nothing.
 * In every compiled row the exits are of exactly one kind: with no rebuild failure, deopts is exits_expected +
 * exits_counted + call_exits_native_stack + call_exits_push_refused + call_exits_remembered + native_exits_stack.
 * An interpreted row compiled and entered nothing. A row labelled "compiled" that silently ran in the
 * interpreter would read as a ratio of 1.0; this makes it abort. */
typedef enum { POL_NORMAL, POL_EXPECTED, POL_COUNTED, POL_DECLINED, POL_REMEMBERED } Policy;
/* The first statement of every program whose row is checked against a policy: an unconditional exit
 * (a store into an array literal, which compiled code never makes; nothing is printed and no error made)
 * where the top level leaves compiled code, once, counted. (It was a loop over an empty array literal until
 * spec-tang-host-extensibility story 10 compiled iteration over every value, as tests/jit_harness.h's
 * kTopLevelLeaves did.) Until spec-template-compiled
 * story 2 the top level left at its first function declaration, a global store, which is compiled now;
 * the policies, their figures and planted 78 are written for that one exit, and this puts it back where
 * it was (every one of these programs begins with its declaration). The template rows do not use it:
 * they have a policy of their own (want_template). */
#define BENCH_TOP_LEAVES "[null][0] = null; "
typedef struct {
  int active;
  int compiled; /* 0 interpreted, 1 compiled, 2 declined */
  int64_t discarded;
  int64_t expected;
  int64_t counted;
  int declined; /* the number of functions the compile must decline */
  int64_t callee_entries; /* entries of a callee of a declined function (the interpreter calls it, compiled) */
  int64_t entries; /* entries into compiled code, or -1: not checked (the rows of want_set) */
  int64_t returns; /* compiled entries that returned (a template's HALT included), or -1: not checked */
} JitWant;
static JitWant want;
static void want_none(void) { want.active = 0; }
static void want_set(int jit_on, Policy p, uint64_t calls) {
  want.active = 1;
  want.declined = 0;
  want.callee_entries = 0;
  want.entries = want.returns = -1;
  if (!jit_on) {
    want.compiled = 0;
    want.discarded = want.expected = want.counted = 0;
    return;
  }
  want.compiled = p == POL_DECLINED ? 2 : 1;
  want.declined = (p == POL_DECLINED || p == POL_REMEMBERED) ? 1 : 0;
  want.discarded = 0;
  want.expected = p == POL_EXPECTED ? (int64_t)calls : 0;
  want.counted = 1; /* the top level leaves once, at its first statement (BENCH_TOP_LEAVES) */
  if (p == POL_COUNTED) {
    want.discarded = calls >= 8u ? 1 : 0;
    want.counted += calls < 8u ? (int64_t)calls : 8;
  }
}
/* The template rows (spec-template-compiled story 5). The steady-state script calls a template `t`
 * `calls` times from its top level; the template's function 0 is counted at its entry poll. The policy of
 * every template row: every compiled call runs from entry to HALT in compiled code, with no exit of any kind,
 * is never discarded, and every compiled entry returns (the HALT's return), so a warm call that exits or a
 * function that is discarded fails the row. (Story 5 had two more, for the rows of a raw float's print and
 * concatenation: a designed box exit at every call, and an exit that counts and discards at the eighth. They
 * were the "before" of the work that compiled a raw float's print, and went when story 4g removed those exits.)
 * Which calls are compiled depends on the threshold, `jit_mode` as steady_run_x takes it (0 the JIT off, 1 its
 * default threshold, 2 a threshold of one). At the default, the poll that reaches GLTANG_JIT_DEFAULT_THRESHOLD
 * compiles the function and the same call enters it, so the calls from that one on are compiled and the calls
 * before it run interpreted: `returns` is the compiled calls, not all of them. The top level, entered
 * once, is never compiled there. At a threshold of one every call is compiled, and so is the top level at its
 * entry: it leaves at its first statement, `use t`
 * (compiled code loads a native or a library and leaves at the load of a template; a template call from
 * compiled code is an exit too, decided 2026-10-08, calls spec story 8), an exit that counts, and runs in
 * the interpreter after it, so it adds one entry and one counted exit and returns nothing. */
/* At the default threshold the top level (entered once) must not be compiled. */
_Static_assert(GLTANG_JIT_DEFAULT_THRESHOLD >= 2, "want_template assumes the default threshold leaves the top level interpreted");
static void want_template(int jit_mode, uint64_t calls) {
  const int jit_on = jit_mode != 0;
  const int threshold_one = jit_mode == 2;
  want_set(jit_on, POL_NORMAL, calls);
  want.entries = want.returns = 0;
  want.counted = 0;
  if (!jit_on) {
    return;
  }
  const uint64_t t = GLTANG_JIT_DEFAULT_THRESHOLD;
  const int64_t compiled = threshold_one ? (int64_t)calls : calls >= t ? (int64_t)(calls - (t - 1u)) : 0;
  const int64_t top = threshold_one ? 1 : 0;
  if (compiled == 0 && top == 0) {
    /* Fewer calls than the default threshold (the first-call row's one): every call is interpreted and
     * nothing is compiled. */
    want.compiled = 0;
    return;
  }
  /* Every compiled call returns at its HALT; a threshold-one run's top level leaves once, counted. */
  want.entries = compiled + top;
  want.returns = compiled;
  want.counted = top;
}
static void check_jit_expectation(const GLTANG_JitStats * st) {
#if defined(BENCH_UNCHECKED)
  /* Built against a library the policies do not describe (the "before" of an A/B, a commit whose template
   * rows exit and are discarded): every row runs unchecked and prints its counts. */
  (void)st;
  return;
#elif defined(BENCH_NO_EXIT_STATS)
  /* Built against a library from before the exit rule, whose statistics lack these fields: the rows run
   * unchecked (their figures are the "before" of a before-and-after in one job). */
  (void)st;
  return;
#else
  if (!want.active) {
    return;
  }
  if (want.compiled == 0 && (st->functions_compiled != 0 || st->entries != 0 || st->functions_declined_expected != 0)) {
    setup_failed("an interpreted case that compiled, entered or declined");
  }
  if (want.compiled == 1 && (st->compile_failures != 0 || st->functions_compiled == 0 || st->entries == 0 || st->functions_declined_expected != (uint64_t)want.declined)) {
    setup_failed("a compiled case that did not compile and enter, failed to compile or declined another number of functions than it must");
  }
  if (want.compiled == 2 && (st->compile_failures != 0 || st->functions_declined_expected != 1 || st->entries != 1 + (uint64_t)want.callee_entries)) {
    setup_failed("a case that must decline its function and did not, or entered it (only the top level, and a callee the interpreter calls, may be entered), or failed to compile");
  }
  if (want.compiled != 0 && st->rebuild_failures == 0
      && st->deopts != st->exits_expected + st->exits_counted + st->call_exits_native_stack + st->call_exits_push_refused + st->call_exits_remembered + st->native_exits_stack) {
    setup_failed("a case whose exits are not of exactly one kind (deopts differ from the sum of the classified exits)");
  }
  if (st->functions_discarded != (uint64_t)want.discarded) {
    setup_failed("a case that discarded another number of functions than it must");
  }
  if (st->exits_expected != (uint64_t)want.expected) {
    setup_failed("a case whose expected (box-for-the-consumer) exits are not the number of calls it must be");
  }
  if (st->exits_counted != (uint64_t)want.counted) {
    setup_failed("a case whose counted exits are not the number it must be");
  }
  if (want.entries >= 0 && st->entries != (uint64_t)want.entries) {
    setup_failed("a case whose entries into compiled code are not the number it must be");
  }
  if (want.returns >= 0 && st->returns != (uint64_t)want.returns) {
    setup_failed("a case whose compiled entries returned another number of times than it must");
  }
#endif
}
#endif
/* When set, the integer a run must give: a figure for a program that computed
 * something else is a figure of something else. */
static int have_expected_integer;
static int64_t expected_integer;
/* The same for a float result, compared by its bits (a case that computes a float is
 * checked against a C reference built with the project's -ffp-contract=off, so the
 * bits are the interpreter's too). */
static int have_expected_float;
static uint64_t expected_float_bits;
/* What the last run of the last case that asked left behind: the host returns it
 * made (pauses), and the heap's counters. */
static uint64_t last_pauses;
/* The pauses of every run of the last case (a per-host-return figure divides by this, not by one run's). */
static uint64_t total_pauses;
static uint64_t last_heap_collections;
static uint64_t last_heap_allocations;

static uint64_t bits_of(double d) {
  uint64_t bits;
  memcpy(&bits, &d, sizeof bits);
  return bits;
}

/* Whether the execution's result is of the kind and value the case computes. */
static int result_ok(const GLTANG_Execution * execution, GLTANG_ValueKind expect) {
  if (gltang_execution_result_kind(execution) != expect) {
    return 0;
  }
  if (have_expected_integer && gltang_execution_result_integer(execution) != expected_integer) {
    return 0;
  }
  if (have_expected_float) {
    double d = gltang_execution_result_float(execution);
    if (bits_of(d) != expected_float_bits) {
      return 0;
    }
  }
  return 1;
}

static uint64_t run_source_with(const char * source, uint64_t iterations, double * elapsed, GLTANG_ValueKind expect, uint64_t fuel_slice, Setup setup) {
  GLTANG_Program * program = compile_source(source, GLTANG_PARSE_SCRIPT);
  uint64_t sink = 0;
  double total = 0.0;
  total_pauses = 0;
  for (uint64_t i = 0; i < iterations; i++) {
    Engine e;
    engine_open(&e, program, fuel_slice ? fuel_slice : GRCORE_UNLIMITED);
    if (setup) {
      setup_context = e.context;
      setup(e.execution);
    }
    GRCORE_Outcome outcome;
    uint64_t pauses = 0;
    double start = now_ns();
    GRCORE_Result r = grcore_run(e.context, gltang_execution_entry, e.execution, &outcome);
    while (r == GRCORE_OK && outcome == GRCORE_OUTCOME_PAUSED) {
      ++pauses;
      grcore_context_set_fuel(e.context, grcore_context_fuel_used(e.context) + fuel_slice);
      r = grcore_resume(e.context, &outcome);
    }
    total += now_ns() - start;
    if (r != GRCORE_OK || gltang_execution_result_kind(e.execution) != expect) {
      setup_failed(source);
    }
    if (!result_ok(e.execution, expect)) {
      setup_failed("a result other than the one the case computes");
    }
    last_pauses = pauses;
    total_pauses += pauses;
    {
      GRHEAP_Stats heap_stats;
      memset(&heap_stats, 0, sizeof heap_stats);
      if (grheap_stats(e.heap, &heap_stats) == GRHEAP_OK) {
        last_heap_collections = heap_stats.collections;
        last_heap_allocations = heap_stats.allocations;
      }
    }
#ifdef GLTANG_WITH_JIT
    (void)gltang_execution_jit_stats(e.execution, &last_jit_stats);
    check_jit_expectation(&last_jit_stats);
#endif
    if (expect == GLTANG_KIND_INTEGER) {
      sink += (uint64_t)gltang_execution_result_integer(e.execution) + gltang_execution_result_size(e.execution);
    }
    else if (expect == GLTANG_KIND_FLOAT) {
      sink += bits_of(gltang_execution_result_float(e.execution));
    }
    engine_close(&e);
  }
  *elapsed = total;
  gltang_program_release(program);
  return sink;
}

static uint64_t run_source(const char * source, uint64_t iterations, double * elapsed, GLTANG_ValueKind expect, uint64_t fuel_slice) {
  return run_source_with(source, iterations, elapsed, expect, fuel_slice, NULL);
}

static uint64_t run_loop_run(uint64_t iterations, double * elapsed) {
  return run_source("s = 0; for (i = 0; i < 1000; i += 1) { s += i * 2; } s;", iterations, elapsed, GLTANG_KIND_INTEGER, 0);
}

static uint64_t run_fib_run(uint64_t iterations, double * elapsed) {
  return run_source("function fib(n) { if (n < 2) { return n; } return fib(n - 1) + fib(n - 2); } fib(15);", iterations, elapsed, GLTANG_KIND_INTEGER, 0);
}

static uint64_t run_string_run(uint64_t iterations, double * elapsed) {
  return run_source("s = \"\"; for (i = 0; i < 200; i += 1) { s = s + \"ab\"; } s.length;", iterations, elapsed, GLTANG_KIND_INTEGER, 0);
}

static uint64_t run_array_run(uint64_t iterations, double * elapsed) {
  return run_source("a = []; for (i = 0; i < 1000; i += 1) { a[i] = i; } a;", iterations, elapsed, GLTANG_KIND_ARRAY, 0);
}

static uint64_t run_polling_run(uint64_t iterations, double * elapsed) {
  /* The same loop as run-loop-1000, paused and resumed every 500 units of fuel. */
  return run_source("s = 0; for (i = 0; i < 1000; i += 1) { s += i * 2; } s;", iterations, elapsed, GLTANG_KIND_INTEGER, 500);
}

/* The host API. */

static bool bench_increment(GLTANG_NativeCall * call, void * user) {
  (void)user;
  gltang_call_return_integer(call, gltang_call_integer(call, 0) + 1);
  return true;
}

static void setup_native(GLTANG_Execution * execution) {
  GLTANG_Library * library = NULL;
  if (gltang_library_create(NULL, &library) != GLTANG_OK
      || gltang_library_add_native(library, "inc", bench_increment, NULL) != GLTANG_OK
      || gltang_execution_set_libraries(execution, library) != GLTANG_OK) {
    setup_failed("a native library");
  }
  gltang_library_release(library);
}

static GLTANG_Program * bench_template(void) {
  static GLTANG_Program * program;
  if (!program) {
    program = compile_source("print(\"<li>\"); print(\"item\"); print(\"</li>\");", GLTANG_PARSE_SCRIPT);
  }
  return program;
}

static void setup_template(GLTANG_Execution * execution) {
  GLTANG_Library * library = NULL;
  if (gltang_library_create(NULL, &library) != GLTANG_OK
      || gltang_library_add_template(library, "t", bench_template(), 100000, GLTANG_SCOPE_EMPTY) != GLTANG_OK
      || gltang_execution_set_libraries(execution, library) != GLTANG_OK) {
    setup_failed("a template library");
  }
  gltang_library_release(library);
}

/* The host asks for a poll at every statement, as a host that attaches a
 * debugger does. Nothing is pending, so every one of them is the unarmed fast
 * path of a poll. */
static void setup_statement_polls(GLTANG_Execution * execution) {
  if (gltang_execution_set_statement_polls(execution, true) != GLTANG_OK) {
    setup_failed("statement polls");
  }
}

static uint64_t use_member_run(uint64_t iterations, double * elapsed) {
  return run_source_with("s = 0.0; for (i = 0; i < 200; i += 1) { use math; s += math.pi; } s;", iterations, elapsed, GLTANG_KIND_FLOAT, 0, NULL);
}

static uint64_t native_call_run(uint64_t iterations, double * elapsed) {
  return run_source_with("use inc; n = 0; for (i = 0; i < 1000; i += 1) { n = inc(n); } n;", iterations, elapsed, GLTANG_KIND_INTEGER, 0, setup_native);
}

static uint64_t template_call_run(uint64_t iterations, double * elapsed) {
  return run_source_with("use t; n = 0; for (i = 0; i < 200; i += 1) { n += t().length; } n;", iterations, elapsed, GLTANG_KIND_INTEGER, 0, setup_template);
}

/*
 * The host-extensibility workarounds: what a host does today because it
 * cannot hand a template an array, a map or an object of its own, so that each
 * capability the host-extensibility work restores has a measured "before" to
 * compare with.
 *
 * A list of WORKAROUND_ITEMS links is rendered in C, one run of a scalar-only
 * item template per item, the outputs joined in C. That is what Defiant's
 * recent-posts widget does (defiant-core src/render/render.c, the loop over
 * `taken`). Its unit is one whole list, and the clock covers everything the
 * host does per item, because a context per item is the workaround's cost:
 * the "-precompiled" case compiles the item template once, the "-compiled" one
 * parses and compiles it for every item, as render.c does today.
 */
#define WORKAROUND_ITEMS 20

static const char workaround_item_source[] =
  "<% use title; use url; %><li><a href=\"<%= url %>\"><%= title %></a></li>";

static const char * const workaround_titles[WORKAROUND_ITEMS] = {
  "Home", "About us", "News & events", "Blog", "Products", "Services", "Support", "Contact",
  "Careers", "Press", "Partners", "Investors", "Terms", "Privacy", "Accessibility", "Sitemap",
  "Status", "Developers", "Community", "Search"};

static uint64_t workaround_list(uint64_t iterations, double * elapsed, bool compile_each) {
  GLTANG_Program * shared = compile_each ? NULL : compile_source(workaround_item_source, GLTANG_PARSE_TEMPLATE);
  uint64_t sink = 0;
  double start = now_ns();
  for (uint64_t it = 0; it < iterations; it++) {
    size_t total = 0;
    for (size_t k = 0; k < WORKAROUND_ITEMS; k++) {
      GLTANG_Program * program = compile_each ? compile_source(workaround_item_source, GLTANG_PARSE_TEMPLATE) : shared;
      char url[32];
      int url_length = snprintf(url, sizeof url, "/page/%zu", k);
      GLTANG_Library * library = NULL;
      if (gltang_library_create(NULL, &library) != GLTANG_OK
          || gltang_library_add_string(library, "title", workaround_titles[k], strlen(workaround_titles[k]), GLTANG_UNICODE_STRING_TYPE_HTML) != GLTANG_OK
          || gltang_library_add_string(library, "url", url, (size_t)url_length, GLTANG_UNICODE_STRING_TYPE_HTML_ATTRIBUTE) != GLTANG_OK) {
        setup_failed("an item library");
      }
      Engine e;
      engine_open(&e, program, GRCORE_UNLIMITED);
      if (gltang_execution_set_libraries(e.execution, library) != GLTANG_OK) {
        setup_failed("an item library attached");
      }
      gltang_library_release(library);
      GRCORE_Outcome outcome;
      if (grcore_run(e.context, gltang_execution_entry, e.execution, &outcome) != GRCORE_OK || outcome != GRCORE_OUTCOME_FINISHED) {
        setup_failed("an item run");
      }
      char * text = NULL;
      size_t length = 0;
      if (gltang_execution_output_render(e.execution, &text, &length) != GLTANG_OK || length == 0) {
        setup_failed("an item's output");
      }
      total += length;
      sink += (uint64_t)(unsigned char)text[length - 1u];
      gltang_buffer_free(text);
      engine_close(&e);
      if (compile_each) {
        gltang_program_release(program);
      }
    }
    sink += total;
  }
  *elapsed = now_ns() - start;
  if (shared) {
    gltang_program_release(shared);
  }
  return sink;
}

static uint64_t workaround_list_precompiled_run(uint64_t iterations, double * elapsed) {
  return workaround_list(iterations, elapsed, false);
}

static uint64_t workaround_list_compiled_run(uint64_t iterations, double * elapsed) {
  return workaround_list(iterations, elapsed, true);
}

/*
 * An object emulated with nested libraries: `account` is a sub-library whose
 * members are its fields, and `account.roles` a sub-library of booleans. The
 * template reads three fields 200 times. Expected: (11 + 42 + 1) * 200.
 */
static void setup_account_libraries(GLTANG_Execution * execution) {
  GLTANG_Library * root = NULL;
  GLTANG_Library * account = NULL;
  GLTANG_Library * roles = NULL;
  if (gltang_library_create(NULL, &root) != GLTANG_OK
      || gltang_library_create("account", &account) != GLTANG_OK
      || gltang_library_create("roles", &roles) != GLTANG_OK
      || gltang_library_add_string(account, "name", "Ann Example", 11, GLTANG_UNICODE_STRING_TYPE_HTML) != GLTANG_OK
      || gltang_library_add_string(account, "email", "ann@example.com", 15, GLTANG_UNICODE_STRING_TYPE_HTML) != GLTANG_OK
      || gltang_library_add_integer(account, "id", 42) != GLTANG_OK
      || gltang_library_add_bool(roles, "admin", true) != GLTANG_OK
      || gltang_library_add_bool(roles, "editor", false) != GLTANG_OK
      || gltang_library_add_library(account, roles) != GLTANG_OK
      || gltang_library_add_library(root, account) != GLTANG_OK
      || gltang_execution_set_libraries(execution, root) != GLTANG_OK) {
    setup_failed("an account emulated with libraries");
  }
  gltang_library_release(roles);
  gltang_library_release(account);
  gltang_library_release(root);
}

static uint64_t workaround_account_run(uint64_t iterations, double * elapsed) {
  have_expected_integer = 1;
  expected_integer = (11 + 42 + 1) * 200;
  uint64_t sink = run_source_with(
      "use account; n = 0; for (i = 0; i < 200; i += 1) { n += account.name.length + account.id; if (account.roles.admin) { n += 1; } } n;",
      iterations, elapsed, GLTANG_KIND_INTEGER, 0, setup_account_libraries);
  have_expected_integer = 0;
  return sink;
}

/*
 * Host-described values (story 2 of spec-tang-host-extensibility). The same 20-link
 * list as the workarounds above, rendered by one template in one run from a host
 * array of maps, so that the first two cases are comparable with
 * "workaround-list-20-precompiled": "-built" builds the description in the clock
 * (a host builds it per request, as the workaround adds its strings per item) and
 * "-sealed" builds it once and shares it (a menu that does not change).
 */
static const char described_list_source[] =
  "<% use links; %><% for (l : links) { %><li><a href=\"<%= l[\"url\"] %>\"><%= l[\"title\"] %></a></li><% } %>";

static GLTANG_ValueDescription * described_list_description(void) {
  GLTANG_ValueDescription * d = NULL;
  GLTANG_ValueRef array = {0};
  if (gltang_value_description_create(NULL, &d) != GLTANG_OK || gltang_value_array(d, &array) != GLTANG_OK) {
    setup_failed("a described list");
  }
  for (size_t k = 0; k < WORKAROUND_ITEMS; k++) {
    char url[32];
    int url_length = snprintf(url, sizeof url, "/page/%zu", k);
    GLTANG_ValueRef map = {0}, title = {0}, link = {0};
    if (gltang_value_map(d, &map) != GLTANG_OK
        || gltang_value_string(d, workaround_titles[k], strlen(workaround_titles[k]), GLTANG_UNICODE_STRING_TYPE_HTML, &title) != GLTANG_OK
        || gltang_value_string(d, url, (size_t)url_length, GLTANG_UNICODE_STRING_TYPE_HTML_ATTRIBUTE, &link) != GLTANG_OK
        || gltang_value_map_set(d, map, "title", 5, GLTANG_UNICODE_STRING_TYPE_TRUSTED, title) != GLTANG_OK
        || gltang_value_map_set(d, map, "url", 3, GLTANG_UNICODE_STRING_TYPE_TRUSTED, link) != GLTANG_OK
        || gltang_value_array_push(d, array, map) != GLTANG_OK) {
      setup_failed("a described list item");
    }
  }
  if (gltang_value_set_root(d, array) != GLTANG_OK || gltang_value_description_seal(d) != GLTANG_OK) {
    setup_failed("a described list root");
  }
  return d;
}

static uint64_t described_list(uint64_t iterations, double * elapsed, bool build_each) {
  GLTANG_Program * program = compile_source(described_list_source, GLTANG_PARSE_TEMPLATE);
  GLTANG_ValueDescription * shared = build_each ? NULL : described_list_description();
  uint64_t sink = 0;
  double start = now_ns();
  for (uint64_t it = 0; it < iterations; it++) {
    GLTANG_ValueDescription * description = build_each ? described_list_description() : shared;
    GLTANG_Library * library = NULL;
    if (gltang_library_create(NULL, &library) != GLTANG_OK || gltang_library_add_value(library, "links", description) != GLTANG_OK) {
      setup_failed("a library of a described list");
    }
    Engine e;
    engine_open(&e, program, GRCORE_UNLIMITED);
    if (gltang_execution_set_libraries(e.execution, library) != GLTANG_OK) {
      setup_failed("a described list attached");
    }
    gltang_library_release(library);
    GRCORE_Outcome outcome;
    if (grcore_run(e.context, gltang_execution_entry, e.execution, &outcome) != GRCORE_OK || outcome != GRCORE_OUTCOME_FINISHED) {
      setup_failed("a described list run");
    }
    char * text = NULL;
    size_t length = 0;
    if (gltang_execution_output_render(e.execution, &text, &length) != GLTANG_OK || length == 0 || strstr(text, "News &amp; events") == NULL) {
      setup_failed("a described list's output (the titles must be escaped)");
    }
    sink += length + (uint64_t)(unsigned char)text[length - 1u];
    gltang_buffer_free(text);
    engine_close(&e);
    if (build_each) {
      gltang_value_description_release(description);
    }
  }
  *elapsed = now_ns() - start;
  gltang_value_description_release(shared);
  gltang_program_release(program);
  return sink;
}

static uint64_t described_list_built_run(uint64_t iterations, double * elapsed) {
  return described_list(iterations, elapsed, true);
}

static uint64_t described_list_sealed_run(uint64_t iterations, double * elapsed) {
  return described_list(iterations, elapsed, false);
}

/*
 * What a reach costs by the shape of what is reached: a description held by a
 * library and read with `use`, the context made and run for each iteration, so
 * the clock covers one materialization and what is around it. Each is checked by
 * the result's kind and size.
 */
static GLTANG_ValueDescription * bench_description;

static void setup_bench_description(GLTANG_Execution * execution) {
  GLTANG_Library * root = NULL;
  if (gltang_library_create(NULL, &root) != GLTANG_OK || gltang_library_add_value(root, "cfg", bench_description) != GLTANG_OK
      || gltang_execution_set_libraries(execution, root) != GLTANG_OK) {
    setup_failed("a described value attached");
  }
  gltang_library_release(root);
}

/** An array of `count` integers: the cheapest element, so the per-element cost of the copy. */
static GLTANG_ValueDescription * described_integers(size_t count) {
  GLTANG_ValueLimits wide = {sizeof wide, count + 16u, 0, 0};
  GLTANG_ValueDescription * d = NULL;
  GLTANG_ValueRef array = {0};
  if (gltang_value_description_create(&wide, &d) != GLTANG_OK || gltang_value_array(d, &array) != GLTANG_OK) {
    setup_failed("a wide description");
  }
  for (size_t i = 0; i < count; i++) {
    GLTANG_ValueRef n = {0};
    if (gltang_value_integer(d, (int64_t)i, &n) != GLTANG_OK || gltang_value_array_push(d, array, n) != GLTANG_OK) {
      setup_failed("a wide description element");
    }
  }
  if (gltang_value_set_root(d, array) != GLTANG_OK || gltang_value_description_seal(d) != GLTANG_OK) {
    setup_failed("a wide description root");
  }
  return d;
}

/** An array of `count` strings of 12 bytes: an allocation for each element. */
static GLTANG_ValueDescription * described_strings(size_t count) {
  GLTANG_ValueLimits wide = {sizeof wide, count + 16u, 0, 0};
  GLTANG_ValueDescription * d = NULL;
  GLTANG_ValueRef array = {0};
  if (gltang_value_description_create(&wide, &d) != GLTANG_OK || gltang_value_array(d, &array) != GLTANG_OK) {
    setup_failed("a description of strings");
  }
  for (size_t i = 0; i < count; i++) {
    GLTANG_ValueRef s = {0};
    if (gltang_value_string(d, "twelve bytes", 12, GLTANG_UNICODE_STRING_TYPE_HTML, &s) != GLTANG_OK || gltang_value_array_push(d, array, s) != GLTANG_OK) {
      setup_failed("a description of strings element");
    }
  }
  if (gltang_value_set_root(d, array) != GLTANG_OK || gltang_value_description_seal(d) != GLTANG_OK) {
    setup_failed("a description of strings root");
  }
  return d;
}

/** Arrays nested `depth` deep, each holding the next and an integer. */
static GLTANG_ValueDescription * described_deep(size_t depth) {
  GLTANG_ValueDescription * d = NULL;
  GLTANG_ValueRef root = {0}, previous = {0};
  if (gltang_value_description_create(NULL, &d) != GLTANG_OK || gltang_value_array(d, &root) != GLTANG_OK) {
    setup_failed("a deep description");
  }
  previous = root;
  for (size_t k = 1; k < depth; k++) {
    GLTANG_ValueRef next = {0}, n = {0};
    if (gltang_value_array(d, &next) != GLTANG_OK || gltang_value_integer(d, (int64_t)k, &n) != GLTANG_OK || gltang_value_array_push(d, previous, n) != GLTANG_OK
        || gltang_value_array_push(d, previous, next) != GLTANG_OK) {
      setup_failed("a deep description level");
    }
    previous = next;
  }
  if (gltang_value_set_root(d, root) != GLTANG_OK || gltang_value_description_seal(d) != GLTANG_OK) {
    setup_failed("a deep description root");
  }
  return d;
}

/** A map `{a: {b: 7, c: [0..999]}, d: "text"}`: a path read goes through it. */
static GLTANG_ValueDescription * described_path(void) {
  GLTANG_ValueLimits wide = {sizeof wide, 2000, 0, 0};
  GLTANG_ValueDescription * d = NULL;
  GLTANG_ValueRef top = {0}, a = {0}, b = {0}, c = {0}, text = {0};
  if (gltang_value_description_create(&wide, &d) != GLTANG_OK || gltang_value_map(d, &top) != GLTANG_OK || gltang_value_map(d, &a) != GLTANG_OK
      || gltang_value_integer(d, 7, &b) != GLTANG_OK || gltang_value_array(d, &c) != GLTANG_OK
      || gltang_value_string(d, "text", 4, GLTANG_UNICODE_STRING_TYPE_TRUSTED, &text) != GLTANG_OK) {
    setup_failed("a path description");
  }
  for (int i = 0; i < 1000; i++) {
    GLTANG_ValueRef n = {0};
    if (gltang_value_integer(d, i, &n) != GLTANG_OK || gltang_value_array_push(d, c, n) != GLTANG_OK) {
      setup_failed("a path description element");
    }
  }
  if (gltang_value_map_set(d, a, "b", 1, GLTANG_UNICODE_STRING_TYPE_TRUSTED, b) != GLTANG_OK || gltang_value_map_set(d, a, "c", 1, GLTANG_UNICODE_STRING_TYPE_TRUSTED, c) != GLTANG_OK
      || gltang_value_map_set(d, top, "a", 1, GLTANG_UNICODE_STRING_TYPE_TRUSTED, a) != GLTANG_OK || gltang_value_map_set(d, top, "d", 1, GLTANG_UNICODE_STRING_TYPE_TRUSTED, text) != GLTANG_OK
      || gltang_value_set_root(d, top) != GLTANG_OK || gltang_value_description_seal(d) != GLTANG_OK) {
    setup_failed("a path description root");
  }
  return d;
}

static uint64_t described_reach_run(GLTANG_ValueDescription * d, const char * source, GLTANG_ValueKind kind, uint64_t iterations, double * elapsed) {
  bench_description = d;
  uint64_t sink = run_source_with(source, iterations, elapsed, kind, 0, setup_bench_description);
  gltang_value_description_release(d);
  bench_description = NULL;
  return sink;
}

static uint64_t described_wide_run(uint64_t iterations, double * elapsed) {
  have_expected_integer = 1;
  expected_integer = 50000;
  uint64_t sink = described_reach_run(described_integers(50000), "use cfg; cfg.size;", GLTANG_KIND_INTEGER, iterations, elapsed);
  have_expected_integer = 0;
  return sink;
}

static uint64_t described_strings_run(uint64_t iterations, double * elapsed) {
  have_expected_integer = 1;
  expected_integer = 10000;
  uint64_t sink = described_reach_run(described_strings(10000), "use cfg; cfg.size;", GLTANG_KIND_INTEGER, iterations, elapsed);
  have_expected_integer = 0;
  return sink;
}

static uint64_t described_deep_run(uint64_t iterations, double * elapsed) {
  have_expected_integer = 1;
  expected_integer = 2;
  uint64_t sink = described_reach_run(described_deep(60), "use cfg; cfg.size;", GLTANG_KIND_INTEGER, iterations, elapsed);
  have_expected_integer = 0;
  return sink;
}

static uint64_t described_path_run(uint64_t iterations, double * elapsed) {
  have_expected_integer = 1;
  expected_integer = 7;
  uint64_t sink = described_reach_run(described_path(), "use cfg.a.b as x; x;", GLTANG_KIND_INTEGER, iterations, elapsed);
  have_expected_integer = 0;
  return sink;
}

/** The reach alone, against the same script on a program-built array of the same shape: the cost of the host's data being a description. */
static uint64_t built_in_script_wide_run(uint64_t iterations, double * elapsed) {
  have_expected_integer = 1;
  expected_integer = 50000;
  uint64_t sink = run_source_with("cfg = [0] * 50000; cfg.size;", iterations, elapsed, GLTANG_KIND_INTEGER, 0, NULL);
  have_expected_integer = 0;
  return sink;
}

/*
 * Natives that touch values through handles (story 3 of spec-tang-host-extensibility).
 * The scalar native (run-native-call-1000) is the "before": these show what a
 * handle scope costs, and what a native that reads or builds a container costs.
 */
static bool bench_sum_titles(GLTANG_NativeCall * call, void * user) {
  (void)user;
  GLTANG_Handle rows;
  if (gltang_call_arg(call, 0, &rows) != GLTANG_OK) {
    return false;
  }
  int64_t total = 0;
  size_t count = gltang_handle_array_length(call, rows);
  for (size_t i = 0; i < count; i++) {
    GLTANG_Handle row, title;
    bool found;
    if (gltang_handle_push_frame(call) != GLTANG_OK || gltang_handle_array_get(call, rows, i, &row) != GLTANG_OK
        || gltang_handle_map_get(call, row, "title", 5, &found, &title) != GLTANG_OK || !found) {
      return false;
    }
    size_t length = 0;
    (void)gltang_handle_text(call, title, &length);
    total += (int64_t)length;
    (void)gltang_handle_pop_frame(call);
  }
  gltang_call_return_integer(call, total);
  return true;
}

static bool bench_make_rows(GLTANG_NativeCall * call, void * user) {
  (void)user;
  GLTANG_Handle rows;
  if (gltang_handle_make_array(call, WORKAROUND_ITEMS, &rows) != GLTANG_OK) {
    return false;
  }
  for (size_t k = 0; k < WORKAROUND_ITEMS; k++) {
    GLTANG_Handle row, title, url;
    if (gltang_handle_push_frame(call) != GLTANG_OK || gltang_handle_make_map(call, 2, &row) != GLTANG_OK
        || gltang_handle_make_string(call, workaround_titles[k], strlen(workaround_titles[k]), GLTANG_UNICODE_STRING_TYPE_HTML, &title) != GLTANG_OK
        || gltang_handle_make_string(call, "/page", 5, GLTANG_UNICODE_STRING_TYPE_HTML_ATTRIBUTE, &url) != GLTANG_OK
        || gltang_handle_map_set(call, row, "title", 5, GLTANG_UNICODE_STRING_TYPE_TRUSTED, title) != GLTANG_OK
        || gltang_handle_map_set(call, row, "url", 3, GLTANG_UNICODE_STRING_TYPE_TRUSTED, url) != GLTANG_OK
        || gltang_handle_array_push(call, rows, row) != GLTANG_OK || gltang_handle_pop_frame(call) != GLTANG_OK) {
      return false;
    }
  }
  gltang_call_return_handle(call, rows);
  return true;
}

static bool bench_bound_seven(GLTANG_NativeCall * call, void * user) {
  (void)user;
  GLTANG_Handle bound;
  if (gltang_call_bound(call, &bound) != GLTANG_OK) {
    return false;
  }
  gltang_call_return_integer(call, gltang_handle_integer(call, bound));
  return true;
}

static bool bench_make_bound(GLTANG_NativeCall * call, void * user) {
  (void)user;
  GLTANG_Handle seven, method;
  if (gltang_handle_make_integer(call, 7, &seven) != GLTANG_OK || gltang_handle_make_native(call, bench_bound_seven, NULL, seven, &method) != GLTANG_OK) {
    return false;
  }
  gltang_call_return_handle(call, method);
  return true;
}

static void setup_handle_natives(GLTANG_Execution * execution) {
  GLTANG_Library * library = NULL;
  if (gltang_library_create(NULL, &library) != GLTANG_OK
      || gltang_library_add_native(library, "sum_titles", bench_sum_titles, NULL) != GLTANG_OK
      || gltang_library_add_native(library, "make_rows", bench_make_rows, NULL) != GLTANG_OK
      || gltang_library_add_native(library, "make_bound", bench_make_bound, NULL) != GLTANG_OK
      || gltang_execution_set_libraries(execution, library) != GLTANG_OK) {
    setup_failed("a library of handle natives");
  }
  gltang_library_release(library);
}

static uint64_t handle_read_run(uint64_t iterations, double * elapsed) {
  have_expected_integer = 1;
  expected_integer = 290 * 100;
  uint64_t sink = run_source_with(
      "use sum_titles; rows = []; for (i = 0; i < 20; i += 1) { rows[i] = {title: \"title number \" + i, url: \"/p\"}; } n = 0; for (j = 0; j < 100; j += 1) { n += sum_titles(rows); } n;",
      iterations, elapsed, GLTANG_KIND_INTEGER, 0, setup_handle_natives);
  have_expected_integer = 0;
  return sink;
}

static uint64_t handle_build_run(uint64_t iterations, double * elapsed) {
  have_expected_integer = 1;
  expected_integer = 20 * 20;
  uint64_t sink = run_source_with("use make_rows; n = 0; for (j = 0; j < 20; j += 1) { r = make_rows(); n += r.size; } n;", iterations, elapsed, GLTANG_KIND_INTEGER, 0, setup_handle_natives);
  have_expected_integer = 0;
  return sink;
}

static uint64_t handle_bound_run(uint64_t iterations, double * elapsed) {
  have_expected_integer = 1;
  expected_integer = 7 * 1000;
  uint64_t sink = run_source_with("use make_bound; m = make_bound(); n = 0; for (i = 0; i < 1000; i += 1) { n += m(); } n;", iterations, elapsed, GLTANG_KIND_INTEGER, 0, setup_handle_natives);
  have_expected_integer = 0;
  return sink;
}

/*
 * The rest of the host API (story 4 of spec-tang-host-extensibility): a native
 * that reads the host context (against run-native-call-1000), a `use` that finds
 * its library in the language layer (against the same `use` of a library the
 * execution holds), and print with an output sink attached (against print
 * without one).
 */
static bool bench_read_context(GLTANG_NativeCall * call, void * user) {
  (void)user;
  const int64_t * context = (const int64_t *)gltang_call_host_context(call);
  gltang_call_return_integer(call, context ? *context : 0);
  return true;
}

static void setup_context_native(GLTANG_Execution * execution) {
  static int64_t context = 1;
  GLTANG_Library * library = NULL;
  if (gltang_library_create(NULL, &library) != GLTANG_OK
      || gltang_library_add_native(library, "ctx", bench_read_context, NULL) != GLTANG_OK
      || gltang_execution_set_libraries(execution, library) != GLTANG_OK
      || gltang_execution_set_host_context(execution, &context) != GLTANG_OK) {
    setup_failed("a native that reads the host context");
  }
  gltang_library_release(library);
}

static uint64_t host_context_call_run(uint64_t iterations, double * elapsed) {
  have_expected_integer = 1;
  expected_integer = 1000;
  uint64_t sink = run_source_with("use ctx; n = 0; for (i = 0; i < 1000; i += 1) { n += ctx(); } n;", iterations, elapsed, GLTANG_KIND_INTEGER, 0, setup_context_native);
  have_expected_integer = 0;
  return sink;
}

static GLTANG_Library * bench_pages(void) {
  GLTANG_Library * pages = NULL;
  GLTANG_Library * root = NULL;
  if (gltang_library_create("pages", &pages) != GLTANG_OK || gltang_library_add_integer(pages, "n", 3) != GLTANG_OK
      || gltang_library_create(NULL, &root) != GLTANG_OK || gltang_library_add_library(root, pages) != GLTANG_OK) {
    setup_failed("a library named pages");
  }
  gltang_library_release(pages);
  return root;
}

static void setup_pages_in_execution(GLTANG_Execution * execution) {
  GLTANG_Library * root = bench_pages();
  if (gltang_execution_set_libraries(execution, root) != GLTANG_OK) {
    setup_failed("the execution's library");
  }
  gltang_library_release(root);
}

#define PAGES_SOURCE "n = 0; for (i = 0; i < 200; i += 1) { use pages; n += pages.n; } n;"

static uint64_t language_layer_use_run(uint64_t iterations, double * elapsed) {
  GLTANG_Library * root = bench_pages();
  if (gltang_language_set_library(root) != GLTANG_OK) {
    setup_failed("the language layer");
  }
  gltang_library_release(root);
  have_expected_integer = 1;
  expected_integer = 600;
  uint64_t sink = run_source_with(PAGES_SOURCE, iterations, elapsed, GLTANG_KIND_INTEGER, 0, NULL);
  have_expected_integer = 0;
  (void)gltang_language_set_library(NULL);
  return sink;
}

static uint64_t execution_library_use_run(uint64_t iterations, double * elapsed) {
  have_expected_integer = 1;
  expected_integer = 600;
  uint64_t sink = run_source_with(PAGES_SOURCE, iterations, elapsed, GLTANG_KIND_INTEGER, 0, setup_pages_in_execution);
  have_expected_integer = 0;
  return sink;
}

static bool bench_count_sink(void * user, const char * bytes, size_t length, GLTANG_String_Type type) {
  (void)bytes;
  (void)type;
  *(size_t *)user += length;
  return true;
}

static void setup_output_sink(GLTANG_Execution * execution) {
  static size_t delivered;
  if (gltang_execution_set_output_sink(execution, bench_count_sink, &delivered) != GLTANG_OK) {
    setup_failed("an output sink");
  }
}

#define PRINT_SOURCE "for (i = 0; i < 1000; i += 1) { print(\"line \"); print(i); } 0;"

static uint64_t print_no_sink_run(uint64_t iterations, double * elapsed) {
  return run_source_with(PRINT_SOURCE, iterations, elapsed, GLTANG_KIND_INTEGER, 0, NULL);
}

static uint64_t print_with_sink_run(uint64_t iterations, double * elapsed) {
  return run_source_with(PRINT_SOURCE, iterations, elapsed, GLTANG_KIND_INTEGER, 0, setup_output_sink);
}

/*
 * The custom kind (story 5 of spec-tang-host-extensibility): an add on a
 * host-defined `money` (its raw bytes an amount; the add makes a new instance)
 * against the same loop on integers (and run-string-build-200 for strings), an
 * attribute read on it against a map's, and making instances. The registry is
 * made once for the process and is thread-safe, so every engine attaches it.
 */
static const GLTANG_Type * bench_money;

static int64_t bench_amount(GLTANG_NativeCall * call, GLTANG_Handle h) {
  int64_t a = 0;
  (void)gltang_handle_custom_read_bytes(call, h, 0, &a, sizeof a);
  return a;
}

static GLTANG_OpStatus bench_money_answer(GLTANG_NativeCall * call, int64_t amount) {
  GLTANG_Handle h;
  if (gltang_handle_make_custom(call, bench_money, &h) != GLTANG_OK || gltang_handle_custom_write_bytes(call, h, 0, &amount, sizeof amount) != GLTANG_OK) {
    return GLTANG_OP_ERROR;
  }
  gltang_call_return_handle(call, h);
  return GLTANG_OP_OK;
}

static GLTANG_OpStatus bench_money_add(GLTANG_NativeCall * call, void * user, GLTANG_Handle self, GLTANG_Handle other, bool self_is_lhs, bool is_assignment) {
  (void)user;
  (void)self_is_lhs;
  (void)is_assignment;
  if (gltang_handle_kind(call, other) != GLTANG_KIND_INTEGER) {
    return GLTANG_OP_DECLINE;
  }
  return bench_money_answer(call, bench_amount(call, self) + gltang_handle_integer(call, other));
}

static GLTANG_OpStatus bench_money_get(GLTANG_NativeCall * call, void * user, GLTANG_Handle self, GLTANG_Handle name) {
  (void)user;
  size_t length = 0;
  const char * text = gltang_handle_text(call, name, &length);
  if (!text || length != 6 || memcmp(text, "amount", 6) != 0) {
    return GLTANG_OP_DECLINE;
  }
  gltang_call_return_integer(call, bench_amount(call, self));
  return GLTANG_OP_OK;
}

static bool bench_make_money(GLTANG_NativeCall * call, void * user) {
  (void)user;
  return bench_money_answer(call, gltang_call_integer(call, 0)) == GLTANG_OP_OK;
}

static GLTANG_TypeRegistry * bench_types(void) {
  static GLTANG_TypeRegistry * registry;
  if (!registry) {
    GLTANG_TypeDescriptor d = GLTANG_TYPE_DESCRIPTOR_INIT;
    d.header.name = "money";
    d.header.version = 1;
    d.header.byte_count = sizeof(int64_t);
    d.header.flags |= GRCORE_HOST_TYPE_THREAD_SAFE;
    d.table.add = bench_money_add;
    d.table.attribute_get = bench_money_get;
    if (gltang_type_registry_create(&registry) != GLTANG_OK || gltang_type_registry_add(registry, &d, &bench_money) != GLTANG_OK) {
      setup_failed("the custom type");
    }
  }
  return registry;
}

static void setup_custom(GLTANG_Execution * execution) {
  GLTANG_Library * library = NULL;
  if (gltang_library_create(NULL, &library) != GLTANG_OK
      || gltang_library_add_native(library, "money", bench_make_money, NULL) != GLTANG_OK
      || gltang_execution_set_libraries(execution, library) != GLTANG_OK
      || gltang_execution_attach_types(execution, bench_types()) != GLTANG_OK) {
    setup_failed("the custom type's library");
  }
  gltang_library_release(library);
}

static uint64_t custom_add_run(uint64_t iterations, double * elapsed) {
  have_expected_integer = 1;
  expected_integer = 1001;
  uint64_t sink = run_source_with("use money; m = money(1); for (i = 0; i < 1000; i += 1) { m = m + 1; } m.amount;", iterations, elapsed, GLTANG_KIND_INTEGER, 0, setup_custom);
  have_expected_integer = 0;
  return sink;
}

static uint64_t custom_integer_add_run(uint64_t iterations, double * elapsed) {
  have_expected_integer = 1;
  expected_integer = 1001;
  uint64_t sink = run_source_with("use money; m = 1; for (i = 0; i < 1000; i += 1) { m = m + 1; } m;", iterations, elapsed, GLTANG_KIND_INTEGER, 0, setup_custom);
  have_expected_integer = 0;
  return sink;
}

static uint64_t custom_attr_run(uint64_t iterations, double * elapsed) {
  have_expected_integer = 1;
  expected_integer = 7000;
  uint64_t sink = run_source_with("use money; m = money(7); n = 0; for (i = 0; i < 1000; i += 1) { n += m.amount; } n;", iterations, elapsed, GLTANG_KIND_INTEGER, 0, setup_custom);
  have_expected_integer = 0;
  return sink;
}

static uint64_t custom_map_attr_run(uint64_t iterations, double * elapsed) {
  have_expected_integer = 1;
  expected_integer = 7000;
  uint64_t sink = run_source_with("use money; m = {amount: 7}; n = 0; for (i = 0; i < 1000; i += 1) { n += m.amount; } n;", iterations, elapsed, GLTANG_KIND_INTEGER, 0, setup_custom);
  have_expected_integer = 0;
  return sink;
}

static uint64_t custom_make_run(uint64_t iterations, double * elapsed) {
  have_expected_integer = 1;
  expected_integer = 999;
  uint64_t sink = run_source_with("use money; m = null; for (i = 0; i < 1000; i += 1) { m = money(i); } m.amount;", iterations, elapsed, GLTANG_KIND_INTEGER, 0, setup_custom);
  have_expected_integer = 0;
  return sink;
}

#ifdef GLTANG_WITH_JIT
/*
 * The same loops compiled at their first poll (story 10): the add and the attribute read are made by the
 * type's operation from compiled code, through the inline cache, with no exit. A row that left compiled code,
 * or ran no operation of the type there, aborts: it would be the interpreter's figure under the compiled
 * row's name.
 */
static void setup_custom_jit_on(GLTANG_Execution * execution) {
  setup_custom(execution);
  if (gltang_execution_set_jit_threshold(execution, 1) != GLTANG_OK) {
    setup_failed("the JIT threshold");
  }
}

static void require_compiled_custom(void) {
  if (last_jit_stats.functions_compiled == 0 || last_jit_stats.entries == 0 || last_jit_stats.custom_calls == 0 || last_jit_stats.ic_hits == 0
      || last_jit_stats.deopts != 0) {
    setup_failed("a compiled host-type row that left compiled code or made no host operation there");
  }
}

static uint64_t custom_add_compiled_run(uint64_t iterations, double * elapsed) {
  have_expected_integer = 1;
  expected_integer = 1001;
  uint64_t sink = run_source_with("use money; m = money(1); for (i = 0; i < 1000; i += 1) { m = m + 1; } m.amount;", iterations, elapsed, GLTANG_KIND_INTEGER, 0, setup_custom_jit_on);
  have_expected_integer = 0;
  require_compiled_custom();
  return sink;
}

static uint64_t custom_attr_compiled_run(uint64_t iterations, double * elapsed) {
  have_expected_integer = 1;
  expected_integer = 7000;
  uint64_t sink = run_source_with("use money; m = money(7); n = 0; for (i = 0; i < 1000; i += 1) { n += m.amount; } n;", iterations, elapsed, GLTANG_KIND_INTEGER, 0, setup_custom_jit_on);
  have_expected_integer = 0;
  require_compiled_custom();
  return sink;
}
#endif

/*
 * The cases of spec-tang-host-extensibility story 6. The first four run on any
 * lang-tang (a build with GLTANG_BENCH_NO_TYPE_OPERATIONS leaves out the rest): the
 * truth tests, an array's `for`, and a string's and an array's own attribute,
 * which are the paths the story's hooks sit beside and must leave level. The
 * others use the story's operations: a host collection's `for`, a callable
 * instance, a truthy instance, a cast, a host attribute of a string.
 */
static uint64_t builtin_truth_run(uint64_t iterations, double * elapsed) {
  have_expected_integer = 1;
  expected_integer = 2998;
  uint64_t sink = run_source_with("n = 0; b = true; for (i = 0; i < 1000; i += 1) { if (i) { n += 1; } if (!b) { n += 5; } if (i && n) { n += 1; } if (b || i) { n += 1; } } n;", iterations, elapsed, GLTANG_KIND_INTEGER, 0, NULL);
  have_expected_integer = 0;
  return sink;
}

static uint64_t array_for_run(uint64_t iterations, double * elapsed) {
  have_expected_integer = 1;
  expected_integer = 1998000;
  uint64_t sink = run_source_with("a = []; for (i = 0; i < 1000; i += 1) { a[i] = i; } n = 0; for (r = 0; r < 4; r += 1) { for (x : a) { n += x; } } n;", iterations, elapsed, GLTANG_KIND_INTEGER, 0, NULL);
  have_expected_integer = 0;
  return sink;
}

static uint64_t string_attr_run(uint64_t iterations, double * elapsed) {
  have_expected_integer = 1;
  expected_integer = 5000;
  uint64_t sink = run_source_with("s = \"hello\"; n = 0; for (i = 0; i < 1000; i += 1) { n += s.length; } n;", iterations, elapsed, GLTANG_KIND_INTEGER, 0, NULL);
  have_expected_integer = 0;
  return sink;
}

static uint64_t array_attr_run(uint64_t iterations, double * elapsed) {
  have_expected_integer = 1;
  expected_integer = 3000;
  uint64_t sink = run_source_with("a = [1, 2, 3]; n = 0; for (i = 0; i < 1000; i += 1) { n += a.size; } n;", iterations, elapsed, GLTANG_KIND_INTEGER, 0, NULL);
  have_expected_integer = 0;
  return sink;
}

#ifndef GLTANG_BENCH_NO_TYPE_OPERATIONS
static const GLTANG_Type * bench_coll;

static bool bench_coll_read(GLTANG_NativeCall * call, GLTANG_Handle h, int64_t * state) {
  return gltang_handle_custom_read_bytes(call, h, 0, state, 2u * sizeof(int64_t)) == GLTANG_OK;
}

static GLTANG_OpStatus bench_coll_begin(GLTANG_NativeCall * call, void * user, GLTANG_Handle self) {
  (void)user;
  int64_t state[2];
  GLTANG_Handle h;
  if (!bench_coll_read(call, self, state) || gltang_handle_make_custom(call, bench_coll, &h) != GLTANG_OK) {
    return GLTANG_OP_ERROR;
  }
  state[1] = 0;
  if (gltang_handle_custom_write_bytes(call, h, 0, state, sizeof state) != GLTANG_OK) {
    return GLTANG_OP_ERROR;
  }
  gltang_call_return_handle(call, h);
  return GLTANG_OP_OK;
}

static GLTANG_OpStatus bench_coll_next(GLTANG_NativeCall * call, void * user, GLTANG_Handle self) {
  (void)user;
  int64_t state[2];
  if (!bench_coll_read(call, self, state)) {
    return GLTANG_OP_ERROR;
  }
  if (state[1] >= state[0]) {
    return GLTANG_OP_DONE;
  }
  ++state[1];
  if (gltang_handle_custom_write_bytes(call, self, 0, state, sizeof state) != GLTANG_OK) {
    return GLTANG_OP_ERROR;
  }
  gltang_call_return_integer(call, state[1]);
  return GLTANG_OP_OK;
}

static GLTANG_OpStatus bench_coll_call(GLTANG_NativeCall * call, void * user, GLTANG_Handle self, const GLTANG_Handle * args, size_t argc) {
  (void)user;
  (void)self;
  gltang_call_return_integer(call, argc ? gltang_handle_integer(call, args[0]) + 1 : 0);
  return GLTANG_OP_OK;
}

static GLTANG_OpStatus bench_coll_cast(GLTANG_NativeCall * call, void * user, GLTANG_Handle self, GLTANG_CastTarget target) {
  (void)user;
  int64_t state[2];
  if (target != GLTANG_CAST_TARGET_INT || !bench_coll_read(call, self, state)) {
    return GLTANG_OP_DECLINE;
  }
  gltang_call_return_integer(call, state[0]);
  return GLTANG_OP_OK;
}

static GLTANG_OpStatus bench_coll_truthy(GLTANG_NativeCall * call, void * user, GLTANG_Handle self, bool * out) {
  (void)user;
  int64_t state[2];
  if (!bench_coll_read(call, self, state)) {
    return GLTANG_OP_DECLINE;
  }
  *out = state[0] != 0;
  return GLTANG_OP_OK;
}

static GLTANG_OpStatus bench_coll_to_string(GLTANG_NativeCall * call, void * user, GLTANG_Handle self) {
  (void)user;
  (void)self;
  GLTANG_Handle h;
  if (gltang_handle_make_string(call, "coll", 4, GLTANG_UNICODE_STRING_TYPE_TRUSTED, &h) != GLTANG_OK) {
    return GLTANG_OP_ERROR;
  }
  gltang_call_return_handle(call, h);
  return GLTANG_OP_OK;
}

static GLTANG_OpStatus bench_slug(GLTANG_NativeCall * call, void * user, GLTANG_Handle self) {
  (void)user;
  (void)self;
  gltang_call_return_integer(call, 7);
  return GLTANG_OP_OK;
}

static bool bench_make_coll(GLTANG_NativeCall * call, void * user) {
  (void)user;
  int64_t state[2] = {gltang_call_integer(call, 0), 0};
  GLTANG_Handle h;
  if (gltang_handle_make_custom(call, bench_coll, &h) != GLTANG_OK || gltang_handle_custom_write_bytes(call, h, 0, state, sizeof state) != GLTANG_OK) {
    return false;
  }
  gltang_call_return_handle(call, h);
  return true;
}

static GLTANG_TypeRegistry * bench_coll_types(void) {
  static GLTANG_TypeRegistry * registry;
  if (!registry) {
    GLTANG_TypeDescriptor d = GLTANG_TYPE_DESCRIPTOR_INIT;
    d.header.name = "coll";
    d.header.version = 1;
    d.header.byte_count = 2u * sizeof(int64_t);
    d.header.flags |= GRCORE_HOST_TYPE_THREAD_SAFE;
    d.table.iterator_begin = bench_coll_begin;
    d.table.iterator_next = bench_coll_next;
    d.table.call = bench_coll_call;
    d.table.cast = bench_coll_cast;
    d.table.truthy = bench_coll_truthy;
    d.table.to_string = bench_coll_to_string;
    if (gltang_type_registry_create(&registry) != GLTANG_OK || gltang_type_registry_add(registry, &d, &bench_coll) != GLTANG_OK
        || gltang_type_registry_add_attribute(registry, GLTANG_KIND_STRING, "slug", bench_slug, NULL) != GLTANG_OK) {
      setup_failed("the coll type");
    }
  }
  return registry;
}

static void setup_coll(GLTANG_Execution * execution) {
  GLTANG_Library * library = NULL;
  if (gltang_library_create(NULL, &library) != GLTANG_OK
      || gltang_library_add_native(library, "coll", bench_make_coll, NULL) != GLTANG_OK
      || gltang_execution_set_libraries(execution, library) != GLTANG_OK
      || gltang_execution_attach_types(execution, bench_coll_types()) != GLTANG_OK) {
    setup_failed("the coll type's library");
  }
  gltang_library_release(library);
}

static uint64_t coll_case(const char * source, int64_t expected, uint64_t iterations, double * elapsed) {
  have_expected_integer = 1;
  expected_integer = expected;
  uint64_t sink = run_source_with(source, iterations, elapsed, GLTANG_KIND_INTEGER, 0, setup_coll);
  have_expected_integer = 0;
  return sink;
}

static uint64_t custom_iterate_run(uint64_t iterations, double * elapsed) {
  return coll_case("use coll; c = coll(1000); n = 0; for (x : c) { n += x; } n;", 500500, iterations, elapsed);
}

static uint64_t custom_call_run(uint64_t iterations, double * elapsed) {
  return coll_case("use coll; c = coll(1); n = 0; for (i = 0; i < 1000; i += 1) { n += c(i); } n;", 500500, iterations, elapsed);
}

static uint64_t custom_truth_run(uint64_t iterations, double * elapsed) {
  return coll_case("use coll; c = coll(1); n = 0; for (i = 0; i < 1000; i += 1) { if (c) { n += 1; } } n;", 1000, iterations, elapsed);
}

static uint64_t custom_cast_run(uint64_t iterations, double * elapsed) {
  return coll_case("use coll; c = coll(3); n = 0; for (i = 0; i < 1000; i += 1) { n += c as int; } n;", 3000, iterations, elapsed);
}

static uint64_t custom_to_string_run(uint64_t iterations, double * elapsed) {
  return coll_case("use coll; c = coll(3); n = 0; for (i = 0; i < 1000; i += 1) { n += (c as string).length; } n;", 4000, iterations, elapsed);
}

static uint64_t host_string_attr_run(uint64_t iterations, double * elapsed) {
  return coll_case("use coll; s = \"hello\"; n = 0; for (i = 0; i < 1000; i += 1) { n += s.slug; } n;", 7000, iterations, elapsed);
}

static uint64_t builtin_string_attr_with_registry_run(uint64_t iterations, double * elapsed) {
  return coll_case("use coll; s = \"hello\"; n = 0; for (i = 0; i < 1000; i += 1) { n += s.length; } n;", 5000, iterations, elapsed);
}
#endif /* GLTANG_BENCH_NO_TYPE_OPERATIONS */

#ifndef GLTANG_BENCH_NO_GUEST_CALLS
/*
 * The cases of spec-tang-host-extensibility story 9 (a host callback that calls guest code). A
 * resumable native `mapn(n, f)` is the hot loop CAP-9 names: one request, one callee frame and one
 * continuation per element, against the same loop written in Tang and the loop a host writes
 * today, around a native that answers each index. A callable instance whose `call` runs a template
 * is the case "obj(1) runs a template" against a plain template call; the pause-and-resume case is
 * the map paused every 500 units of fuel; the chain case recurses through `mapn` to a depth of 200.
 * A build without the story leaves them out (GLTANG_BENCH_NO_GUEST_CALLS).
 */
static GLTANG_OpStatus bench_mapn_continue(GLTANG_NativeCall * call, void * user, GLTANG_Handle state, GLTANG_Handle result) {
  (void)user;
  GLTANG_Handle f;
  if (gltang_call_arg(call, 1, &f) != GLTANG_OK || gltang_handle_array_push(call, state, result) != GLTANG_OK) {
    return GLTANG_OP_ERROR;
  }
  const size_t done = gltang_handle_array_length(call, state);
  if ((int64_t)done >= gltang_call_integer(call, 0)) {
    gltang_call_return_handle(call, state);
    return GLTANG_OP_OK;
  }
  GLTANG_Handle next;
  if (gltang_handle_make_integer(call, (int64_t)done, &next) != GLTANG_OK) {
    return GLTANG_OP_ERROR;
  }
  return gltang_call_guest(call, f, &next, 1, 0, state) == GLTANG_OK ? GLTANG_OP_PENDING : GLTANG_OP_ERROR;
}

static const GLTANG_Continuation bench_mapn_table[] = {{"continue", bench_mapn_continue}};

static bool bench_mapn(GLTANG_NativeCall * call, void * user) {
  (void)user;
  GLTANG_Handle f, zero, results;
  if (gltang_call_arg(call, 1, &f) != GLTANG_OK || gltang_handle_make_integer(call, 0, &zero) != GLTANG_OK || gltang_handle_make_array(call, 0, &results) != GLTANG_OK) {
    return false;
  }
  return gltang_call_guest(call, f, &zero, 1, 0, results) == GLTANG_OK;
}

static GLTANG_OpStatus bench_view_call(GLTANG_NativeCall * call, void * user, GLTANG_Handle self, const GLTANG_Handle * args, size_t argc) {
  (void)user;
  (void)args;
  (void)argc;
  GLTANG_Handle t;
  const GLTANG_Handle none = {0, 0};
  if (gltang_handle_custom_slot_get(call, self, 0, &t) != GLTANG_OK) {
    return GLTANG_OP_ERROR;
  }
  return gltang_call_guest(call, t, NULL, 0, 0, none) == GLTANG_OK ? GLTANG_OP_PENDING : GLTANG_OP_ERROR;
}

static GLTANG_OpStatus bench_view_continue(GLTANG_NativeCall * call, void * user, GLTANG_Handle state, GLTANG_Handle result) {
  (void)user;
  (void)state;
  gltang_call_return_handle(call, result);
  return GLTANG_OP_OK;
}

static const GLTANG_Continuation bench_view_table[] = {{"continue", bench_view_continue}};
static const GLTANG_Type * bench_view;

static bool bench_make_view(GLTANG_NativeCall * call, void * user) {
  (void)user;
  GLTANG_Handle h, t;
  if (gltang_handle_make_custom(call, bench_view, &h) != GLTANG_OK || gltang_call_arg(call, 0, &t) != GLTANG_OK || gltang_handle_custom_slot_set(call, h, 0, t) != GLTANG_OK) {
    return false;
  }
  gltang_call_return_handle(call, h);
  return true;
}

static GLTANG_TypeRegistry * bench_view_types(void) {
  static GLTANG_TypeRegistry * registry;
  if (!registry) {
    GLTANG_TypeDescriptor d = GLTANG_TYPE_DESCRIPTOR_INIT;
    d.header.name = "view";
    d.header.version = 1;
    d.header.slot_count = 1;
    d.header.flags |= GRCORE_HOST_TYPE_THREAD_SAFE;
    d.table.call = bench_view_call;
    d.table.resumable_ops = 1u << GLTANG_TYPE_OP_CALL;
    d.table.continuations = bench_view_table;
    d.table.continuation_count = 1;
    if (gltang_type_registry_create(&registry) != GLTANG_OK || gltang_type_registry_add(registry, &d, &bench_view) != GLTANG_OK) {
      setup_failed("the view type");
    }
  }
  return registry;
}

static void setup_guest(GLTANG_Execution * execution) {
  GLTANG_Library * library = NULL;
  if (gltang_library_create(NULL, &library) != GLTANG_OK
      || gltang_library_add_native(library, "inc", bench_increment, NULL) != GLTANG_OK
      || gltang_library_add_native(library, "mapn", bench_mapn, NULL) != GLTANG_OK
      || gltang_library_mark_resumable(library, "mapn", bench_mapn_table, 1) != GLTANG_OK
      || gltang_library_add_native(library, "view", bench_make_view, NULL) != GLTANG_OK
      || gltang_library_add_template(library, "t", bench_template(), 100000, GLTANG_SCOPE_EMPTY) != GLTANG_OK
      || gltang_execution_set_libraries(execution, library) != GLTANG_OK
      || gltang_execution_attach_types(execution, bench_view_types()) != GLTANG_OK) {
    setup_failed("the guest-call library");
  }
  gltang_library_release(library);
}

static uint64_t guest_case(const char * source, int64_t expected, uint64_t iterations, double * elapsed, uint64_t poll_every) {
  have_expected_integer = 1;
  expected_integer = expected;
  uint64_t sink = run_source_with(source, iterations, elapsed, GLTANG_KIND_INTEGER, poll_every, setup_guest);
  have_expected_integer = 0;
  return sink;
}

#define GUEST_MAP_SOURCE "use mapn; function sq(x) { return x + 1; } r = mapn(1000, sq); r.size;"

static uint64_t reentry_map_resumable_run(uint64_t iterations, double * elapsed) {
  return guest_case(GUEST_MAP_SOURCE, 1000, iterations, elapsed, 0);
}

static uint64_t reentry_map_tang_loop_run(uint64_t iterations, double * elapsed) {
  return guest_case("function sq(x) { return x + 1; } a = []; for (i = 0; i < 1000; i += 1) { a[i] = sq(i); } a.size;", 1000, iterations, elapsed, 0);
}

static uint64_t reentry_map_host_loop_run(uint64_t iterations, double * elapsed) {
  /* What a host does without the protocol: the host function answers each element, and the Tang loop calls the function. */
  return guest_case("use inc; function sq(x) { return x + 1; } a = []; for (i = 0; i < 1000; i += 1) { a[i] = sq(inc(i)); } a.size;", 1000, iterations, elapsed, 0);
}

static uint64_t reentry_callable_template_run(uint64_t iterations, double * elapsed) {
  return guest_case("use view; use t; v = view(t); n = 0; for (i = 0; i < 200; i += 1) { n += v().length; } n;", 2600, iterations, elapsed, 0);
}

static uint64_t reentry_pause_resume_run(uint64_t iterations, double * elapsed) {
  return guest_case(GUEST_MAP_SOURCE, 1000, iterations, elapsed, 500);
}

static uint64_t reentry_chain_run(uint64_t iterations, double * elapsed) {
  return guest_case("d = 0; function down(i) { global d; use mapn; d += 1; if (d >= 200) { return d; } r = mapn(1, down); return r[0]; } r = down(0); r;", 200, iterations, elapsed, 0);
}
#endif /* GLTANG_BENCH_NO_GUEST_CALLS */

#ifndef GLTANG_BENCH_NO_COLLECTOR_MODEL
/*
 * The cases of the collector model for host types (spec-tang-host-extensibility story 7): making and dropping an
 * instance of a type with a finalizer (against custom-make-1000, the same loop with none), a weak slot set and read,
 * a value-type instance stored into an array (interpreted, and compiled at a threshold of one), twenty collections
 * of a heap holding 1,000 instances with a weak slot set (against the same instances with none), and an ID asked
 * for and looked up. Each native is read out of the library once, before its loop, as custom-make-1000's `money` is:
 * a member read inside the loop would make a native value at every iteration and measure that. A build without the
 * story leaves them out (GLTANG_BENCH_NO_COLLECTOR_MODEL).
 */
static const GLTANG_Type * bench_res;
static const GLTANG_Type * bench_node;
static const GLTANG_Type * bench_point;
static uint64_t bench_finalized;

static void bench_finalize(const GRCORE_HostType * type, void * bytes, size_t byte_count) {
  (void)type;
  (void)bytes;
  (void)byte_count;
  ++bench_finalized;
}

static bool bench_make(GLTANG_NativeCall * call, const GLTANG_Type * type) {
  GLTANG_Handle h;
  int64_t tag = gltang_call_integer(call, 0);
  if (gltang_handle_make_custom(call, type, &h) != GLTANG_OK || gltang_handle_custom_write_bytes(call, h, 0, &tag, sizeof tag) != GLTANG_OK) {
    return false;
  }
  gltang_call_return_handle(call, h);
  return true;
}

static bool bench_make_res(GLTANG_NativeCall * call, void * user) {
  (void)user;
  return bench_make(call, bench_res);
}

static bool bench_make_node(GLTANG_NativeCall * call, void * user) {
  (void)user;
  return bench_make(call, bench_node);
}

static bool bench_make_point(GLTANG_NativeCall * call, void * user) {
  (void)user;
  return bench_make(call, bench_point);
}

static bool bench_tag(GLTANG_NativeCall * call, void * user) {
  (void)user;
  GLTANG_Handle h;
  if (gltang_call_arg(call, 0, &h) != GLTANG_OK) {
    return false;
  }
  gltang_call_return_integer(call, bench_amount(call, h));
  return true;
}

/* wset(n, x): x into n's weak slot 0. wget(n): what it holds. */
static bool bench_wset(GLTANG_NativeCall * call, void * user) {
  (void)user;
  GLTANG_Handle n, x;
  if (gltang_call_arg(call, 0, &n) != GLTANG_OK || gltang_call_arg(call, 1, &x) != GLTANG_OK || gltang_handle_custom_slot_set(call, n, 0, x) != GLTANG_OK) {
    return false;
  }
  gltang_call_return_null(call);
  return true;
}

static bool bench_wget(GLTANG_NativeCall * call, void * user) {
  (void)user;
  GLTANG_Handle n, out;
  if (gltang_call_arg(call, 0, &n) != GLTANG_OK || gltang_handle_custom_slot_get(call, n, 0, &out) != GLTANG_OK) {
    return false;
  }
  gltang_call_return_handle(call, out);
  return true;
}

/*
 * nodes(k, weak): an array of k nodes, each with its weak slot 0 set to one shared target when `weak` is true, and the
 * target last, so that it stays reachable and every cell stays live through the collections.
 */
static bool bench_nodes(GLTANG_NativeCall * call, void * user) {
  (void)user;
  GLTANG_Handle array, target;
  const int64_t k = gltang_call_integer(call, 0);
  GLTANG_Handle weak;
  if (gltang_call_arg(call, 1, &weak) != GLTANG_OK || gltang_handle_make_array(call, 0, &array) != GLTANG_OK || gltang_handle_make_custom(call, bench_node, &target) != GLTANG_OK) {
    return false;
  }
  for (int64_t i = 0; i < k; ++i) {
    GLTANG_Handle n;
    if (gltang_handle_push_frame(call) != GLTANG_OK || gltang_handle_make_custom(call, bench_node, &n) != GLTANG_OK) {
      return false;
    }
    if (gltang_handle_bool(call, weak) && gltang_handle_custom_slot_set(call, n, 0, target) != GLTANG_OK) {
      return false;
    }
    if (gltang_handle_array_push(call, array, n) != GLTANG_OK || gltang_handle_pop_frame(call) != GLTANG_OK) {
      return false;
    }
  }
  if (gltang_handle_array_push(call, array, target) != GLTANG_OK) {
    return false;
  }
  gltang_call_return_handle(call, array);
  return true;
}

static bool bench_collect(GLTANG_NativeCall * call, void * user) {
  (void)user;
  if (grheap_collect(grheap_heap_get(setup_context)) != GRHEAP_OK) {
    return false;
  }
  gltang_call_return_null(call);
  return true;
}

/* idround(x): x's ID, and the instance it names again; true when that is x. */
static bool bench_idround(GLTANG_NativeCall * call, void * user) {
  (void)user;
  GLTANG_Handle x, back;
  uint64_t id = 0;
  if (gltang_call_arg(call, 0, &x) != GLTANG_OK || gltang_handle_custom_id(call, x, &id) != GLTANG_OK || gltang_handle_custom_from_id(call, id, &back) != GLTANG_OK) {
    return false;
  }
  gltang_call_return_bool(call, gltang_vm_test_handle_object(call, back) == gltang_vm_test_handle_object(call, x));
  return true;
}

static GLTANG_TypeRegistry * bench_collector_types(void) {
  static GLTANG_TypeRegistry * registry;
  static const uint32_t weak[] = {0};
  if (!registry) {
    GLTANG_TypeDescriptor r = GLTANG_TYPE_DESCRIPTOR_INIT;
    r.header.name = "res";
    r.header.byte_count = sizeof(int64_t);
    r.header.flags |= GRCORE_HOST_TYPE_THREAD_SAFE;
    r.header.finalizer = bench_finalize;
    GLTANG_TypeDescriptor n = GLTANG_TYPE_DESCRIPTOR_INIT;
    n.header.name = "node";
    n.header.slot_count = 1;
    n.header.byte_count = sizeof(int64_t);
    n.header.flags |= GRCORE_HOST_TYPE_THREAD_SAFE;
    n.header.weak_slots = weak;
    n.header.weak_slot_count = 1;
    GLTANG_TypeDescriptor v = GLTANG_TYPE_DESCRIPTOR_INIT;
    v.header.name = "point";
    v.header.slot_count = 1;
    v.header.byte_count = sizeof(int64_t);
    v.header.flags |= GRCORE_HOST_TYPE_THREAD_SAFE;
    v.header.flags |= GRCORE_HOST_TYPE_VALUE;
    if (gltang_type_registry_create(&registry) != GLTANG_OK || gltang_type_registry_add(registry, &r, &bench_res) != GLTANG_OK
        || gltang_type_registry_add(registry, &n, &bench_node) != GLTANG_OK || gltang_type_registry_add(registry, &v, &bench_point) != GLTANG_OK) {
      setup_failed("the collector model's types");
    }
  }
  return registry;
}

static void setup_collector(GLTANG_Execution * execution) {
  GLTANG_Library * library = NULL;
  if (gltang_library_create("c", &library) != GLTANG_OK
      || gltang_library_add_native(library, "res", bench_make_res, NULL) != GLTANG_OK
      || gltang_library_add_native(library, "node", bench_make_node, NULL) != GLTANG_OK
      || gltang_library_add_native(library, "point", bench_make_point, NULL) != GLTANG_OK
      || gltang_library_add_native(library, "tag", bench_tag, NULL) != GLTANG_OK
      || gltang_library_add_native(library, "wset", bench_wset, NULL) != GLTANG_OK
      || gltang_library_add_native(library, "wget", bench_wget, NULL) != GLTANG_OK
      || gltang_library_add_native(library, "nodes", bench_nodes, NULL) != GLTANG_OK
      || gltang_library_add_native(library, "collect", bench_collect, NULL) != GLTANG_OK
      || gltang_library_add_native(library, "idround", bench_idround, NULL) != GLTANG_OK) {
    setup_failed("the collector model's library");
  }
  GLTANG_Library * root = NULL;
  if (gltang_library_create(NULL, &root) != GLTANG_OK || gltang_library_add_library(root, library) != GLTANG_OK
      || gltang_execution_set_libraries(execution, root) != GLTANG_OK || gltang_execution_attach_types(execution, bench_collector_types()) != GLTANG_OK) {
    setup_failed("the collector model's library");
  }
  gltang_library_release(library);
  gltang_library_release(root);
}

static uint64_t collector_case(const char * source, int64_t expected, Setup setup, uint64_t iterations, double * elapsed) {
  have_expected_integer = 1;
  expected_integer = expected;
  uint64_t sink = run_source_with(source, iterations, elapsed, GLTANG_KIND_INTEGER, 0, setup);
  have_expected_integer = 0;
  return sink;
}

static uint64_t collector_make_final_run(uint64_t iterations, double * elapsed) {
  const uint64_t before = bench_finalized;
  uint64_t sink = collector_case("use c; res = c.res; m = null; for (i = 0; i < 1000; i += 1) { m = res(i); } c.tag(m);", 999, setup_collector, iterations, elapsed);
  /* Every instance is finalized by the time its engine is closed: a finalizer that did not run would not be measured. */
  if (bench_finalized - before != iterations * 1000u) {
    setup_failed("a finalizer that did not run once per instance");
  }
  return sink;
}

static uint64_t collector_weak_run(uint64_t iterations, double * elapsed) {
  return collector_case("use c; wset = c.wset; wget = c.wget; n = c.node(0); x = c.node(1); k = 0; for (i = 0; i < 1000; i += 1) { wset(n, x); if (wget(n) != null) { k += 1; } } k;", 1000, setup_collector, iterations, elapsed);
}

/* A literal, so that the store is ADOPT and the literal's fill, which compiled code does itself (compiled code has no
 * indexed store, so a loop of `a[0] = m` would be the interpreter's in both rows). */
#define VALUE_STORE_SOURCE "use c; function f(m) { k = 0; for (i = 0; i < 1000; i += 1) { a = [m]; k += 1; } return k; } f(c.point(1));"

static uint64_t collector_value_store_run(uint64_t iterations, double * elapsed) {
  return collector_case(VALUE_STORE_SOURCE, 1000, setup_collector, iterations, elapsed);
}

#ifdef GLTANG_WITH_JIT
static void setup_collector_jit_on(GLTANG_Execution * execution) {
  setup_collector(execution);
  if (gltang_execution_set_jit_threshold(execution, 1) != GLTANG_OK) {
    setup_failed("the JIT threshold");
  }
}

static uint64_t collector_value_store_compiled_run(uint64_t iterations, double * elapsed) {
  uint64_t sink = collector_case(VALUE_STORE_SOURCE, 1000, setup_collector_jit_on, iterations, elapsed);
  /* The row is the compiled store only if compiled code ran, as every compiled row of this harness requires. */
  if (last_jit_stats.functions_compiled == 0 || last_jit_stats.entries == 0) {
    setup_failed("a compiled row that never entered compiled code");
  }
  return sink;
}
#endif

static uint64_t collector_collect_weak_run(uint64_t iterations, double * elapsed) {
  return collector_case("use c; collect = c.collect; keep = c.nodes(1000, true); for (j = 0; j < 20; j += 1) { collect(); } keep.size;", 1001, setup_collector, iterations, elapsed);
}

static uint64_t collector_collect_plain_run(uint64_t iterations, double * elapsed) {
  return collector_case("use c; collect = c.collect; keep = c.nodes(1000, false); for (j = 0; j < 20; j += 1) { collect(); } keep.size;", 1001, setup_collector, iterations, elapsed);
}

static uint64_t collector_id_run(uint64_t iterations, double * elapsed) {
  return collector_case("use c; idround = c.idround; x = c.node(0); k = 0; for (i = 0; i < 1000; i += 1) { if (idround(x)) { k += 1; } } k;", 1000, setup_collector, iterations, elapsed);
}
#endif /* GLTANG_BENCH_NO_COLLECTOR_MODEL */

static uint64_t swallowed_errors_run(uint64_t iterations, double * elapsed) {
  /* 2,000 swallowed errors against the default cap of 1,024: the list is full
   * for the last 976, which are counted and not kept. */
  return run_source_with("for (i = 0; i < 2000; i += 1) { print(1 / 0); } 0;", iterations, elapsed, GLTANG_KIND_INTEGER, 0, NULL);
}

static uint64_t random_global_run(uint64_t iterations, double * elapsed) {
  return run_source_with("use random; s = 0; for (i = 0; i < 1000; i += 1) { s += random.global.next_int % 7; } s;", iterations, elapsed, GLTANG_KIND_INTEGER, 0, NULL);
}

/* Four statements to a loop iteration, so that the statement boundary is a
 * visible share of the work: the same program with statement polls off (the
 * boundary is a load and a branch) and on with nothing pending (each is a
 * poll's fast path). */
#define STATEMENTS_SOURCE "s = 0; t = 0; for (i = 0; i < 1000; i += 1) { s += i; t = s; u = t; w = u; } s;"

static uint64_t statements_off_run(uint64_t iterations, double * elapsed) {
  return run_source_with(STATEMENTS_SOURCE, iterations, elapsed, GLTANG_KIND_INTEGER, 0, NULL);
}

static uint64_t statements_on_run(uint64_t iterations, double * elapsed) {
  return run_source_with(STATEMENTS_SOURCE, iterations, elapsed, GLTANG_KIND_INTEGER, 0, setup_statement_polls);
}

#ifdef GLTANG_WITH_JIT
/* The baseline JIT (story 15). Each run is one compile of a hot loop's source
 * in a context of its own, so the clock covers the run, which for the
 * compiled cases includes the compile and the entry (both are small beside ten
 * million iterations). --smoke shrinks the loop so that `make test` stays quick. */
static int smoke_mode;

static uint64_t loop_count(void) {
  return smoke_mode ? 100000u : 10000000u;
}

static void setup_jit_off(GLTANG_Execution * execution) {
  if (gltang_execution_set_jit_threshold(execution, 0) != GLTANG_OK) {
    setup_failed("the JIT threshold");
  }
}

static void setup_jit_on(GLTANG_Execution * execution) {
  if (gltang_execution_set_jit_threshold(execution, 1) != GLTANG_OK) {
    setup_failed("the JIT threshold");
  }
}

/* `body` is the loop's statements; the loop counts i up to n. A body of four
 * statements steps four times as far each iteration, so the same number of
 * statements run in a quarter of the polls. */
static uint64_t jit_loop(const char * body, uint64_t step, Setup setup, uint64_t iterations, double * elapsed) {
  char source[512];
  snprintf(source, sizeof(source), "function f(n) { i = 0; while (i < n) { %s } return i; } f(%llu);", body, (unsigned long long)(loop_count() / step * step));
  return run_source_with(source, iterations, elapsed, GLTANG_KIND_INTEGER, 0, setup);
}

static uint64_t jit_loop_interpreted_run(uint64_t iterations, double * elapsed) {
  return jit_loop("i = i + 1;", 1, setup_jit_off, iterations, elapsed);
}

static uint64_t jit_loop_compiled_run(uint64_t iterations, double * elapsed) {
  return jit_loop("i = i + 1;", 1, setup_jit_on, iterations, elapsed);
}

static uint64_t jit_loop4_interpreted_run(uint64_t iterations, double * elapsed) {
  return jit_loop("i = i + 1; i = i + 1; i = i + 1; i = i + 1;", 4, setup_jit_off, iterations, elapsed);
}

static uint64_t jit_loop4_compiled_run(uint64_t iterations, double * elapsed) {
  return jit_loop("i = i + 1; i = i + 1; i = i + 1; i = i + 1;", 4, setup_jit_on, iterations, elapsed);
}

/* The cost of sampling: the same interpreted loop with no profiler and with the
 * profiler attached and its timer at one millisecond, which is how a host would
 * run it. The timer thread only posts a request; a sample is taken at the next
 * poll. At 1 kHz the difference is a few samples' worth of frame walks per
 * second of run, and the figure says how large that is beside the loop. */
static void setup_profiled(GLTANG_Execution * execution) {
  (void)execution;
  GRCORE_Profiler * profiler;
  if (gltang_execution_set_jit_threshold(execution, 0) != GLTANG_OK
      || grcore_profiler_attach(setup_context, 0, &profiler) != GRCORE_OK
      || grcore_profiler_timer_start(profiler, 1000) != GRCORE_OK) {
    setup_failed("the profiler");
  }
}

static uint64_t profile_loop_off_run(uint64_t iterations, double * elapsed) {
  return jit_loop("i = i + 1;", 1, setup_jit_off, iterations, elapsed);
}

static uint64_t profile_loop_1ms_run(uint64_t iterations, double * elapsed) {
  return jit_loop("i = i + 1;", 1, setup_profiled, iterations, elapsed);
}

/* A typical small function, run once: nothing hot, so the difference between
 * the compiled case and the interpreted one is the time to compile it and to
 * enter the code (and nothing the function does). */
#define SMALL_FUNCTION_SOURCE \
  "function f(a, b) { c = a * 2 + b; if (c > 10) { c = c - 10; } else { c = c + 10; } i = 0; while (i < 3) { c = c + i; i = i + 1; } return c - a; } f(7, 3);"

static uint64_t small_function_interpreted_run(uint64_t iterations, double * elapsed) {
  return run_source_with(SMALL_FUNCTION_SOURCE, iterations, elapsed, GLTANG_KIND_INTEGER, 0, setup_jit_off);
}

static uint64_t small_function_compiled_run(uint64_t iterations, double * elapsed) {
  return run_source_with(SMALL_FUNCTION_SOURCE, iterations, elapsed, GLTANG_KIND_INTEGER, 0, setup_jit_on);
}

/* The call-heavy case: fib with the JIT at its default threshold is the
 * compiled side; this is the same program interpreted, and with no call site
 * compiled (milestone 1's behaviour, where a compiled function left its code at
 * every CALL and the JIT could only cost). The result is checked, and the
 * counters of the last run are printed with the figure. */
#define FIB_SOURCE "function fib(n) { if (n < 2) { return n; } return fib(n - 1) + fib(n - 2); } fib(%d);"


/* The control: the JIT at its default threshold with no call site compiled, so
 * every CALL is an exit as in milestone 1. */
static void setup_calls_off(GLTANG_Execution * execution) {
  gltang_vm_set_jit_test_switches_unchecked(execution, true, false, false);
}

static uint64_t fib_source_run(int n, int64_t value, Setup setup, uint64_t iterations, double * elapsed) {
  char source[256];
  snprintf(source, sizeof(source), FIB_SOURCE, n);
  have_expected_integer = 1;
  expected_integer = value;
  uint64_t sink = run_source_with(source, iterations, elapsed, GLTANG_KIND_INTEGER, 0, setup);
  have_expected_integer = 0;
  return sink;
}

static uint64_t fib15_interpreted_run(uint64_t iterations, double * elapsed) {
  return fib_source_run(15, 610, setup_jit_off, iterations, elapsed);
}

static uint64_t fib15_default_run(uint64_t iterations, double * elapsed) {
  return fib_source_run(15, 610, NULL, iterations, elapsed);
}

static uint64_t fib15_calls_off_run(uint64_t iterations, double * elapsed) {
  return fib_source_run(15, 610, setup_calls_off, iterations, elapsed);
}

static uint64_t fib22_interpreted_run(uint64_t iterations, double * elapsed) {
  return fib_source_run(22, 17711, setup_jit_off, iterations, elapsed);
}

static uint64_t fib22_default_run(uint64_t iterations, double * elapsed) {
  return fib_source_run(22, 17711, NULL, iterations, elapsed);
}

static uint64_t fib22_calls_off_run(uint64_t iterations, double * elapsed) {
  return fib_source_run(22, 17711, setup_calls_off, iterations, elapsed);
}

/* Library calls from compiled code (spec-runtime-calls story 9, CAP-7): the loop
 * of `native_call_run` in a function, a tenth of the loop count of the other JIT
 * cases (a call costs more than an add). Interpreted, compiled (the call of the
 * native and the load of `use` are compiled and make no exit), and compiled with
 * natives switched off (the behaviour before the story: the call is an exit at
 * every iteration). The result is checked. */

static void setup_native_interpreted(GLTANG_Execution * execution) {
  setup_native(execution);
  setup_jit_off(execution);
}

static void setup_native_compiled(GLTANG_Execution * execution) {
  setup_native(execution);
  setup_jit_on(execution);
}

static void setup_native_natives_off(GLTANG_Execution * execution) {
  setup_native(execution);
  setup_jit_on(execution);
  gltang_vm_set_native_switches_unchecked(execution, true, false);
}

static uint64_t jit_native_run(Setup setup, uint64_t iterations, double * elapsed) {
  uint64_t n = loop_count() / 10u;
  char source[256];
  snprintf(source, sizeof(source), "function f(n) { use inc; s = 0; i = 0; while (i < n) { s = inc(s); i = i + 1; } return s; } f(%llu);", (unsigned long long)n);
  have_expected_integer = 1;
  expected_integer = (int64_t)n;
  uint64_t sink = run_source_with(source, iterations, elapsed, GLTANG_KIND_INTEGER, 0, setup);
  have_expected_integer = 0;
  return sink;
}

static uint64_t jit_native_interpreted_run(uint64_t iterations, double * elapsed) {
  return jit_native_run(setup_native_interpreted, iterations, elapsed);
}

static uint64_t jit_native_compiled_run(uint64_t iterations, double * elapsed) {
  return jit_native_run(setup_native_compiled, iterations, elapsed);
}

static uint64_t jit_native_off_run(uint64_t iterations, double * elapsed) {
  return jit_native_run(setup_native_natives_off, iterations, elapsed);
}

/* Steady state (spec-runtime-calls story 10 follow-up). Every case above builds a fresh
 * engine for each timed run, so each run pays the interpreter's warm-up and, for the compiled
 * cases, the tier-up compile, and throws the compiled code away. A host that compiles a
 * template or a function once and calls it many times does not. These cases use ONE
 * execution per timed run: a script calls the function once (the first call, which
 * includes the tier-up), many more times (the warm-up), and then a counted number of
 * times, and a host native, `tick`, stamps the clock between the phases. The clock
 * therefore covers the calls only (and two native calls, about 60 ns each, of the
 * 4,000,000 ns and up that a phase takes). The public API has no way to call a guest
 * function from the host, so the script loop is the way; each call enters the function
 * from the interpreter's top level, as a host's call of it would. The first-call cases
 * report the first call, in a script that stops after it; the warm-call cases report the
 * cost of one call in the timed phase. The tier-up and compile are the difference between the two. */
#define STEADY_TICKS 16
static double steady_ticks[STEADY_TICKS];
static int steady_tick_count;

static bool bench_tick(GLTANG_NativeCall * call, void * user) {
  (void)user;
  if (steady_tick_count < STEADY_TICKS) {
    steady_ticks[steady_tick_count++] = now_ns();
  }
  gltang_call_return_integer(call, 0);
  return true;
}

/* The template `t` of a steady-state case that names one (with_template), when it is not bench_template();
 * and whether the execution also carries the `data` library of the per-row case. */
static GLTANG_Program * steady_tpl;
static int steady_with_rows;
static uint64_t steady_next_row;
/* When set, steady_run_x renders the output after each run, requires it to be this many bytes, and
 * stamps the last tick after the render (replacing the script's own last stamp). */
static int64_t steady_render_length = -1;

/* `data.row()`: the next row of a listing, as a host hands a template its data: a map
 * `{name: "<item k>" (tagged HTML), row: [k, "r<k>"]}` made through the handle API, k counting up
 * from 0 over the run (every call is a new row). */
static bool bench_row(GLTANG_NativeCall * call, void * user) {
  (void)user;
  const uint64_t k = steady_next_row++;
  char name[40];
  char cell[32];
  const int name_length = snprintf(name, sizeof name, "<item %llu>", (unsigned long long)k);
  const int cell_length = snprintf(cell, sizeof cell, "r%llu", (unsigned long long)k);
  GLTANG_Handle map, text, row, number, second;
  if (gltang_handle_make_map(call, 2, &map) != GLTANG_OK
      || gltang_handle_make_string(call, name, (size_t)name_length, GLTANG_UNICODE_STRING_TYPE_HTML, &text) != GLTANG_OK
      || gltang_handle_map_set(call, map, "name", 4, GLTANG_UNICODE_STRING_TYPE_TRUSTED, text) != GLTANG_OK
      || gltang_handle_make_array(call, 2, &row) != GLTANG_OK
      || gltang_handle_make_integer(call, (int64_t)k, &number) != GLTANG_OK
      || gltang_handle_array_push(call, row, number) != GLTANG_OK
      || gltang_handle_make_string(call, cell, (size_t)cell_length, GLTANG_UNICODE_STRING_TYPE_TRUSTED, &second) != GLTANG_OK
      || gltang_handle_array_push(call, row, second) != GLTANG_OK
      || gltang_handle_map_set(call, map, "row", 3, GLTANG_UNICODE_STRING_TYPE_TRUSTED, row) != GLTANG_OK) {
    return false;
  }
  gltang_call_return_handle(call, map);
  return true;
}

static void setup_tick(GLTANG_Execution * execution, int with_template) {
  GLTANG_Library * library = NULL;
  GLTANG_Library * data = NULL;
  steady_next_row = 0;
  if (gltang_library_create(NULL, &library) != GLTANG_OK
      || gltang_library_add_native(library, "tick", bench_tick, NULL) != GLTANG_OK
      || (with_template && gltang_library_add_template(library, "t", steady_tpl ? steady_tpl : bench_template(), 100000, GLTANG_SCOPE_EMPTY) != GLTANG_OK)
      || (steady_with_rows && (gltang_library_create("data", &data) != GLTANG_OK
                               || gltang_library_add_native(data, "row", bench_row, NULL) != GLTANG_OK
                               || gltang_library_add_library(library, data) != GLTANG_OK))
      || gltang_execution_set_libraries(execution, library) != GLTANG_OK) {
    setup_failed("a tick library");
  }
  if (data) {
    gltang_library_release(data);
  }
  gltang_library_release(library);
}

/* The general form: @p stamps ticks are expected, and the figure of a run is the
 * interval @p which (ticks[which + 1] less ticks[which]) divided by @p divisor. The
 * result is checked against the expectation globals. @p jit_mode: 0 the JIT off,
 * 1 its default threshold, 2 a threshold of one (the function is compiled at its
 * first entry). */
static uint64_t steady_run_x(const char * source, GLTANG_ValueKind kind, int with_template, int jit_mode, int stamps, int which, double divisor, uint64_t iterations, double * elapsed) {
  GLTANG_Program * program = compile_source(source, GLTANG_PARSE_SCRIPT);
  uint64_t sink = 0;
  double total = 0.0;
  for (uint64_t i = 0; i < iterations; i++) {
    Engine e;
    engine_open(&e, program, GRCORE_UNLIMITED);
    setup_tick(e.execution, with_template);
    if (jit_mode == 0) {
      setup_jit_off(e.execution);
    }
    else if (jit_mode == 2) {
      setup_jit_on(e.execution);
    }
    steady_tick_count = 0;
    GRCORE_Outcome outcome;
    GRCORE_Result r = grcore_run(e.context, gltang_execution_entry, e.execution, &outcome);
    if (r != GRCORE_OK || steady_tick_count != stamps || !result_ok(e.execution, kind)) {
      setup_failed("a steady-state case that did not compute its answer");
    }
    if (steady_render_length >= 0) {
      char * text = NULL;
      size_t length = 0;
      if (gltang_execution_output_render(e.execution, &text, &length) != GLTANG_OK || (int64_t)length != steady_render_length) {
        setup_failed("a steady-state case whose rendered output is not the one it prints");
      }
      steady_ticks[stamps - 1] = now_ns();
      gltang_buffer_free(text);
    }
    total += (steady_ticks[which + 1] - steady_ticks[which]) / divisor;
    (void)gltang_execution_jit_stats(e.execution, &last_jit_stats);
    check_jit_expectation(&last_jit_stats);
    {
      GRHEAP_Stats heap_stats;
      memset(&heap_stats, 0, sizeof heap_stats);
      if (grheap_stats(e.heap, &heap_stats) == GRHEAP_OK) {
        last_heap_collections = heap_stats.collections;
        last_heap_allocations = heap_stats.allocations;
      }
    }
    last_pauses = 0;
    if (kind == GLTANG_KIND_INTEGER) {
      sink += (uint64_t)gltang_execution_result_integer(e.execution);
    }
    else if (kind == GLTANG_KIND_FLOAT) {
      sink += bits_of(gltang_execution_result_float(e.execution));
    }
    engine_close(&e);
  }
  *elapsed = total;
  gltang_program_release(program);
  return sink;
}

/* which: 0 the first call, 1 one call of the timed phase. */
static uint64_t steady_run(const char * source, int64_t expected, int with_template, int jit_on, int which, uint64_t timed, uint64_t iterations, double * elapsed) {
  have_expected_integer = 1;
  expected_integer = expected;
  uint64_t sink = steady_run_x(source, GLTANG_KIND_INTEGER, with_template, jit_on ? 1 : 0, 4, which == 0 ? 0 : 2, which == 0 ? 1.0 : (double)timed, iterations, elapsed);
  have_expected_integer = 0;
  return sink;
}

static uint64_t steady_fib(int n, int64_t value, int jit_on, int which, uint64_t warm, uint64_t timed, uint64_t iterations, double * elapsed) {
  char source[640];
  snprintf(source, sizeof(source),
      "function fib(n) { if (n < 2) { return n; } return fib(n - 1) + fib(n - 2); } use tick; tick(); a = fib(%d); tick(); w = 0; "
      "while (w < %llu) { fib(%d); w = w + 1; } tick(); s = 0; i = 0; while (i < %llu) { s = s + fib(%d); i = i + 1; } tick(); s;",
      n, (unsigned long long)warm, n, (unsigned long long)timed, n);
  return steady_run(source, value * (int64_t)timed, 0, jit_on, which, timed, iterations, elapsed);
}

static uint64_t steady_fib15_interpreted_first(uint64_t it, double * el) { return steady_fib(15, 610, 0, 0, 0, 0, it, el); }
static uint64_t steady_fib15_compiled_first(uint64_t it, double * el) { return steady_fib(15, 610, 1, 0, 0, 0, it, el); }
static uint64_t steady_fib15_interpreted_warm(uint64_t it, double * el) { return steady_fib(15, 610, 0, 1, 20, 200, it, el); }
static uint64_t steady_fib15_compiled_warm(uint64_t it, double * el) { return steady_fib(15, 610, 1, 1, 20, 200, it, el); }
static uint64_t steady_fib22_interpreted_first(uint64_t it, double * el) { return steady_fib(22, 17711, 0, 0, 0, 0, it, el); }
static uint64_t steady_fib22_compiled_first(uint64_t it, double * el) { return steady_fib(22, 17711, 1, 0, 0, 0, it, el); }
static uint64_t steady_fib22_interpreted_warm(uint64_t it, double * el) { return steady_fib(22, 17711, 0, 1, 2, 20, it, el); }
static uint64_t steady_fib22_compiled_warm(uint64_t it, double * el) { return steady_fib(22, 17711, 1, 1, 2, 20, it, el); }

/* The script of every template row: one call, `warm` calls, `timed` calls, with a tick between the phases. */
static void steady_template_script(char * source, size_t size, uint64_t warm, uint64_t timed) {
  snprintf(source, size,
      "use t; use tick; tick(); n = t().length; tick(); i = 0; while (i < %llu) { n += t().length; i += 1; } tick(); "
      "i = 0; while (i < %llu) { n += t().length; i += 1; } tick(); n;",
      (unsigned long long)warm, (unsigned long long)timed);
}

/* A template called repeatedly in one execution. The template's function 0 is counted at
 * its entry poll, once for each call, so the default threshold (200) is crossed by the
 * warm-up and its compiled code, if it can be compiled, stays in the execution's table
 * for the calls after. The template's output is 13 bytes. The row asserts the template
 * policy (want_template): a compiled call that left compiled code, or a template function
 * discarded, fails --smoke. */
static uint64_t steady_template(int jit_on, int which, uint64_t warm, uint64_t timed, uint64_t iterations, double * elapsed) {
  char source[512];
  steady_template_script(source, sizeof(source), warm, timed);
  /* steady_run runs at the default threshold (jit_mode 1). */
  want_template(jit_on ? 1 : 0, 1u + warm + timed);
  uint64_t sink = steady_run(source, (int64_t)(13u * (1u + warm + timed)), 1, jit_on, which, timed, iterations, elapsed);
  want_none();
  return sink;
}

static uint64_t steady_template_interpreted_first(uint64_t it, double * el) { return steady_template(0, 0, 0, 0, it, el); }
static uint64_t steady_template_compiled_first(uint64_t it, double * el) { return steady_template(1, 0, 0, 0, it, el); }
static uint64_t steady_template_interpreted_warm(uint64_t it, double * el) { return steady_template(0, 1, 400, 2000, it, el); }
static uint64_t steady_template_compiled_warm(uint64_t it, double * el) { return steady_template(1, 1, 400, 2000, it, el); }

/* A real template, run as a template is in a page: called once per row of a listing, with the row from
 * the host (`data.row()`), text, `<%= item.name %>` (a map's attribute: untrusted text, tagged HTML, whose
 * `<` and `>` are escaped when the page is rendered), `<%= row[0] %>` (an array's element), and the
 * concatenation of a top-level variable and a string. What is measured is the cost of one row of a page
 * rendered for a browser: the template call, the script printing its value, and the row's share of
 * rendering the page (gltang_execution_output_render, which escapes the name), interpreted against
 * compiled. The first and warm-up calls only add up their lengths; the timed calls print, and the host
 * renders the output after the run and stamps the end of the timed phase itself, so the render is inside
 * the clock and covers the timed rows only. The compiled side runs at a threshold of one, so every call
 * is compiled; the figure is one row of the timed phase. */
static const char steady_row_template[] =
    "<% use data; item = data.row(); row = item.row; label = \"row \"; %>"
    "<li><%= item.name %>|<%= row[0] %>|<%= label + row[1] %></li>";

/* The length of row k's output, d the digits of k: "<li>" (4), "<item k>" (7 + d), "|" (1), k (d), "|" (1),
 * "row " (4), "r" k (1 + d), "</li>" (5). That is the value's length (a string's length counts its
 * characters); rendered, the name is "&lt;item k&gt;", 6 more. */
static int64_t steady_row_length(uint64_t k, int rendered) {
  char digits[32];
  const int d = snprintf(digits, sizeof digits, "%llu", (unsigned long long)k);
  return 4 + (7 + d) + 1 + d + 1 + 4 + (1 + d) + 5 + (rendered ? 6 : 0);
}


static uint64_t steady_template_rows(int jit_on, uint64_t iterations, double * elapsed) {
  const uint64_t warm = 400u;
  const uint64_t timed = 2000u;
  const uint64_t calls = 1u + warm + timed;
  const int jit_mode = jit_on ? 2 : 0;
  int64_t expected = 0;
  int64_t rendered = 0;
  for (uint64_t k = 0; k < calls; k++) {
    if (k <= warm) {
      expected += steady_row_length(k, 0);
    }
    else {
      rendered += steady_row_length(k, 1);
    }
  }
  char source[512];
  snprintf(source, sizeof(source),
      "use t; use tick; tick(); n = t().length; tick(); i = 0; while (i < %llu) { n += t().length; i += 1; } tick(); "
      "i = 0; while (i < %llu) { print(t()); i += 1; } tick(); n;",
      (unsigned long long)warm, (unsigned long long)timed);
  steady_tpl = compile_source(steady_row_template, GLTANG_PARSE_TEMPLATE);
  steady_with_rows = 1;
  steady_render_length = rendered;
  want_template(jit_mode, calls);
  have_expected_integer = 1;
  expected_integer = expected;
  uint64_t sink = steady_run_x(source, GLTANG_KIND_INTEGER, 1, jit_mode, 4, 2, (double)timed, iterations, elapsed);
  have_expected_integer = 0;
  want_none();
  steady_render_length = -1;
  steady_with_rows = 0;
  gltang_program_release(steady_tpl);
  steady_tpl = NULL;
  return sink;
}

static uint64_t steady_template_rows_interpreted(uint64_t it, double * el) { return steady_template_rows(0, it, el); }
static uint64_t steady_template_rows_compiled(uint64_t it, double * el) { return steady_template_rows(1, it, el); }

/* The rows of the raw-float output work: a compiled template that prints, in a loop, a float it computed
 * (`i * 0.5`, held raw in compiled code), and two that concatenate a label and such a float, the label a
 * string constant or a top-level variable. Until spec-template-compiled story 4g they were the "before": the
 * print and the constant's concatenation were a designed box exit at every call, and the variable's a counted
 * exit that discarded the template at the eighth call. Story 4g gives each the double (the interpreter's print,
 * concatenation and text of a float), so each stays compiled for the whole call (the template policy,
 * want_template), and is judged by its figures against story 4e's. The loop kept the compile from declining the
 * template while every path ended at a box exit (a loop-free function whose every path does is never compiled).
 * Output: 0. 0.5 1. 1.5, each followed by ';', with "v=" before each in the two concatenations (a float's text:
 * fixed notation, trailing zeros removed, the point kept). */
typedef struct {
  const char * source;
  int64_t length;
} FloatTemplate;

static const FloatTemplate float_templates[] = {
  {"<% i = 0; while (i < 4) { %><%= i * 0.5 %>;<% i += 1; } %>", 14},
  {"<% i = 0; while (i < 4) { %><%= \"v=\" + i * 0.5 %>;<% i += 1; } %>", 22},
  {"<% label = \"v=\"; i = 0; while (i < 4) { %><%= label + i * 0.5 %>;<% i += 1; } %>", 22},
};

static uint64_t steady_template_float(int idx, int jit_on, uint64_t iterations, double * elapsed) {
  const FloatTemplate * f = &float_templates[idx];
  const uint64_t warm = 400u;
  const uint64_t timed = 2000u;
  const uint64_t calls = 1u + warm + timed;
  char source[512];
  steady_template_script(source, sizeof(source), warm, timed);
  const int jit_mode = jit_on ? 2 : 0;
  steady_tpl = compile_source(f->source, GLTANG_PARSE_TEMPLATE);
  want_template(jit_mode, calls);
  have_expected_integer = 1;
  expected_integer = f->length * (int64_t)calls;
  uint64_t sink = steady_run_x(source, GLTANG_KIND_INTEGER, 1, jit_mode, 4, 2, (double)timed, iterations, elapsed);
  have_expected_integer = 0;
  want_none();
  gltang_program_release(steady_tpl);
  steady_tpl = NULL;
  return sink;
}

static uint64_t steady_tfloat_print_i(uint64_t it, double * el) { return steady_template_float(0, 0, it, el); }
static uint64_t steady_tfloat_print_c(uint64_t it, double * el) { return steady_template_float(0, 1, it, el); }
static uint64_t steady_tfloat_const_i(uint64_t it, double * el) { return steady_template_float(1, 0, it, el); }
static uint64_t steady_tfloat_const_c(uint64_t it, double * el) { return steady_template_float(1, 1, it, el); }
static uint64_t steady_tfloat_label_i(uint64_t it, double * el) { return steady_template_float(2, 0, it, el); }
static uint64_t steady_tfloat_label_c(uint64_t it, double * el) { return steady_template_float(2, 1, it, el); }

/* ---- Floats and division (spec-runtime-float story 8, CAP-6) ----------------------------
 *
 * Each program is a Tang function `f(n)` with a C reference of the same loop (built with
 * the project's -ffp-contract=off, so a float result must agree bit for bit; an integer
 * one by value). The answer is checked inside the case, in --smoke too: a figure for a
 * program that computed something else is a figure of something else.
 *
 * Two methodologies, never merged. "jit-*" cases are a fresh engine for each timed run
 * (the run pays the interpreter's first touches, the counting to the threshold, the
 * compile and the entry, and throws the code away; the compiled side runs at a threshold
 * of one). "steady-*" cases use one execution for each timed run: a script calls the
 * function once (the first call), W more times (the warm-up) and T times (the counted
 * phase), and the host native `tick` stamps the clock between them; the compiled side runs
 * at a threshold of one, so the first call includes the compile.
 *
 * A function that returns a float exits compiled code once at the return (compiled code
 * cannot allocate, AD-27). That exit only boxes the value for its consumer: it is designed,
 * does not count toward the discard limit, and the function stays compiled, so the warm
 * calls of a `return s;` loop are compiled (the "cast" variants, `return s as int;`, have no
 * exit at all). A function with no loop whose every path ends at such an exit is declined at
 * the compile and runs in the interpreter. The harness asserts which rule each case follows. */

typedef struct {
  const char * source; /* function f(n) { ... } */
  int is_float;
  int64_t (*ref_int)(uint64_t n);
  double (*ref_float)(uint64_t n);
} FloatProgram;

static double ref_loop(uint64_t n) {
  double s = 0.0;
  for (uint64_t i = 0; i < n; i++) {
    s = s + (double)(int64_t)i * 0.5;
  }
  return s;
}
static int64_t ref_loop_cast(uint64_t n) { return (int64_t)ref_loop(n); }
static double ref_mixed_div(uint64_t n) {
  double s = 0.0;
  for (uint64_t i = 0; i < n; i++) {
    s = s + (double)(int64_t)i / 3.0;
  }
  return s;
}
static double ref_mixed_mul(uint64_t n) {
  double s = 0.0;
  for (uint64_t i = 0; i < n; i++) {
    s = s * 0.999 + (double)(int64_t)i;
  }
  return s;
}
static int64_t ref_cmp(uint64_t n) {
  int64_t c = 0;
  const double y = 100.0;
  for (uint64_t i = 0; i < n; i++) {
    double x = (double)(int64_t)i * 0.5;
    c += x < y;
    c += x == y;
    c += x >= y;
  }
  return c;
}
static int64_t ref_div3(uint64_t n) {
  int64_t s = 0;
  for (int64_t i = 0; i < (int64_t)n; i++) {
    s += i / 3;
  }
  return s;
}
static int64_t ref_mod7(uint64_t n) {
  int64_t s = 0;
  for (int64_t i = 0; i < (int64_t)n; i++) {
    s += i % 7;
  }
  return s;
}
static int64_t ref_div_var(uint64_t n) {
  int64_t s = 0;
  for (int64_t i = 0; i < (int64_t)n; i++) {
    s += i / ((i % 5) + 1);
  }
  return s;
}
static int64_t ref_mod_var(uint64_t n) {
  int64_t s = 0;
  for (int64_t i = 0; i < (int64_t)n; i++) {
    s += i % ((i % 5) + 1);
  }
  return s;
}
static int64_t ref_cast_int(uint64_t n) {
  int64_t s = 0;
  for (uint64_t i = 0; i < n; i++) {
    s += (int64_t)((double)(int64_t)i * 0.5);
  }
  return s;
}
static double ref_cast_float(uint64_t n) {
  double x = 0.0;
  for (uint64_t i = 0; i < n; i++) {
    x = x + (double)(int64_t)i;
  }
  return x;
}

#define LOOP_HEAD(init) "function f(n) { " init " i = 0; while (i < n) { "
#define LOOP_TAIL " i = i + 1; } return s; }"

static const FloatProgram programs[] = {
  /* 0: case 1, the accumulator from 0.0, returned (one exit, at the return) */
  {LOOP_HEAD("s = 0.0;") "s = s + i * 0.5;" LOOP_TAIL, 1, NULL, ref_loop},
  /* 1: the same loop returned through `as int` (no exit: the steady state that stays compiled) */
  {"function f(n) { s = 0.0; i = 0; while (i < n) { s = s + i * 0.5; i = i + 1; } return s as int; }", 0, ref_loop_cast, NULL},
  /* 2: case 2, the accumulator from the integer 0 (the merge rule: no raw slot) */
  {LOOP_HEAD("s = 0;") "s = s + i * 0.5;" LOOP_TAIL, 1, NULL, ref_loop},
  /* 3, 4: case 3, mixed integer and float */
  {LOOP_HEAD("s = 0.0;") "s = s + (i as float) / 3.0;" LOOP_TAIL, 1, NULL, ref_mixed_div},
  {LOOP_HEAD("s = 0.0;") "s = s * 0.999 + i;" LOOP_TAIL, 1, NULL, ref_mixed_mul},
  /* 5: case 4, float comparisons over raw operands */
  {"function f(n) { x = 0.0; y = 100.0; c = 0; i = 0; while (i < n) { x = i * 0.5; if (x < y) { c = c + 1; } "
   "if (x == y) { c = c + 1; } if (x >= y) { c = c + 1; } i = i + 1; } return c; }", 0, ref_cmp, NULL},
  /* 6 to 9: case 5, integer division and modulo (constant and steered divisors; no guard fails) */
  {LOOP_HEAD("s = 0;") "s = s + i / 3;" LOOP_TAIL, 0, ref_div3, NULL},
  {LOOP_HEAD("s = 0;") "s = s + i % 7;" LOOP_TAIL, 0, ref_mod7, NULL},
  {LOOP_HEAD("s = 0;") "s = s + i / ((i % 5) + 1);" LOOP_TAIL, 0, ref_div_var, NULL},
  {LOOP_HEAD("s = 0;") "s = s + i % ((i % 5) + 1);" LOOP_TAIL, 0, ref_mod_var, NULL},
  /* 10, 11: case 6, the casts */
  {LOOP_HEAD("s = 0;") "s = s + (i * 0.5) as int;" LOOP_TAIL, 0, ref_cast_int, NULL},
  {"function f(n) { s = 0.0; i = 0; while (i < n) { s = s + (i as float); i = i + 1; } return s; }", 1, NULL, ref_cast_float},
};

/* Which rule a program follows (see Policy): the float-returning programs with a loop exit once per call at
 * the return and are never discarded; the others exit nowhere. (The accumulator that starts from 0, an integer
 * the loop adds floats to, left at that mixed addition as an exit that counts, and was discarded at its eighth,
 * until spec-tang-host-extensibility story 12 called the interpreter's operator from compiled code past every
 * inline path: it exits nowhere now. The family's FK_E_NEG is the row that counts and is discarded.) */
static Policy program_policy(int idx) {
  switch (idx) {
    case 0: case 3: case 4: case 11: return POL_EXPECTED;
    default: return POL_NORMAL;
  }
}

static uint64_t float_n(void) { return smoke_mode ? 20000u : 1000000u; }
static uint64_t float_steady_n(void) { return smoke_mode ? 1000u : 100000u; }
static uint64_t float_warm(void) { return smoke_mode ? 2u : 10u; }
static uint64_t float_timed(void) { return smoke_mode ? 3u : 40u; }

/* Sets the expectation globals for program @p p at @p n; clear_expectations undoes it. */
static void set_expectations(const FloatProgram * p, uint64_t n) {
  if (p->is_float) {
    have_expected_float = 1;
    expected_float_bits = bits_of(p->ref_float(n));
  }
  else {
    have_expected_integer = 1;
    expected_integer = p->ref_int(n);
  }
}

static void clear_expectations(void) {
  have_expected_integer = 0;
  have_expected_float = 0;
}

static uint64_t program_fresh(int idx, int jit_on, uint64_t iterations, double * elapsed) {
  const FloatProgram * p = &programs[idx];
  uint64_t n = float_n();
  char source[1024];
  snprintf(source, sizeof(source), BENCH_TOP_LEAVES "%s f(%llu);", p->source, (unsigned long long)n);
  set_expectations(p, n);
  want_set(jit_on, program_policy(idx), 1u);
  uint64_t sink = run_source_with(source, iterations, elapsed, p->is_float ? GLTANG_KIND_FLOAT : GLTANG_KIND_INTEGER, 0,
      jit_on ? setup_jit_on : setup_jit_off);
  want_none();
  clear_expectations();
  return sink;
}

/* which: 0 the first call; 1 one call of the counted phase (after the warm-up). */
static uint64_t program_steady(int idx, int jit_on, int which, uint64_t iterations, double * elapsed) {
  const FloatProgram * p = &programs[idx];
  uint64_t n = float_steady_n();
  char source[1280];
  snprintf(source, sizeof(source),
      BENCH_TOP_LEAVES "%s use tick; tick(); r = f(%llu); tick(); w = 0; while (w < %llu) { f(%llu); w = w + 1; } tick(); "
      "i = 0; while (i < %llu) { r = f(%llu); i = i + 1; } tick(); r;",
      p->source, (unsigned long long)n, (unsigned long long)(which == 0 ? 0u : float_warm()), (unsigned long long)n,
      (unsigned long long)(which == 0 ? 0u : float_timed()), (unsigned long long)n);
  set_expectations(p, n);
  /* The float-returning programs exit at every return (an exit that does not count); the integer-returning
   * programs exit nowhere, the accumulator that starts from 0 among them. */
  const uint64_t calls = which == 0 ? 1u : 1u + float_warm() + float_timed();
  want_set(jit_on, program_policy(idx), calls);
  uint64_t sink = steady_run_x(source, p->is_float ? GLTANG_KIND_FLOAT : GLTANG_KIND_INTEGER, 0, jit_on ? 2 : 0, 4,
      which == 0 ? 0 : 2, which == 0 ? 1.0 : (double)float_timed(), iterations, elapsed);
  want_none();
  clear_expectations();
  return sink;
}

#define PROGRAM_FUNCTIONS(tag, idx) \
  static uint64_t tag##_fresh_i(uint64_t it, double * el) { return program_fresh(idx, 0, it, el); } \
  static uint64_t tag##_fresh_c(uint64_t it, double * el) { return program_fresh(idx, 1, it, el); } \
  static uint64_t tag##_first_i(uint64_t it, double * el) { return program_steady(idx, 0, 0, it, el); } \
  static uint64_t tag##_first_c(uint64_t it, double * el) { return program_steady(idx, 1, 0, it, el); } \
  static uint64_t tag##_warm_i(uint64_t it, double * el) { return program_steady(idx, 0, 1, it, el); } \
  static uint64_t tag##_warm_c(uint64_t it, double * el) { return program_steady(idx, 1, 1, it, el); }

PROGRAM_FUNCTIONS(p_loop_ret, 0)
PROGRAM_FUNCTIONS(p_loop_cast, 1)
PROGRAM_FUNCTIONS(p_merge_int0, 2)
PROGRAM_FUNCTIONS(p_mixed_div, 3)
PROGRAM_FUNCTIONS(p_mixed_mul, 4)
PROGRAM_FUNCTIONS(p_cmp, 5)
PROGRAM_FUNCTIONS(p_div3, 6)
PROGRAM_FUNCTIONS(p_mod7, 7)
PROGRAM_FUNCTIONS(p_div_var, 8)
PROGRAM_FUNCTIONS(p_mod_var, 9)
PROGRAM_FUNCTIONS(p_cast_int, 10)
PROGRAM_FUNCTIONS(p_cast_float, 11)

/* The case rows of one program: the fresh-engine pair, then the steady-state first-call and
 * warm-call pairs. @p fi and @p fc are the iteration counts of the interpreted and compiled
 * fresh cases, @p si and @p sc of the steady ones. */
#define PROGRAM_ROWS(fresh, steady, tag, fi, fc, si, sc) \
  {fresh "-interpreted", tag##_fresh_i, fi, 1u}, \
  {fresh "-compiled", tag##_fresh_c, fc, 1u}, \
  {steady "-interpreted-first-call", tag##_first_i, si * 10u, 1u}, \
  {steady "-compiled-first-call", tag##_first_c, sc * 10u, 1u}, \
  {steady "-interpreted-warm-call", tag##_warm_i, si, 1u}, \
  {steady "-compiled-warm-call", tag##_warm_c, sc, 1u},

/* ---- The function that ends in a float exit, and its controls (cases 7 to 11) ---- */

typedef enum {
  FK_RET,       /* a = 1.5; loop L times; return a * 2.0;               ends in a float return (an exit) */
  FK_PRINT,     /* ...; print(a * 2.0); return 0;                       a print of a raw float: an exit until spec-template-compiled
                 * story 4g compiled it (the double given to the interpreter's print), so now no exit and no decline */
  FK_CAST,      /* ...; return (a * 2.0) as int;                        the same float work, no float exit */
  FK_INT,       /* a = 1; loop L times; return a * 2;                   integer only: no pool */
  FK_GLOBAL,    /* ...; gv = a * 2.0; return 0;                          a store of a raw float to a global (an exit) */
  FK_ARG,       /* ...; h(a * 2.0); return 0;                            a raw float as a call argument (an exit) */
  FK_E_DIV0,    /* return x / 0.0;                                      an error at every call */
  FK_E_NANINT,  /* return x as int; x = NaN                             an error at every call, made by the cast's helper in compiled code: not an exit since
                 * spec-template-compiled story 4 (the row keeps its name, "float-exit-nanint", which the performance history keys on) */
  FK_E_MOD,     /* return x % 2.0;                                      an error at every call */
  FK_E_STR,     /* return x * "a";                                      an error at every call, the interpreter's operator called
                 * from compiled code: not an exit since spec-tang-host-extensibility story 12 */
  FK_E_NEG,     /* return -x; x = "a"                                   an error at every call, an exit that counts: discarded at the
                 * eighth (unary minus past its small-integer path leaves compiled code) */
  FK_N_INFSUB,  /* y = x * 1.0; z = y - y; z != z ? 1 : 0; x = inf      NaN arithmetic over raw operands: not an exit */
  FK_N_ZERODIV, /* z = 0.0; (z / x) as int; x = 2.0                     a zero result: not an exit */
  FK_TOPONLY,   /* only the top level runs: it declares g and never calls it (the cost of compiling the top level alone) */
  FK_CALLER     /* a compiled caller whose loop calls a loop-free float helper that is declined: remembered exits */
} FamilyKind;

static void family_function(FamilyKind k, unsigned loop, char * out, size_t size) {
  /* A loop of 0 iterations is no loop at all (no backward jump in the code): the shape the compile
   * declines when every path ends at an exit that only boxes a raw float. */
  char lf[96] = "";
  char li[96] = "";
  if (loop != 0u) {
    snprintf(lf, sizeof lf, "i = 0; while (i < %u) { a = a + 1.0; i = i + 1; } ", loop);
    snprintf(li, sizeof li, "i = 0; while (i < %u) { a = a + 1; i = i + 1; } ", loop);
  }
  switch (k) {
    case FK_RET:
      snprintf(out, size, "function g() { a = 1.5; %sreturn a * 2.0; }", lf);
      return;
    case FK_PRINT:
      snprintf(out, size, "function g() { a = 1.5; %sprint(a * 2.0); return 0; }", lf);
      return;
    case FK_CAST:
      snprintf(out, size, "function g() { a = 1.5; %sreturn (a * 2.0) as int; }", lf);
      return;
    case FK_INT:
      snprintf(out, size, "function g() { a = 1; %sreturn a * 2; }", li);
      return;
    case FK_GLOBAL:
      snprintf(out, size, "function g() { global gv; a = 1.5; %sgv = a * 2.0; return 0; }", lf);
      return;
    case FK_ARG:
      snprintf(out, size, "function h(x) { return 0; } function g() { a = 1.5; %sh(a * 2.0); return 0; }", lf);
      return;
    case FK_E_DIV0: snprintf(out, size, "function g(x) { return x / 0.0; }"); return;
    case FK_E_NANINT: snprintf(out, size, "function g(x) { return x as int; }"); return;
    case FK_E_MOD: snprintf(out, size, "function g(x) { return x %% 2.0; }"); return;
    case FK_E_STR: snprintf(out, size, "function g(x) { return x * \"a\"; }"); return;
    case FK_E_NEG: snprintf(out, size, "function g(x) { return -x; }"); return;
    case FK_N_INFSUB: snprintf(out, size, "function g(x) { y = x * 1.0; z = y - y; return z != z ? 1 : 0; }"); return;
    case FK_N_ZERODIV: snprintf(out, size, "function g(x) { z = 0.0; return (z / x) as int; }"); return;
    case FK_TOPONLY: snprintf(out, size, "function g() { return 1.5; }"); return;
    case FK_CALLER:
      snprintf(out, size, "function h(a) { return a * 1.5; } function g() { c = 0; i = 0; while (i < 10) { c = c + (h(i) as int); i = i + 1; } return c; }");
      return;
  }
}

static int family_has_argument(FamilyKind k) { return k >= FK_E_DIV0 && k != FK_CALLER && k != FK_TOPONLY; }
/* Which rule a family function follows (see Policy). */
static Policy family_policy(FamilyKind k, unsigned loop) {
  switch (k) {
    case FK_RET: case FK_GLOBAL: case FK_ARG: return loop == 0u ? POL_DECLINED : POL_EXPECTED;
    case FK_E_DIV0: case FK_E_MOD: return POL_DECLINED; /* a loop-free function that ends at the exit that boxes a raw operand */
    /* A NaN float object cast to int was a counted guard exit at every call until spec-template-compiled
     * story 4: it is now the interpreter's cast called from compiled code, so it makes the error with no exit. */
    case FK_E_NEG: return POL_COUNTED;
    case FK_CALLER: return POL_REMEMBERED;
    default: return POL_NORMAL;
  }
}


/* The statements that make the argument `av` before the first tick. 1000.0 times ten four
 * hundred times is an infinity. */
static const char * family_prelude(FamilyKind k) {
  switch (k) {
    case FK_E_NANINT: return "y = 1000.0; k = 0; while (k < 400) { y = y * 10.0; k = k + 1; } av = y - y;";
    case FK_N_INFSUB: return "y = 1000.0; k = 0; while (k < 400) { y = y * 10.0; k = k + 1; } av = y;";
    case FK_N_ZERODIV: return "av = 2.0;";
    case FK_E_NEG: return "av = \"a\";";
    case FK_CALLER: case FK_TOPONLY: return "av = 0;";
    case FK_GLOBAL: return "gv = 0;";
    default: return "av = 1.5;";
  }
}

/* The expectation of a family program's last result. Returns the kind. */
static GLTANG_ValueKind family_expectation(FamilyKind k, unsigned loop) {
  clear_expectations();
  double a = 1.5;
  switch (k) {
    case FK_RET:
      for (unsigned i = 0; i < loop; i++) {
        a = a + 1.0;
      }
      have_expected_float = 1;
      expected_float_bits = bits_of(a * 2.0);
      return GLTANG_KIND_FLOAT;
    case FK_CAST:
      for (unsigned i = 0; i < loop; i++) {
        a = a + 1.0;
      }
      have_expected_integer = 1;
      expected_integer = (int64_t)(a * 2.0);
      return GLTANG_KIND_INTEGER;
    case FK_INT:
      have_expected_integer = 1;
      expected_integer = 2 + 2 * (int64_t)loop;
      return GLTANG_KIND_INTEGER;
    case FK_N_INFSUB:
      have_expected_integer = 1;
      expected_integer = 1;
      return GLTANG_KIND_INTEGER;
    case FK_TOPONLY:
      have_expected_integer = 1;
      expected_integer = 0;
      return GLTANG_KIND_INTEGER;
    case FK_CALLER: { /* the sum of (int)(i * 1.5) for i < 10 */
      int64_t sum = 0;
      for (int i = 0; i < 10; i++) {
        sum += (int64_t)((double)i * 1.5);
      }
      have_expected_integer = 1;
      expected_integer = sum;
      return GLTANG_KIND_INTEGER;
    }
    case FK_E_DIV0:
    case FK_E_NANINT:
    case FK_E_MOD:
    case FK_E_STR:
    case FK_E_NEG:
      /* No C reference exists for an error value: the check is its kind, and the exit counters of
       * the case say where the error came from: compiled code's guard, the interpreter after a box exit,
       * or (FK_E_NANINT, since spec-template-compiled story 4) the cast's helper, with no exit at all. */
      return GLTANG_KIND_ERROR;
    default: /* the print, the global store and the call argument return 0; (0.0 / x) as int is 0 */
      have_expected_integer = 1;
      expected_integer = 0;
      return GLTANG_KIND_INTEGER;
  }
}

/* The script of a steady family case: call 1 (stamp 0 to 1), calls 2 to 8 (1 to 2), call 9
 * (2 to 3) and the calls after it, K of them (3 to 4). With a threshold of one the first
 * eight calls are compiled; a function that exits at every call is discarded at the eighth
 * exit, and the calls after run in the interpreter. */
static void family_script(FamilyKind k, unsigned loop, uint64_t middle, uint64_t ninth, uint64_t after, char * out, size_t size) {
  char function[256];
  family_function(k, loop, function, sizeof function);
  const char * arg = family_has_argument(k) ? "av" : "";
  const char * last = "r;";
  /* The loops after call 1 are cut short for the interval being measured (the stamps stay: five). */
  snprintf(out, size,
      BENCH_TOP_LEAVES "%s %s use tick; tick(); r = g(%s); tick(); i = 0; while (i < %llu) { r = g(%s); i = i + 1; } tick(); "
      "i = 0; while (i < %llu) { r = g(%s); i = i + 1; } tick(); "
      "i = 0; while (i < %llu) { r = g(%s); i = i + 1; } tick(); %s",
      function, family_prelude(k), arg, (unsigned long long)middle, arg, (unsigned long long)ninth, arg,
      (unsigned long long)after, arg, last);
}

static uint64_t family_after(void) { return smoke_mode ? 3u : 100u; }

/* which: 0 call 1, 1 calls 2 to 8 (per call), 2 call 9, 3 the calls after (per call). */
static uint64_t family_steady(FamilyKind k, unsigned loop, int jit_on, int which, uint64_t iterations, double * elapsed) {
  char source[1024];
  family_script(k, loop, which >= 1 ? 7u : 0u, which >= 2 ? 1u : 0u, which >= 3 ? family_after() : 0u, source, sizeof source);
  GLTANG_ValueKind kind = family_expectation(k, loop);
  static const double divisor[4] = {1.0, 7.0, 1.0, 0.0};
  const uint64_t calls = which == 0 ? 1u : which == 1 ? 8u : which == 2 ? 9u : 9u + family_after();
  want_set(jit_on, family_policy(k, loop), calls);
  if (jit_on && k == FK_ARG && loop == 0u) {
    want.callee_entries = (int64_t)calls; /* the declined caller runs in the interpreter, which calls the compiled h */
  }
  uint64_t sink = steady_run_x(source, kind, 0, jit_on ? 2 : 0, 5, which, which == 3 ? (double)family_after() : divisor[which], iterations, elapsed);
  want_none();
  clear_expectations();
  return sink;
}

/* A fresh engine, and the run is one call (the compile, the entry and the exit are in it). */
static uint64_t family_fresh(FamilyKind k, unsigned loop, int jit_on, uint64_t iterations, double * elapsed) {
  char function[256];
  char source[512];
  family_function(k, loop, function, sizeof function);
  snprintf(source, sizeof source, k == FK_TOPONLY ? BENCH_TOP_LEAVES "%s 0;" : BENCH_TOP_LEAVES "%s g();", function);
  GLTANG_ValueKind kind = family_expectation(k, loop);
  want_set(jit_on, family_policy(k, loop), 1u);
  if (jit_on && k == FK_ARG && loop == 0u) {
    want.callee_entries = 1;
  }
  uint64_t sink = run_source_with(source, iterations, elapsed, kind, 0, jit_on ? setup_jit_on : setup_jit_off);
  want_none();
  clear_expectations();
  return sink;
}

#define FAMILY_FUNCTIONS(tag, kind, loop) \
  BENCH_UNUSED static uint64_t tag##_fresh_i(uint64_t it, double * el) { return family_fresh(kind, loop, 0, it, el); } \
  BENCH_UNUSED static uint64_t tag##_fresh_c(uint64_t it, double * el) { return family_fresh(kind, loop, 1, it, el); } \
  BENCH_UNUSED static uint64_t tag##_s0_i(uint64_t it, double * el) { return family_steady(kind, loop, 0, 0, it, el); } \
  BENCH_UNUSED static uint64_t tag##_s1_i(uint64_t it, double * el) { return family_steady(kind, loop, 0, 1, it, el); } \
  BENCH_UNUSED static uint64_t tag##_s2_i(uint64_t it, double * el) { return family_steady(kind, loop, 0, 2, it, el); } \
  BENCH_UNUSED static uint64_t tag##_s3_i(uint64_t it, double * el) { return family_steady(kind, loop, 0, 3, it, el); } \
  BENCH_UNUSED static uint64_t tag##_s0_c(uint64_t it, double * el) { return family_steady(kind, loop, 1, 0, it, el); } \
  BENCH_UNUSED static uint64_t tag##_s1_c(uint64_t it, double * el) { return family_steady(kind, loop, 1, 1, it, el); } \
  BENCH_UNUSED static uint64_t tag##_s2_c(uint64_t it, double * el) { return family_steady(kind, loop, 1, 2, it, el); } \
  BENCH_UNUSED static uint64_t tag##_s3_c(uint64_t it, double * el) { return family_steady(kind, loop, 1, 3, it, el); }

FAMILY_FUNCTIONS(f_ret0, FK_RET, 0u)
FAMILY_FUNCTIONS(f_ret1, FK_RET, 1u)
FAMILY_FUNCTIONS(f_ret2, FK_RET, 2u)
FAMILY_FUNCTIONS(f_ret3, FK_RET, 3u)
FAMILY_FUNCTIONS(f_ret5, FK_RET, 5u)
FAMILY_FUNCTIONS(f_ret10, FK_RET, 10u)
FAMILY_FUNCTIONS(f_caller, FK_CALLER, 0u)
FAMILY_FUNCTIONS(f_toponly, FK_TOPONLY, 0u)
FAMILY_FUNCTIONS(f_print1, FK_PRINT, 1u)
FAMILY_FUNCTIONS(f_global1, FK_GLOBAL, 1u)
FAMILY_FUNCTIONS(f_arg1, FK_ARG, 1u)
FAMILY_FUNCTIONS(f_cast1, FK_CAST, 1u)
FAMILY_FUNCTIONS(f_int1, FK_INT, 1u)
FAMILY_FUNCTIONS(f_ret100, FK_RET, 100u)
FAMILY_FUNCTIONS(f_ret10k, FK_RET, 10000u)
FAMILY_FUNCTIONS(f_print0, FK_PRINT, 0u)
FAMILY_FUNCTIONS(f_print100, FK_PRINT, 100u)
FAMILY_FUNCTIONS(f_print10k, FK_PRINT, 10000u)
FAMILY_FUNCTIONS(f_cast0, FK_CAST, 0u)
FAMILY_FUNCTIONS(f_cast100, FK_CAST, 100u)
FAMILY_FUNCTIONS(f_cast10k, FK_CAST, 10000u)
FAMILY_FUNCTIONS(f_int0, FK_INT, 0u)
FAMILY_FUNCTIONS(f_int100, FK_INT, 100u)
FAMILY_FUNCTIONS(f_int10k, FK_INT, 10000u)
FAMILY_FUNCTIONS(f_global0, FK_GLOBAL, 0u)
FAMILY_FUNCTIONS(f_global100, FK_GLOBAL, 100u)
FAMILY_FUNCTIONS(f_arg0, FK_ARG, 0u)
FAMILY_FUNCTIONS(f_arg100, FK_ARG, 100u)
FAMILY_FUNCTIONS(f_div0, FK_E_DIV0, 0u)
FAMILY_FUNCTIONS(f_nanint, FK_E_NANINT, 0u)
FAMILY_FUNCTIONS(f_mod, FK_E_MOD, 0u)
FAMILY_FUNCTIONS(f_str, FK_E_STR, 0u)
FAMILY_FUNCTIONS(f_negstr, FK_E_NEG, 0u)
FAMILY_FUNCTIONS(f_infsub, FK_N_INFSUB, 0u)
FAMILY_FUNCTIONS(f_zerodiv, FK_N_ZERODIV, 0u)

/* All the rows of one family program: the fresh pair and the four steady intervals, interpreted
 * and compiled. */
#define FAMILY_ROWS(name, tag, it) \
  {name "-interpreted", tag##_fresh_i, it, 1u}, \
  {name "-compiled", tag##_fresh_c, it, 1u}, \
  {"steady-" name "-interpreted-call1", tag##_s0_i, it, 1u}, \
  {"steady-" name "-interpreted-calls2to8", tag##_s1_i, it, 1u}, \
  {"steady-" name "-interpreted-call9", tag##_s2_i, it, 1u}, \
  {"steady-" name "-interpreted-calls10on", tag##_s3_i, it, 1u}, \
  {"steady-" name "-compiled-call1", tag##_s0_c, it, 1u}, \
  {"steady-" name "-compiled-calls2to8", tag##_s1_c, it, 1u}, \
  {"steady-" name "-compiled-call9", tag##_s2_c, it, 1u}, \
  {"steady-" name "-compiled-calls10on", tag##_s3_c, it, 1u},

/* The rows of a program that has only the steady forms (an error or a NaN control). */
#define STEADY_FAMILY_ROWS(name, tag, it) \
  {"steady-" name "-interpreted-call1", tag##_s0_i, it, 1u}, \
  {"steady-" name "-interpreted-calls2to8", tag##_s1_i, it, 1u}, \
  {"steady-" name "-interpreted-call9", tag##_s2_i, it, 1u}, \
  {"steady-" name "-interpreted-calls10on", tag##_s3_i, it, 1u}, \
  {"steady-" name "-compiled-call1", tag##_s0_c, it, 1u}, \
  {"steady-" name "-compiled-calls2to8", tag##_s1_c, it, 1u}, \
  {"steady-" name "-compiled-call9", tag##_s2_c, it, 1u}, \
  {"steady-" name "-compiled-calls10on", tag##_s3_c, it, 1u},

/* ---- The pool dropped at every host return (case 10) ----
 *
 * `g()` of the cast family (float work, no float exit) is called in a loop with the run
 * sliced by fuel: each pause returns control to the host, which lets the float boxes go
 * (gltang_jit_release_pool), so the next entry into compiled code makes them again. The
 * unit of the figure is one host return (the elapsed time is divided by the pauses a run
 * took), and the counters give boxes made per host return. The check of the answer is the
 * sum of the calls' results. */
static uint64_t request_pattern(uint64_t slice, int jit_on, uint64_t iterations, double * elapsed) {
  /* A smoke run uses a slice of 30 whatever is asked, so that 200 calls (about 30 units of fuel each)
   * pause many times; the full run uses the slice it names. */
  uint64_t calls = smoke_mode ? 200u : 4000u;
  if (smoke_mode) {
    slice = 30u;
  }
  char function[256];
  char source[512];
  family_function(FK_CAST, 0u, function, sizeof function);
  snprintf(source, sizeof source, BENCH_TOP_LEAVES "%s s = 0; i = 0; while (i < %llu) { s = s + g(); i = i + 1; } s;", function, (unsigned long long)calls);
  have_expected_integer = 1;
  expected_integer = (int64_t)(3u * calls);
  want_set(jit_on, POL_NORMAL, 1u);
  uint64_t sink = run_source_with(source, iterations, elapsed, GLTANG_KIND_INTEGER, slice, jit_on ? setup_jit_on : setup_jit_off);
  want_none();
  have_expected_integer = 0;
  if (total_pauses < iterations) {
    setup_failed("a sliced run that did not pause at least once in every run");
  }
  /* The harness divides by the iterations; the figure is one host return, so scale the elapsed time by
   * iterations over the pauses of every run (and not by one run's). */
  *elapsed = *elapsed * (double)iterations / (double)total_pauses;
  return sink;
}

static uint64_t request_s30_i(uint64_t it, double * el) { return request_pattern(30, 0, it, el); }
static uint64_t request_s30_c(uint64_t it, double * el) { return request_pattern(30, 1, it, el); }
static uint64_t request_s300_i(uint64_t it, double * el) { return request_pattern(300, 0, it, el); }
static uint64_t request_s300_c(uint64_t it, double * el) { return request_pattern(300, 1, it, el); }
static uint64_t request_s3000_i(uint64_t it, double * el) { return request_pattern(3000, 0, it, el); }
static uint64_t request_s3000_c(uint64_t it, double * el) { return request_pattern(3000, 1, it, el); }
#endif

/* ---- Snapshots: a start from scratch against a start from a snapshot ---- */

/* A program with a heavy prologue: a table of 20,000 integers and a map of
 * 2,000 entries, built by loops, and then a long loop that reads the table.
 * The host's ready state is "the prologue has run": the context is paused right
 * after it, which is what a snapshot is for. A fuel budget that lands just
 * after the prologue is the cost of a copy of the program that stops after it. */
static const char snapshot_prologue[] =
  "table = [];\n"
  "index = {:};\n"
  "for (i = 0; i < 20000; i += 1) { table[i] = i * 7; }\n"
  "for (j = 0; j < 2000; j += 1) { index[\"k\" + (j as string)] = [j, j * j]; }\n"
  "total = 0;\n";
static const char snapshot_tail[] = "for (k = 0; k < 1000000; k += 1) { total += table[k % 20000]; }\ntotal;";
static const char snapshot_short_tail[] = "for (k = 0; k < 1; k += 1) { total += table[k]; }\ntotal;";

static uint64_t prologue_fuel(void) {
  char source[1024];
  snprintf(source, sizeof(source), "%s%s", snapshot_prologue, snapshot_short_tail);
  GLTANG_Program * program = compile_source(source, GLTANG_PARSE_SCRIPT);
  Engine e;
  engine_open(&e, program, GRCORE_UNLIMITED);
  GRCORE_Outcome outcome;
  if (grcore_run(e.context, gltang_execution_entry, e.execution, &outcome) != GRCORE_OK || outcome != GRCORE_OUTCOME_FINISHED) {
    setup_failed("the prologue calibration");
  }
  uint64_t fuel = grcore_context_fuel_used(e.context);
  engine_close(&e);
  gltang_program_release(program);
  return fuel;
}

/* One start from scratch: a context, a heap and an execution are made, and the
 * program is run until it pauses right after the prologue. An iteration is one
 * start, from creating the context to being paused at the ready point. */
static uint64_t start_scratch_run(uint64_t iterations, double * elapsed) {
  char source[1024];
  snprintf(source, sizeof(source), "%s%s", snapshot_prologue, snapshot_tail);
  GLTANG_Program * program = compile_source(source, GLTANG_PARSE_SCRIPT);
  uint64_t fuel = prologue_fuel();
  uint64_t sink = 0;
  double total = 0.0;
  for (uint64_t i = 0; i < iterations; i++) {
    double start = now_ns();
    Engine e;
    engine_open(&e, program, fuel);
    GRCORE_Outcome outcome;
    if (grcore_run(e.context, gltang_execution_entry, e.execution, &outcome) != GRCORE_OK || outcome != GRCORE_OUTCOME_PAUSED) {
      setup_failed("the start from scratch");
    }
    total += now_ns() - start;
    sink += grcore_context_fuel_used(e.context);
    engine_close(&e);
  }
  *elapsed = total;
  gltang_program_release(program);
  return sink;
}

/* One start from a snapshot taken at that ready point (once, outside the
 * clock): a context, a heap and an execution are made and the snapshot restored
 * into them. The same iteration, from creating the context to being paused at
 * the ready point. */
static uint64_t start_snapshot_run(uint64_t iterations, double * elapsed) {
  char source[1024];
  snprintf(source, sizeof(source), "%s%s", snapshot_prologue, snapshot_tail);
  GLTANG_Program * program = compile_source(source, GLTANG_PARSE_SCRIPT);
  uint64_t fuel = prologue_fuel();
  Engine origin;
  engine_open(&origin, program, fuel);
  GRCORE_Outcome outcome;
  if (grcore_run(origin.context, gltang_execution_entry, origin.execution, &outcome) != GRCORE_OK || outcome != GRCORE_OUTCOME_PAUSED) {
    setup_failed("the origin of the snapshot");
  }
  GLTANG_Snapshot * snapshot = NULL;
  if (gltang_snapshot_take(origin.execution, &snapshot) != GLTANG_OK) {
    setup_failed("the snapshot");
  }
  uint64_t sink = gltang_snapshot_size(snapshot);
  double total = 0.0;
  for (uint64_t i = 0; i < iterations; i++) {
    double start = now_ns();
    Engine e;
    engine_open(&e, program, GRCORE_UNLIMITED);
    if (gltang_snapshot_restore(e.execution, snapshot) != GLTANG_OK) {
      setup_failed("the start from the snapshot");
    }
    total += now_ns() - start;
    if (grcore_context_state(e.context) != GRCORE_CONTEXT_PAUSED) {
      setup_failed("the restored context is not paused");
    }
    sink += (uint64_t)i;
    engine_close(&e);
  }
  *elapsed = total;
  gltang_snapshot_release(snapshot);
  engine_close(&origin);
  gltang_program_release(program);
  return sink;
}

static const Case cases[] = {
    {"calibration", calibration_run, 200u * 1000u * 1000u, 1000u * 1000u},
    {"parse-small-script", parse_small_script_run, 100000u, 100u},
    {"parse-1MiB-template", parse_big_template_run, 20u, 1u},
    {"destroy-1MiB-template-tree", destroy_big_tree_run, 16u, 1u},
    {"compile-small-script", compile_small_script_run, 100000u, 100u},
    {"compile-1MiB-template", compile_big_template_run, 20u, 1u},
    {"run-loop-1000", run_loop_run, 5000u, 5u},
    {"run-fib-15", run_fib_run, 1000u, 2u},
    {"run-string-build-200", run_string_run, 5000u, 5u},
    {"run-array-build-1000", run_array_run, 5000u, 5u},
    {"run-polling-loop-1000", run_polling_run, 5000u, 5u},
    {"run-use-member-200", use_member_run, 5000u, 5u},
    {"run-native-call-1000", native_call_run, 5000u, 5u},
    {"run-template-call-200", template_call_run, 2000u, 5u},
    {"workaround-list-20-precompiled", workaround_list_precompiled_run, 500u, 1u},
    {"workaround-list-20-compiled", workaround_list_compiled_run, 200u, 1u},
    {"workaround-account-libraries-200", workaround_account_run, 5000u, 5u},
    {"described-list-20-built", described_list_built_run, 1000u, 1u},
    {"described-list-20-sealed", described_list_sealed_run, 1000u, 1u},
    {"described-wide-50000-integers", described_wide_run, 200u, 1u},
    {"described-strings-10000", described_strings_run, 200u, 1u},
    {"described-deep-60", described_deep_run, 5000u, 5u},
    {"described-path-read", described_path_run, 2000u, 2u},
    {"script-array-50000-same-size", built_in_script_wide_run, 200u, 1u},
    {"handle-native-reads-20-rows-x100", handle_read_run, 1000u, 2u},
    {"handle-native-builds-20-rows-x20", handle_build_run, 1000u, 2u},
    {"handle-bound-native-call-1000", handle_bound_run, 3000u, 5u},
    {"host-context-native-call-1000", host_context_call_run, 5000u, 5u},
    {"host-layer-use-200", language_layer_use_run, 5000u, 5u},
    {"host-execution-library-use-200", execution_library_use_run, 5000u, 5u},
    {"host-print-2000-no-sink", print_no_sink_run, 2000u, 5u},
    {"host-print-2000-with-sink", print_with_sink_run, 2000u, 5u},
    {"custom-add-1000", custom_add_run, 2000u, 5u},
    {"custom-integer-add-1000", custom_integer_add_run, 5000u, 5u},
    {"custom-attribute-read-1000", custom_attr_run, 2000u, 5u},
    {"custom-map-attribute-read-1000", custom_map_attr_run, 5000u, 5u},
    {"custom-make-1000", custom_make_run, 2000u, 5u},
#ifdef GLTANG_WITH_JIT
    {"custom-add-1000-compiled", custom_add_compiled_run, 2000u, 5u},
    {"custom-attribute-read-1000-compiled", custom_attr_compiled_run, 2000u, 5u},
#endif
    {"builtin-truth-tests-1000", builtin_truth_run, 3000u, 5u},
    {"array-for-1000", array_for_run, 3000u, 5u},
    {"string-attribute-read-1000", string_attr_run, 5000u, 5u},
    {"array-attribute-read-1000", array_attr_run, 5000u, 5u},
#ifndef GLTANG_BENCH_NO_TYPE_OPERATIONS
    {"custom-iterate-1000", custom_iterate_run, 2000u, 5u},
    {"custom-call-1000", custom_call_run, 2000u, 5u},
    {"custom-truth-1000", custom_truth_run, 2000u, 5u},
    {"custom-cast-int-1000", custom_cast_run, 2000u, 5u},
    {"custom-to-string-1000", custom_to_string_run, 2000u, 5u},
    {"host-string-attribute-read-1000", host_string_attr_run, 2000u, 5u},
    {"builtin-string-attribute-read-1000-registry-attached", builtin_string_attr_with_registry_run, 5000u, 5u},
#endif
#ifndef GLTANG_BENCH_NO_GUEST_CALLS
    {"reentry-map-1000-resumable-native", reentry_map_resumable_run, 2000u, 5u},
    {"reentry-map-1000-tang-loop", reentry_map_tang_loop_run, 3000u, 5u},
    {"reentry-map-1000-host-loop", reentry_map_host_loop_run, 3000u, 5u},
    {"reentry-callable-template-200", reentry_callable_template_run, 2000u, 5u},
    {"reentry-pause-resume-1000", reentry_pause_resume_run, 1000u, 2u},
    {"reentry-chain-depth-200", reentry_chain_run, 2000u, 5u},
#endif
#ifndef GLTANG_BENCH_NO_COLLECTOR_MODEL
    {"collector-make-final-1000", collector_make_final_run, 2000u, 5u},
    {"collector-weak-set-get-1000", collector_weak_run, 2000u, 5u},
    {"collector-value-store-1000", collector_value_store_run, 2000u, 5u},
#ifdef GLTANG_WITH_JIT
    {"collector-value-store-1000-compiled", collector_value_store_compiled_run, 2000u, 5u},
#endif
    {"collector-collect-20-of-1000-weak-cells", collector_collect_weak_run, 200u, 5u},
    {"collector-collect-20-of-1000-no-cells", collector_collect_plain_run, 200u, 5u},
    {"collector-id-round-trip-1000", collector_id_run, 2000u, 5u},
#endif
    {"run-swallowed-errors-2000-at-cap", swallowed_errors_run, 500u, 2u},
    {"run-random-global-1000", random_global_run, 5000u, 5u},
    {"run-statements-1000-polls-off", statements_off_run, 5000u, 5u},
    {"run-statements-1000-polls-on", statements_on_run, 5000u, 5u},
    {"start-scratch", start_scratch_run, 100u, 2u},
    {"start-snapshot", start_snapshot_run, 2000u, 2u},
#ifdef GLTANG_WITH_JIT
    {"jit-loop-10M-interpreted", jit_loop_interpreted_run, 3u, 1u},
    {"jit-loop-10M-compiled", jit_loop_compiled_run, 10u, 1u},
    {"jit-loop4-10M-interpreted", jit_loop4_interpreted_run, 3u, 1u},
    {"jit-loop4-10M-compiled", jit_loop4_compiled_run, 10u, 1u},
    {"profile-loop-10M-off", profile_loop_off_run, 3u, 1u},
    {"profile-loop-10M-1ms", profile_loop_1ms_run, 3u, 1u},
    {"jit-small-function-interpreted", small_function_interpreted_run, 5000u, 5u},
    {"jit-small-function-compiled", small_function_compiled_run, 5000u, 5u},
    {"fib-15-interpreted", fib15_interpreted_run, 1000u, 2u},
    {"fib-15-jit-default", fib15_default_run, 1000u, 2u},
    {"fib-15-jit-calls-off", fib15_calls_off_run, 1000u, 2u},
    {"fib-22-interpreted", fib22_interpreted_run, 100u, 1u},
    {"fib-22-jit-default", fib22_default_run, 100u, 1u},
    {"fib-22-jit-calls-off", fib22_calls_off_run, 100u, 1u},
    {"jit-native-call-1M-interpreted", jit_native_interpreted_run, 5u, 1u},
    {"jit-native-call-1M-compiled", jit_native_compiled_run, 10u, 1u},
    {"jit-native-call-1M-natives-off", jit_native_off_run, 5u, 1u},
    {"steady-fib-15-interpreted-first-call", steady_fib15_interpreted_first, 1000u, 2u},
    {"steady-fib-15-compiled-first-call", steady_fib15_compiled_first, 1000u, 2u},
    {"steady-fib-15-interpreted-warm-call", steady_fib15_interpreted_warm, 20u, 2u},
    {"steady-fib-15-compiled-warm-call", steady_fib15_compiled_warm, 20u, 2u},
    {"steady-fib-22-interpreted-first-call", steady_fib22_interpreted_first, 100u, 1u},
    {"steady-fib-22-compiled-first-call", steady_fib22_compiled_first, 100u, 1u},
    {"steady-fib-22-interpreted-warm-call", steady_fib22_interpreted_warm, 5u, 1u},
    {"steady-fib-22-compiled-warm-call", steady_fib22_compiled_warm, 5u, 1u},
    {"steady-template-interpreted-first-call", steady_template_interpreted_first, 1000u, 2u},
    {"steady-template-compiled-first-call", steady_template_compiled_first, 1000u, 2u},
    {"steady-template-interpreted-warm-call", steady_template_interpreted_warm, 50u, 2u},
    {"steady-template-compiled-warm-call", steady_template_compiled_warm, 50u, 2u},
    {"steady-template-rows-interpreted-per-row", steady_template_rows_interpreted, 20u, 2u},
    {"steady-template-rows-compiled-per-row", steady_template_rows_compiled, 20u, 2u},
    {"steady-template-float-print-interpreted-warm-call", steady_tfloat_print_i, 20u, 2u},
    {"steady-template-float-print-compiled-warm-call", steady_tfloat_print_c, 20u, 2u},
    {"steady-template-float-constant-label-interpreted-warm-call", steady_tfloat_const_i, 20u, 2u},
    {"steady-template-float-constant-label-compiled-warm-call", steady_tfloat_const_c, 20u, 2u},
    {"steady-template-float-label-interpreted-warm-call", steady_tfloat_label_i, 20u, 2u},
    {"steady-template-float-label-compiled-warm-call", steady_tfloat_label_c, 20u, 2u},
    PROGRAM_ROWS("jit-float-loop-ret", "steady-float-loop-ret", p_loop_ret, 3u, 20u, 2u, 8u)
    PROGRAM_ROWS("jit-float-loop-cast", "steady-float-loop-cast", p_loop_cast, 3u, 20u, 2u, 8u)
    PROGRAM_ROWS("jit-float-merge-int0", "steady-float-merge-int0", p_merge_int0, 3u, 3u, 2u, 2u)
    PROGRAM_ROWS("jit-float-mixed-div", "steady-float-mixed-div", p_mixed_div, 3u, 20u, 2u, 8u)
    PROGRAM_ROWS("jit-float-mixed-mul", "steady-float-mixed-mul", p_mixed_mul, 3u, 20u, 2u, 8u)
    PROGRAM_ROWS("jit-float-cmp", "steady-float-cmp", p_cmp, 3u, 20u, 2u, 8u)
    PROGRAM_ROWS("jit-intdiv-div3", "steady-float-intdiv-div3", p_div3, 3u, 20u, 2u, 8u)
    PROGRAM_ROWS("jit-intdiv-mod7", "steady-float-intdiv-mod7", p_mod7, 3u, 20u, 2u, 8u)
    PROGRAM_ROWS("jit-intdiv-div-var", "steady-float-intdiv-div-var", p_div_var, 3u, 20u, 2u, 8u)
    PROGRAM_ROWS("jit-intdiv-mod-var", "steady-float-intdiv-mod-var", p_mod_var, 3u, 20u, 2u, 8u)
    PROGRAM_ROWS("jit-float-cast-int", "steady-float-cast-int", p_cast_int, 3u, 20u, 2u, 8u)
    PROGRAM_ROWS("jit-float-cast-float", "steady-float-cast-float", p_cast_float, 3u, 20u, 2u, 8u)
    FAMILY_ROWS("float-return-L0", f_ret0, 500u)
    FAMILY_ROWS("float-return-L1", f_ret1, 500u)
    FAMILY_ROWS("float-return-L2", f_ret2, 500u)
    FAMILY_ROWS("float-return-L3", f_ret3, 500u)
    FAMILY_ROWS("float-return-L5", f_ret5, 500u)
    FAMILY_ROWS("float-return-L10", f_ret10, 500u)
    FAMILY_ROWS("float-caller-declined", f_caller, 500u)
    {"float-toplevel-only-interpreted", f_toponly_fresh_i, 500u, 1u},
    {"float-toplevel-only-compiled", f_toponly_fresh_c, 500u, 1u},
    FAMILY_ROWS("float-print-L1", f_print1, 500u)
    FAMILY_ROWS("float-store-L1", f_global1, 500u)
    FAMILY_ROWS("float-arg-L1", f_arg1, 500u)
    FAMILY_ROWS("float-entry-cast-L1", f_cast1, 500u)
    FAMILY_ROWS("float-entry-int-L1", f_int1, 500u)
    FAMILY_ROWS("float-return-L100", f_ret100, 200u)
    FAMILY_ROWS("float-return-L10000", f_ret10k, 8u)
    FAMILY_ROWS("float-print-L0", f_print0, 500u)
    FAMILY_ROWS("float-print-L100", f_print100, 200u)
    FAMILY_ROWS("float-print-L10000", f_print10k, 8u)
    FAMILY_ROWS("float-entry-cast-L0", f_cast0, 500u)
    FAMILY_ROWS("float-entry-cast-L100", f_cast100, 200u)
    FAMILY_ROWS("float-entry-cast-L10000", f_cast10k, 8u)
    FAMILY_ROWS("float-entry-int-L0", f_int0, 500u)
    FAMILY_ROWS("float-entry-int-L100", f_int100, 200u)
    FAMILY_ROWS("float-entry-int-L10000", f_int10k, 8u)
    FAMILY_ROWS("float-store-L0", f_global0, 500u)
    FAMILY_ROWS("float-store-L100", f_global100, 200u)
    FAMILY_ROWS("float-arg-L0", f_arg0, 500u)
    FAMILY_ROWS("float-arg-L100", f_arg100, 200u)
    STEADY_FAMILY_ROWS("float-exit-div0", f_div0, 500u)
    STEADY_FAMILY_ROWS("float-exit-nanint", f_nanint, 500u)
    STEADY_FAMILY_ROWS("float-exit-mod", f_mod, 500u)
    STEADY_FAMILY_ROWS("float-exit-str", f_str, 500u)
    STEADY_FAMILY_ROWS("counted-exit-neg-str", f_negstr, 500u)
    STEADY_FAMILY_ROWS("float-exit-ctl-infsub", f_infsub, 500u)
    STEADY_FAMILY_ROWS("float-exit-ctl-zerodiv", f_zerodiv, 500u)
    {"float-request-slice30-interpreted", request_s30_i, 5u, 1u},
    {"float-request-slice30-compiled", request_s30_c, 5u, 1u},
    {"float-request-slice300-interpreted", request_s300_i, 5u, 1u},
    {"float-request-slice300-compiled", request_s300_c, 5u, 1u},
    {"float-request-slice3000-interpreted", request_s3000_i, 5u, 1u},
    {"float-request-slice3000-compiled", request_s3000_c, 5u, 1u},
#endif
};

#define REPEATS 7

static int compare_double(const void * a, const void * b) {
  double x = *(const double *)a;
  double y = *(const double *)b;
  return (x > y) - (x < y);
}

int main(int argc, char ** argv) {
  int smoke = 0;
  const char * only = NULL; /* run the cases whose name begins with this */
  for (int i = 1; i < argc; i++) {
    if (strcmp(argv[i], "--only") == 0 && i + 1 < argc) {
      only = argv[++i];
    }
    else if (strcmp(argv[i], "--smoke") == 0) {
      smoke = 1;
#ifdef GLTANG_WITH_JIT
      smoke_mode = 1;
#endif
    }
    else {
      fprintf(stderr, "bench: unknown argument '%s'\n", argv[i]);
      return 2;
    }
  }

  /* Naming the library's version proves the harness linked the library it
   * claims to measure, and ties every figure to the build that produced it. */
  printf("lang-tang %s, %s run\n", gltang_version_string(), smoke ? "smoke" : "full");

  int repeats = smoke ? 1 : REPEATS;
  for (size_t c = 0; c < sizeof(cases) / sizeof(cases[0]); c++) {
    if (only && strncmp(cases[c].name, only, strlen(only)) != 0) {
      continue;
    }
    uint64_t n = smoke ? cases[c].smoke_iterations : cases[c].iterations;
    double ns[REPEATS];
    uint64_t sink = 0;
    for (int r = 0; r < repeats; r++) {
      sink ^= cases[c].run(n, &ns[r]);
    }
    qsort(ns, (size_t)repeats, sizeof(ns[0]), compare_double);
    double best = ns[0] / (double)n;
    double median = ns[repeats / 2] / (double)n;
    if (!(best > 0.0)) {
      fprintf(stderr, "bench: %s measured no time; the clock is unusable\n", cases[c].name);
      return 1;
    }
    printf("%-30s best %12.2f ns/iter   median %12.2f ns/iter   (n=%llu, sink=%llx)\n",
        cases[c].name, best, median, (unsigned long long)n, (unsigned long long)sink);
#ifdef GLTANG_WITH_JIT
    if (strncmp(cases[c].name, "steady-", 7) == 0) {
      printf("  %s: compiled calls %llu, call exits %llu, functions compiled %llu, compile failures %llu, entries %llu, deopts %llu, deepest chain %llu\n",
          cases[c].name, (unsigned long long)last_jit_stats.calls,
          (unsigned long long)(last_jit_stats.call_exits_remembered + last_jit_stats.call_exits_push_refused + last_jit_stats.call_exits_callee_guard + last_jit_stats.call_exits_native_stack),
          (unsigned long long)last_jit_stats.functions_compiled, (unsigned long long)last_jit_stats.compile_failures,
          (unsigned long long)last_jit_stats.entries, (unsigned long long)last_jit_stats.deopts, (unsigned long long)last_jit_stats.deepest_chain);
    }
    if (strncmp(cases[c].name, "steady-template-", 16) == 0) {
      /* What the template policy asserts (want_template), printed for the record and for a build that
       * runs unchecked (BENCH_UNCHECKED, the "before" of an A/B). */
      printf("  %s: returns %llu, exits_expected %llu, exits_counted %llu, functions_discarded %llu, native calls %llu, member loads %llu\n",
          cases[c].name, (unsigned long long)last_jit_stats.returns, EXITSTAT(exits_expected), EXITSTAT(exits_counted),
          (unsigned long long)last_jit_stats.functions_discarded, (unsigned long long)last_jit_stats.native_calls,
          (unsigned long long)last_jit_stats.member_loads);
    }
    if (strncmp(cases[c].name, "jit-float-", 10) == 0 || strncmp(cases[c].name, "jit-intdiv-", 11) == 0
        || strncmp(cases[c].name, "steady-float-", 13) == 0 || strncmp(cases[c].name, "float-", 6) == 0) {
      printf("  %s: entries %llu, deopts %llu, values_boxed %llu, box_pool_made %llu, functions_compiled %llu, functions_discarded %llu, compile_failures %llu, "
             "exits_expected %llu, exits_counted %llu, declined_expected %llu, host_returns %llu, heap collections %llu, heap allocations %llu\n",
          cases[c].name, (unsigned long long)last_jit_stats.entries, (unsigned long long)last_jit_stats.deopts,
          (unsigned long long)last_jit_stats.values_boxed, (unsigned long long)last_jit_stats.box_pool_made,
          (unsigned long long)last_jit_stats.functions_compiled, (unsigned long long)last_jit_stats.functions_discarded,
          (unsigned long long)last_jit_stats.compile_failures, EXITSTAT(exits_expected),
          EXITSTAT(exits_counted), EXITSTAT(functions_declined_expected),
          (unsigned long long)last_pauses,
          (unsigned long long)last_heap_collections, (unsigned long long)last_heap_allocations);
    }
    if (strncmp(cases[c].name, "fib-", 4) == 0) {
      printf("  %s: compiled calls %llu, call exits %llu (remembered %llu, push refused %llu, callee guard %llu, native stack %llu), compiled at call %llu, deepest chain %llu, hook argument errors %llu\n",
          cases[c].name, (unsigned long long)last_jit_stats.calls,
          (unsigned long long)(last_jit_stats.call_exits_remembered + last_jit_stats.call_exits_push_refused + last_jit_stats.call_exits_callee_guard + last_jit_stats.call_exits_native_stack),
          (unsigned long long)last_jit_stats.call_exits_remembered, (unsigned long long)last_jit_stats.call_exits_push_refused,
          (unsigned long long)last_jit_stats.call_exits_callee_guard, (unsigned long long)last_jit_stats.call_exits_native_stack,
          (unsigned long long)last_jit_stats.compile_at_call, (unsigned long long)last_jit_stats.deepest_chain,
          (unsigned long long)last_jit_stats.hook_argument_errors);
    }
#endif
  }
#ifndef GLTANG_WITH_JIT
  /* Named, not left out: the cases of the compiled float and division operations need the JIT. */
  printf("jit-float-*, jit-intdiv-*, steady-float-*, float-return-*, float-print-*, float-store-*, float-arg-*, float-entry-*, float-exit-*, float-request-*, "
         "steady-fib-*, steady-template-*, fib-*, jit-loop-*: skipped, this build has no JIT (JIT=no)\n");
#endif
  return 0;
}
