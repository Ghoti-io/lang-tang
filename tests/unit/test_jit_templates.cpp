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

// The output operations in compiled code (spec-template-compiled story 1, CAP-1), and the
// end of a statement and of a template (story 2, CAP-2).
//
// `PRINT`, `PRINT_CONST` and `CLEAR_RESULT` run in compiled code as calls of the
// interpreter's own functions (`gltang_vm_op_print`, `gltang_vm_print_constant`,
// `gltang_vm_set_result`), so there is one implementation of printing. Each test runs
// one program interpreted and with every function compiled at its first poll, and
// requires the two runs to be the same run (output, result, error list, fuel, every
// poll and its identity; jit_harness.h), and then says in numbers that the prints ran
// compiled: the `output_calls` counter, and no exit.
//
// Story 2 compiles `SET_RESULT`, `DISCARD` and `STORE_GLOBAL`, and makes `HALT` a return
// (the interpreter then runs `HALT`'s body: the budget scope of a template call cannot
// close while compiled code is open). Before it, a script's top level left compiled code
// at its first function declaration (a global store), and a template's function 0 at its
// `HALT`, and the counts here allowed that one exit; now the top level and a template's
// function 0 run to their end compiled, and each count below is the exits a test makes
// beyond none.
//
// Story 3 compiles the value operations between the prints: a string constant, `+` past the
// small-integer path, `INDEX`, `SLICE` and the `ATTR` of a value that is not a library, each a
// call of the interpreter's own function; a host-defined operand of one is a real exit before it.
//
// Story 4 compiles the value-building operations: a `CAST` (to bool, to string, and to int of a
// value the inline path does not take), the `ARRAY` and `MAP` literals (an allocating call, then
// no-GC fills of the elements, which stay in compiled registers across the allocation) and `ADOPT`
// of a container (the interpreter's copy). A cast to int of a float constant is folded inside the
// small-integer range and an exit outside it.
//
// Story 4d gives a text, a print of a short string and a map's attribute by a constant name a fast
// path: the common case done in compiled code by a second implementation of it, with the
// interpreter's function the slow path for everything else; the tests at the end hold each condition.
//
// Each can fail, and has been seen to: tests/planted/152 to 155, 157 and 158, 159 to 167, 169 to
// 176, 179 to 191, 198, 199, 202 to 204 and 205 to 213 here (173, 183, 185, 191 and 203 are the interpreter's, seen
// only by the JIT arm; 198 and 204 are in the runtime poll both tiers share, and only a test of each tier
// on its own sees 198, whose interpreter half runs in the JIT=no arm too),
// 168 here under relocation torture, 177 in testJit_floats (the opcode policy) and 156 in
// testObserver (the frame differential over the output programs).

#include "exec_harness.h"
#include "jit_harness.h"
#include "test_helpers.h"

#include <ghoti.io/lang-tang/bytecode.h>
#include <ghoti.io/lang-tang/type.h>

#include <fstream>
#include <functional>
#include <map>
#include <sstream>
#include <set>
#include <string>
#include <vector>

using namespace jt;

namespace {

// One long operation a line, each past the pacing interval, so that every poll inside one names
// that line and nothing else on it polls (line 3's constant is made by a call that does not stand,
// so the poll that makes it names whatever was written last, and is not counted): a concatenation,
// a slice, a print, the index of one grapheme of 6001 bytes, a retag, a render, a cast to string
// and a copying `ADOPT`. Lines 1 and 2 build the string and the array, polling at their loops'
// back-edges and inside their concatenations; line 12's short operations poll nowhere.
std::string long_operations() {
  std::string grapheme = "e";
  for (int k = 0; k < 3000; ++k) {
    grapheme += "\xcc\x81";  // U+0301, combining acute accent
  }
  return "s = \"0123456789\"; for (k = 0; k < 11; k += 1) { s = s + s; }\n"
         "a = [1, 2, 3, 4]; for (k = 0; k < 10; k += 1) { a = a + a; }\n"
         "g = \"" + grapheme + "\";\n"
         "x = s + s;\n"
         "y = x[1:40000:2];\n"
         "print(y);\n"
         "c = g[0];\n"
         "h = s.html;\n"
         "r = h.render;\n"
         "w = a as string;\n"
         "m = [a];\n"
         "z = \"<\" + \"li\"; print(z); q = z[0];\n";
}

/**
 * Runs long_operations() at `threshold` (0: the interpreter) with a poll handler that makes every
 * poll take the slow path, and requires the polls inside each long operation to name its line.
 * An operation that may poll partway writes nothing until a poll happens inside it, and that poll
 * then writes the operation's identity (story 4b, gltang_vm_native_poll). The tests that compare
 * the two tiers cannot see a poll that reports an earlier position on both of them (the identity
 * never written, so the frame still holds the last poll's); this reads each tier on its own.
 */
void expect_polls_at_their_operations(long threshold, GLTANG_JitStats * stats) {
  const std::string source = long_operations();
  Compiled page(source, Mode::Script, "positions.tang");
  ASSERT_TRUE(page.ok()) << page.error.message;
  tt::Config config;
  config.jit_threshold = threshold;
  Context context(page.program, config);
  ASSERT_TRUE(context.ok());
  Script script;
  ASSERT_TRUE(script.attach(context.context));
  ASSERT_TRUE(context.execute());
  std::map<int, uint64_t> by_line;
  for (const GRCORE_PollIdentity & id : script.identities) {
    int line = 0;
    ASSERT_EQ(gltang_program_locate(page.program, id.function, id.offset, &line), GLTANG_OK) << id.function << "/" << id.offset;
    ++by_line[line];
  }
  const char * const what[] = {"", "the string's loop (the control)", "the array's loop (the control)", "",
      "the concatenation of 40960 bytes", "the slice", "the print of 20000 bytes", "the index of the long grapheme",
      "the retag", "the render", "the cast to string", "the copying ADOPT"};
  EXPECT_GE(by_line[1], 11u) << "threshold " << threshold << ": " << what[1];
  EXPECT_GE(by_line[2], 10u) << "threshold " << threshold << ": " << what[2];
  EXPECT_GE(by_line[4], 10u) << "threshold " << threshold << ": " << what[4];
  for (int line = 5; line <= 11; ++line) {
    EXPECT_GE(by_line[line], 1u) << "threshold " << threshold << ": no poll names line " << line << ", " << what[line];
  }
  EXPECT_EQ(by_line[12], 0u) << "threshold " << threshold << ": short operations, no poll inside";
  if (stats) {
    *stats = context.jit_stats();
  }
}

}  // namespace

TEST(JitTemplates, APollInsideALongOperationReportsThatOperationsOwnPositionInTheInterpreter) {
  // Both arms run this, the JIT=no arm included: the interpreter's half of planted 198, whose
  // defect is in the runtime poll both tiers share.
  expect_polls_at_their_operations(0, nullptr);
}

#ifdef GLTANG_WITH_JIT

namespace {

Scenario scenario(const std::string & source, Mode mode = Mode::Script) {
  Scenario sc;
  sc.source = source;
  sc.mode = mode;
  sc.script = true;  // every poll takes the slow path and is counted, with its identity
  return sc;
}

/// What an output sink was given, and the call (from 0) it refuses; -1 for none.
struct Delivery {
  std::string bytes;
  int refuse_at = -1;
  int calls = 0;
};

bool sink_fn(void * user, const char * bytes, size_t length, GLTANG_String_Type) {
  Delivery * d = static_cast<Delivery *>(user);
  if (d->calls++ == d->refuse_at) {
    return false;
  }
  d->bytes.append(bytes, length);
  return true;
}

uint64_t native_polls(Context & context, const char * native) {
  uint64_t n = 0;
  EXPECT_EQ(gltang_execution_native_polls(context.execution, native, &n), GLTANG_OK);
  return n;
}

}  // namespace

TEST(JitTemplates, ALoopOfPrintsRunsCompiledWithNoExitAtAPrintAndTheSameBytesFuelAndPolls) {
  GLTANG_REQUIRE_JIT_BACKEND();
  // `r = print(i)`: a print's value is null, so the function returns null; a print that
  // left its operand in place would return 99. (A bare `print(i);`, which ends in
  // `DISCARD`, is story 2's test below.)
  Scenario sc = scenario("function f(n) { r = 1; i = 0; while (i < n) { r = print(i); i = i + 1; } return r; }\nx = f(100);\nx;\n");
  Outcome plain, jit;
  expect_same(sc, &plain, &jit);
  ASSERT_FALSE(HasFailure());
  std::string expected;
  for (int i = 0; i < 100; ++i) {
    expected += std::to_string(i);
  }
  EXPECT_EQ(jit.raw, expected);
  EXPECT_GT(jit.polls, 100u) << "the loop polled at every iteration, and the polls were compared";
  EXPECT_EQ(jit.stats.functions_compiled, 2u);
  EXPECT_EQ(jit.stats.output_calls, 100u) << "every print was a compiled call of the interpreter's print";
  EXPECT_EQ(jit.stats.deopts, 0u) << "no print left compiled code, and the top level ran to its end";
  EXPECT_EQ(jit.stats.functions_discarded, 0u);
  EXPECT_EQ(plain.stats.output_calls, 0u);
}

TEST(JitTemplates, ATemplateWhoseFirstOperationIsTextIsCompiledAndItsTextAndClearsRunCompiled) {
  GLTANG_REQUIRE_JIT_BACKEND();
  // The function's first operation is `PRINT_CONST`, which the entry check used to
  // decline: the function was not compiled at all. Its `HALT` was an exit until story 2.
  Scenario sc = scenario("head<% if (1 < 2) { %>yes<% } else { %>no<% } %>tail", Mode::Template);
  Outcome plain, jit;
  expect_same(sc, &plain, &jit);
  ASSERT_FALSE(HasFailure());
  EXPECT_EQ(jit.raw, "headyestail");
  EXPECT_EQ(jit.stats.functions_compiled, 1u) << "the template's function 0 was compiled, not declined";
  EXPECT_EQ(jit.stats.entries, 1u);
  EXPECT_EQ(jit.stats.output_calls, 3u) << "the three texts were printed by compiled code";
  EXPECT_GE(jit.stats.result_clears, 1u) << "a text statement clears the template's result, in compiled code";
  EXPECT_EQ(jit.stats.deopts, 0u) << "the HALT is a return (story 2)";
  EXPECT_EQ(jit.stats.returns, 1u);
}

TEST(JitTemplates, APrintOfAnErrorLogsItAsPrintedAndAppendsNothing) {
  GLTANG_REQUIRE_JIT_BACKEND();
  // The error is made by the top level (1 / 0, the interpreter's division called from
  // compiled code) and printed by the compiled `f`.
  Scenario sc = scenario("function f(e) { r = print(e); print(\"|\"); return r; }\nx = f(1 / 0);\nx;\n");
  Outcome plain, jit;
  expect_same(sc, &plain, &jit);
  ASSERT_FALSE(HasFailure());
  EXPECT_EQ(jit.raw, "|") << "an error prints as nothing";
  EXPECT_NE(jit.errors.find(std::to_string((int)GLTANG_ERROR_HOW_PRINTED) + ":"), std::string::npos)
      << "the error was entered as printed: " << jit.errors;
  // The interpreter's print of an error swallows it, and the print's value is null (only a
  // print that fails, for memory or a refused delivery, has an error as its value).
  EXPECT_EQ(jit.result, plain.result);
  EXPECT_EQ(jit.result.find("Division by zero"), std::string::npos) << jit.result;
  EXPECT_EQ(jit.stats.output_calls, 2u);
  EXPECT_EQ(jit.stats.deopts, 0u) << "1 / 0 is the interpreter's division called from compiled code, and nothing leaves";
}

TEST(JitTemplates, ALargePrintPollsAsOftenChargesTheSameFuelAndAScopeThatRunsOutInsideItStopsAtTheSamePoll) {
  GLTANG_REQUIRE_JIT_BACKEND();
  // 20480 bytes: five pacing polls of GLTANG_POLL_BYTES each, inside the compiled call.
  {
    Scenario sc = scenario("function f(s) { r = print(s); print(\"|\"); return r; }\n"
                           "s = \"0123456789\"; for (k = 0; k < 11; k += 1) { s = s + s; }\nx = f(s);\nx;\n");
    std::vector<uint64_t> paced;
    sc.after = [&](Context & context) { paced.push_back(native_polls(context, "PRINT")); };
    Outcome plain, jit;
    expect_same(sc, &plain, &jit);
    ASSERT_FALSE(HasFailure());
    ASSERT_EQ(paced.size(), 2u);
    EXPECT_EQ(paced[0], paced[1]) << "the same pacing polls";
    EXPECT_GE(paced[1], 5u);
    EXPECT_EQ(jit.raw.size(), 20481u);
    EXPECT_EQ(jit.stats.output_calls, 2u);
    // Until story 3 the top level left at its first string concatenation (`s + s`); now the
    // concatenations are compiled calls too, so nothing leaves.
    EXPECT_EQ(jit.stats.deopts, 0u) << "the large print polled inside compiled code and did not leave it";
    EXPECT_EQ(jit.stats.value_calls, 12u) << "the string constant and the eleven `s + s` (`k += 1` is the small-integer path)";
  }
  // A template whose text is longer than the pacing interval, called with a scope of 60
  // fuel: the scope runs out at a pacing poll inside the compiled `PRINT_CONST`, the
  // helper reports the unwind, compiled code leaves through the chain deopt, and the
  // text printed so far is taken back.
  {
    Scenario sc = scenario("use big; print(\"[\"); print(big()); print(\"]\");\n");
    sc.parts.push_back(Part{"big", std::string(20000, 'x') + "<% k = 0; %>tail", 60, GLTANG_SCOPE_EMPTY, Mode::Template});
    std::vector<uint64_t> paced;
    sc.after = [&](Context & context) { paced.push_back(native_polls(context, "PRINT")); };
    Outcome plain, jit;
    expect_same(sc, &plain, &jit);
    ASSERT_FALSE(HasFailure());
    ASSERT_EQ(paced.size(), 2u);
    EXPECT_EQ(paced[0], paced[1]);
    EXPECT_GE(paced[1], 1u);
    EXPECT_EQ(jit.raw, "[]") << "the scope ran out inside the text, which was rolled back";
    EXPECT_NE(jit.errors.find(std::to_string((int)GLTANG_ERROR_HOW_SCOPE_LIMIT) + ":"), std::string::npos) << jit.errors;
    // Two compiled outputs ran: the top level's `print("[")` (its `use big` is made in compiled code,
    // so the top level no longer leaves before it) and the template's long text, and the unwind came
    // out of the second.
    EXPECT_EQ(jit.stats.output_calls, 2u);
    EXPECT_EQ(jit.stats.native_status_unwinds, 1u) << "the unwind left compiled code from inside the print";
    EXPECT_EQ(jit.stats.native_status_deopts, 0u);
  }
  // The same text with no scope limit: polls compared one by one, every one inside the print. The
  // template's last text follows an HTML string, so it starts a segment and is the thunk, not story
  // 4d's fast path: a thunk that left its stand set (planted 199) is then seen at the polls of the
  // template's output string, built after it by HALT's body, which does not stand.
  {
    Scenario sc = scenario("use big; print(\"[\"); print(big()); print(\"]\");\n");
    sc.parts.push_back(Part{"big", std::string(20000, 'x') + "<% k = 0; %><%= \"<b>\".html %>tail", 100000, GLTANG_SCOPE_EMPTY, Mode::Template});
    std::vector<uint64_t> paced;
    sc.after = [&](Context & context) { paced.push_back(native_polls(context, "PRINT")); };
    Outcome plain, jit;
    expect_same(sc, &plain, &jit);
    ASSERT_FALSE(HasFailure());
    ASSERT_EQ(paced.size(), 2u);
    EXPECT_EQ(paced[0], paced[1]);
    EXPECT_GE(paced[1], 4u);
    EXPECT_EQ(jit.raw, "[" + std::string(20000, 'x') + "<b>tail]");
    EXPECT_EQ(jit.stats.fast_prints, 0u) << "every text took the thunk";
  }
}

TEST(JitTemplates, ARefusedDeliveryIsRolledBackAndThePrintsValueIsHostFunctionFailed) {
  GLTANG_REQUIRE_JIT_BACKEND();
  // The print is on a line of its own, so the origin of the error it makes names it.
  Scenario sc = scenario(
      "function f(n) {\n"
      "  r = null;\n"
      "  i = 0;\n"
      "  while (i < n) {\n"
      "    p = print(i);\n"
      "    if (i == 2) { r = p; }\n"
      "    i = i + 1;\n"
      "  }\n"
      "  return r;\n"
      "}\n"
      "x = f(5);\n"
      "print(x);\n"
      "x;\n");
  std::vector<Delivery> deliveries;
  deliveries.reserve(2);
  sc.before = [&](Context & context) {
    deliveries.emplace_back();
    deliveries.back().refuse_at = 2;
    ASSERT_EQ(gltang_execution_set_output_sink(context.execution, sink_fn, &deliveries.back()), GLTANG_OK);
  };
  Outcome plain, jit;
  expect_same(sc, &plain, &jit);
  ASSERT_FALSE(HasFailure());
  ASSERT_EQ(deliveries.size(), 2u);
  EXPECT_EQ(jit.raw, "0134") << "the refused print was taken back and the run went on";
  EXPECT_EQ(deliveries[0].bytes, "0134");
  EXPECT_EQ(deliveries[1].bytes, deliveries[0].bytes);
  EXPECT_NE(jit.result.find("Host function failed"), std::string::npos) << jit.result;
  EXPECT_NE(jit.errors.find("page:5["), std::string::npos) << "the error's origin is the print's line: " << jit.errors;
  EXPECT_EQ(jit.stats.output_calls, 6u) << "f's five, and the top level's print(x), compiled since story 2";
  EXPECT_EQ(jit.stats.deopts, 0u);
}

TEST(JitTemplates, ARawFloatPrintedRunsCompiledAndPrintsTheInterpretersText) {
  GLTANG_REQUIRE_JIT_BACKEND();
  // Compiled code never boxes (AD-27). Until spec-template-compiled story 4g the print of a raw float
  // was an exit that boxed it in the rebuild, and the interpreter printed it; now compiled code gives
  // the double to the interpreter's print of a float (its fast path here: a short text into room).
  Scenario sc = scenario("function f(n) { x = 1.5 * 2.0; i = 0; while (i < n) { i = i + 1; } print(x); print(\";\"); return i; }\nf(3);\nf(4);\n");
  Outcome plain, jit;
  expect_same(sc, &plain, &jit);
  ASSERT_FALSE(HasFailure());
  EXPECT_EQ(jit.raw, "3.;3.;");
  EXPECT_EQ(jit.stats.exits_expected, 0u) << "no call left at the print of the float";
  EXPECT_EQ(jit.stats.exits_counted, 0u);
  EXPECT_EQ(jit.stats.output_calls, 4u) << "both prints of both calls, compiled";
  EXPECT_EQ(jit.stats.raw_float_texts, 2u) << "the float was given to the print raw, once a call";
  EXPECT_EQ(jit.stats.values_boxed, 0u) << "and never boxed";
  EXPECT_EQ(jit.stats.functions_discarded, 0u);
}

namespace {

/// A host-defined type with no operation, and the native that makes one.
struct Boxes {
  GLTANG_TypeRegistry * registry = nullptr;
  const GLTANG_Type * type = nullptr;
  Boxes() {
    EXPECT_EQ(gltang_type_registry_create(&registry), GLTANG_OK);
    GLTANG_TypeDescriptor d = GLTANG_TYPE_DESCRIPTOR_INIT;
    d.header.name = "box";
    d.header.slot_count = 1;
    d.header.flags |= GRCORE_HOST_TYPE_THREAD_SAFE;
    EXPECT_EQ(gltang_type_registry_add(registry, &d, &type), GLTANG_OK);
  }
  ~Boxes() { gltang_type_registry_release(registry); }
  Boxes(const Boxes &) = delete;
  Boxes & operator=(const Boxes &) = delete;
  static bool make(GLTANG_NativeCall * call, void * user) {
    GLTANG_Handle h;
    if (gltang_handle_make_custom(call, static_cast<Boxes *>(user)->type, &h) != GLTANG_OK) {
      return false;
    }
    gltang_call_return_handle(call, h);
    return true;
  }
};

}  // namespace

TEST(JitTemplates, APrintOfAHostDefinedValueAppendsNothingAsInterpreted) {
  GLTANG_REQUIRE_JIT_BACKEND();
  Boxes boxes;
  Scenario sc = scenario("function f(v) { r = print(v); print(\"|\"); return r; }\nuse t;\nx = f(t.box());\nx;\n");
  sc.before = [&](Context & context) {
    GLTANG_Library * t = nullptr;
    ASSERT_EQ(gltang_library_create("t", &t), GLTANG_OK);
    ASSERT_EQ(gltang_library_add_native(t, "box", &Boxes::make, &boxes), GLTANG_OK);
    ASSERT_EQ(gltang_library_add_library(context.library(), t), GLTANG_OK);
    gltang_library_release(t);
    ASSERT_EQ(gltang_execution_attach_types(context.execution, boxes.registry), GLTANG_OK);
  };
  Outcome plain, jit;
  expect_same(sc, &plain, &jit);
  ASSERT_FALSE(HasFailure());
  EXPECT_EQ(jit.raw, "|");
  // The print of a host-defined value is the print helper's, from compiled code (story 10): its type's `print`,
  // which may ask for a guest call, would leave before the print to make it; this one does not ask.
  EXPECT_EQ(jit.stats.output_calls, 2u);
  EXPECT_EQ(jit.stats.custom_calls, 1u);
  EXPECT_EQ(jit.stats.deopts, 0u);
}

TEST(JitTemplates, WhereNativesCannotBeCalledAPrintStaysAnExitAndTheOutputIsTheSame) {
  GLTANG_REQUIRE_JIT_BACKEND();
  // A print of a value and of a string literal (PRINT_CONST): both stay exits.
  {
    Scenario sc = scenario("function f(n) { i = 0; while (i < n) { r = print(i); print(\",\"); i = i + 1; } return i; }\nf(5);\nf(5);\n");
    sc.natives_off = true;
    Outcome plain, jit;
    expect_same(sc, &plain, &jit);
    ASSERT_FALSE(HasFailure());
    EXPECT_EQ(jit.raw, "0,1,2,3,4,0,1,2,3,4,");
    EXPECT_EQ(jit.raw, plain.raw);
    EXPECT_EQ(jit.stats.output_calls, 0u);
    EXPECT_EQ(jit.stats.deopts, 2u) << "each call left at its first print, as before the prints were compiled";
    EXPECT_EQ(jit.stats.exits_counted, 2u);
  }
  // A template whose code clears its result before its first text: CLEAR_RESULT is a plain
  // call and compiles even here, and the text is the exit.
  {
    Scenario sc = scenario("<% while (false) { } %>text<% while (false) { } %>more", Mode::Template);
    sc.natives_off = true;
    Outcome plain, jit;
    expect_same(sc, &plain, &jit);
    ASSERT_FALSE(HasFailure());
    EXPECT_EQ(jit.raw, "textmore");
    EXPECT_EQ(jit.raw, plain.raw);
    EXPECT_EQ(jit.stats.functions_compiled, 1u);
    EXPECT_EQ(jit.stats.output_calls, 0u);
    EXPECT_GE(jit.stats.result_clears, 1u) << "the clear before the text ran compiled";
    EXPECT_EQ(jit.stats.deopts, 1u) << "the one exit is the first text";
    EXPECT_EQ(jit.stats.exits_counted, 1u);
  }
}

// ---------------------------------------------------------------------------
// The end of a statement and of a template (story 2)
// ---------------------------------------------------------------------------

namespace {

/// A library `t` whose native `fail()` answers with an error value: the one way to make an
/// error inside compiled code with no exit (a guard exit, as `1 / 0` is, would leave the
/// rest of the function to the interpreter).
bool fail_native(GLTANG_NativeCall * call, void *) {
  gltang_call_return_error(call, GLTANG_ERROR_DIVIDE_BY_ZERO);
  return true;
}

/// `t.same(v)` answers with its argument, so an error made on one line can be the value of a
/// statement on another.
bool same_native(GLTANG_NativeCall * call, void *) {
  GLTANG_Handle h;
  if (gltang_call_arg(call, 0, &h) != GLTANG_OK) {
    return false;
  }
  gltang_call_return_handle(call, h);
  return true;
}

void add_failing_library(Context & context) {
  GLTANG_Library * t = nullptr;
  ASSERT_EQ(gltang_library_create("t", &t), GLTANG_OK);
  ASSERT_EQ(gltang_library_add_native(t, "fail", &fail_native, nullptr), GLTANG_OK);
  ASSERT_EQ(gltang_library_add_native(t, "same", &same_native, nullptr), GLTANG_OK);
  ASSERT_EQ(gltang_library_add_library(context.library(), t), GLTANG_OK);
  gltang_library_release(t);
}

/// A template part, `card`, called from the script (the execution's own name is `page`) with an ample scope.
Part card(const std::string & source) {
  return Part{"card", source, 100000, GLTANG_SCOPE_EMPTY, Mode::Template};
}

/// The template's function 0, as a program-qualified word (program 1 is the first part).
constexpr uint64_t kCard0 = uint64_t{1} << 32;

/// What `after` saw of the template's function 0: its counted exits, and whether it was still compiled.
struct CardState {
  int deopts = -2;
  int compiled = -1;
};

/// expect_same, and the position each run left recorded at its end (the interpreter's last SYNC,
/// compiled code's last stored site) is the same: an error made later with no SYNC of its own
/// would take it as its origin. The error list alone cannot see a wrong position stored by
/// DISCARD or HALT's body, since an entry carries the error's own origin.
void expect_same_position(Scenario sc, Outcome * plain, Outcome * jit) {
  std::vector<uint64_t> at;
  auto inner = sc.after;
  sc.after = [&at, inner](Context & context) {
    at.push_back(gltang_vm_test_position(context.execution));
    if (inner) {
      inner(context);
    }
  };
  expect_same(sc, plain, jit);
  ASSERT_EQ(at.size(), 2u);
  EXPECT_EQ(at[0], at[1]) << "the position recorded at the end of the run";
}

std::function<void(Context &)> watch_card(std::vector<CardState> * seen) {
  return [seen](Context & context) {
    CardState st;
    st.deopts = gltang_vm_jit_test_function_deopts(context.execution, kCard0);
    st.compiled = gltang_vm_jit_test_discard(context.execution, kCard0);  // last: it lets the code go
    seen->push_back(st);
  };
}

}  // namespace

TEST(JitTemplates, AWarmTemplateOfTextAndAnExpressionIsCalledAHundredTimesWithNoExitAndIsNeverDiscarded) {
  GLTANG_REQUIRE_JIT_BACKEND();
  // The template's function 0 is text, `<%= %>` (PRINT, then SET_RESULT 1) and an assignment
  // to a top-level variable (STORE_GLOBAL, SET_RESULT 0), and ends at its HALT. Before story 2
  // each call left compiled code at a SET_RESULT, the store or the HALT, every one a counted
  // exit, and at the eighth the function was discarded and the calls ran interpreted.
  Scenario sc = scenario("use card; i = 0; while (i < 100) { print(card()); i = i + 1; }\n");
  sc.parts.push_back(card("<% x = 40 + 2; %><p><%= x %></p>\n"));
  std::vector<CardState> seen;
  sc.after = watch_card(&seen);
  Outcome plain, jit;
  expect_same(sc, &plain, &jit);
  ASSERT_FALSE(HasFailure());
  std::string expected;
  for (int i = 0; i < 100; ++i) {
    expected += "<p>42</p>\n";
  }
  EXPECT_EQ(jit.raw, expected);
  ASSERT_EQ(seen.size(), 2u);
  EXPECT_EQ(seen[1].deopts, 0) << "no exit was charged to the template's function 0";
  EXPECT_EQ(seen[1].compiled, 1) << "it was still compiled after a hundred calls";
  EXPECT_EQ(jit.stats.exits_expected, 0u);
  // Template calls from compiled code stay exits (the calls spec's decision): the script's
  // top level, entered once, leaves at its first template call and the interpreter runs the
  // rest of it. That is the run's one exit, and it is the script's.
  EXPECT_EQ(jit.stats.deopts, 1u) << "the script's first template call";
  EXPECT_EQ(jit.stats.exits_counted, 1u);
  EXPECT_EQ(jit.stats.functions_discarded, 0u);
  EXPECT_GE(jit.stats.entries, 100u) << "the template's function 0 was entered at every call";
  EXPECT_GE(jit.stats.returns, 100u) << "and every call returned at its HALT, counted as a return";
  EXPECT_GE(jit.stats.output_calls, 300u) << "its two texts and its print, each call";
}

TEST(JitTemplates, TopLevelVariablesAreStoredAndTheResultSetInCompiledCode) {
  GLTANG_REQUIRE_JIT_BACKEND();
  // A script's top level: declarations and assignments are STORE_GLOBAL, expression
  // statements SET_RESULT, and the program's result is the last one. It runs to its HALT
  // compiled.
  {
    Scenario sc = scenario("function f(a) { return a * 3; }\nn = 4; m = f(n); n + m; m;\n");
    Outcome plain, jit;
    expect_same(sc, &plain, &jit);
    ASSERT_FALSE(HasFailure());
    EXPECT_EQ(jit.result, plain.result);
    EXPECT_NE(jit.result.find("12"), std::string::npos) << jit.result;
    EXPECT_EQ(jit.stats.deopts, 0u) << "the stores, the results and the HALT made no exit";
    EXPECT_EQ(jit.stats.returns, 1u) << "the top level's HALT, a return to the interpreter (f returned to compiled code)";
    EXPECT_EQ(jit.stats.calls, 1u);
  }
  // A template's own top-level variables, read back by `<%= %>`.
  {
    Scenario sc = scenario("use card; print(card()); print(card());\n");
    sc.parts.push_back(card("<% n = 3; m = n * 2; %>[<%= n %>,<%= m %>]"));
    std::vector<CardState> seen;
    sc.after = watch_card(&seen);
    Outcome plain, jit;
    expect_same(sc, &plain, &jit);
    ASSERT_FALSE(HasFailure());
    EXPECT_EQ(jit.raw, "[3,6][3,6]");
    ASSERT_EQ(seen.size(), 2u);
    EXPECT_EQ(seen[1].deopts, 0);
    EXPECT_EQ(seen[1].compiled, 1);
  }
  // `n = items.length`: the string constant and the attribute read were exits until story 3,
  // and what followed ran in the interpreter; now both are compiled calls and the template's
  // function 0 runs to its end.
  {
    Scenario sc = scenario("use card; print(card()); print(card());\n");
    sc.parts.push_back(card("<% items = \"abc\"; n = items.length; %><%= n %>"));
    std::vector<CardState> seen;
    sc.after = watch_card(&seen);
    Outcome plain, jit;
    expect_same(sc, &plain, &jit);
    ASSERT_FALSE(HasFailure());
    EXPECT_EQ(jit.raw, "33");
    ASSERT_EQ(seen.size(), 2u);
    EXPECT_EQ(seen[1].deopts, 0) << "the constant and the attribute ran compiled";
    EXPECT_EQ(seen[1].compiled, 1);
    EXPECT_EQ(jit.stats.value_calls, 4u) << "the constant and `.length`, at each of the two calls";
  }
}

TEST(JitTemplates, AnErrorResultThatALaterStatementReplacesIsRecordedAsDiscardedFromCompiledCode) {
  GLTANG_REQUIRE_JIT_BACKEND();
  // `t.fail();` is a listed expression statement: its error is the template's result and
  // is marked lost (the compiled SET_RESULT 1). The text after it clears the result (the
  // compiled CLEAR_RESULT, story 1's carried test), which records the lost error as
  // discarded, with the template's name and the chain of calls above it.
  Scenario sc = scenario("use card; print(card());\nprint(card());\n");
  sc.parts.push_back(card("<% use t; t.fail(); %>text"));
  sc.before = add_failing_library;
  std::vector<CardState> seen;
  sc.after = watch_card(&seen);
  Outcome plain, jit;
  expect_same(sc, &plain, &jit);
  ASSERT_FALSE(HasFailure());
  EXPECT_EQ(jit.raw, "texttext");
  const std::string discarded = "card:1[page:1]" + std::to_string((int)GLTANG_ERROR_HOW_DISCARDED) + ":";
  EXPECT_NE(jit.errors.find(discarded), std::string::npos) << jit.errors;
  EXPECT_EQ(jit.errors.find(std::to_string((int)GLTANG_ERROR_HOW_TEMPLATE_RESULT) + ":"), std::string::npos)
      << "the result at the end was the text's null, not the error: " << jit.errors;
  ASSERT_EQ(seen.size(), 2u);
  EXPECT_EQ(seen[1].deopts, 0) << "the error was made, set, replaced and recorded in compiled code";
  EXPECT_GE(jit.stats.native_calls, 2u) << "fail() was called from compiled code";
}

TEST(JitTemplates, AnErrorResultThatAVariableHoldsIsNotLostAndNotRecordedAsDiscarded) {
  GLTANG_REQUIRE_JIT_BACKEND();
  // `x = t.fail();` and the bare `x;` are unlisted statements (SET_RESULT 0): the error is
  // held by a variable, so it is not marked lost, and the text's clear records nothing. A
  // compiled SET_RESULT that took every result as listed would record it (planted 166).
  for (const char * body : {"<% use t; x = t.fail(); %>text", "<% use t; x = t.fail(); x; %>text"}) {
    Scenario sc = scenario("use card; print(card());\nprint(card());\n");
    sc.parts.push_back(card(body));
    sc.before = add_failing_library;
    std::vector<CardState> seen;
    sc.after = watch_card(&seen);
    Outcome plain, jit;
    expect_same(sc, &plain, &jit);
    ASSERT_FALSE(HasFailure()) << body;
    EXPECT_EQ(jit.raw, "texttext") << body;
    EXPECT_EQ(jit.errors, plain.errors) << body;
    EXPECT_EQ(jit.errors.find(std::to_string((int)GLTANG_ERROR_HOW_DISCARDED) + ":"), std::string::npos) << body << ": " << jit.errors;
    ASSERT_EQ(seen.size(), 2u);
    EXPECT_EQ(seen[1].deopts, 0) << body << ": the statements ran compiled";
    EXPECT_EQ(seen[1].compiled, 1) << body;
  }
}

TEST(JitTemplates, AnErrorThatIsATemplatesFinalResultIsRecordedAsLostAcrossTheTemplateBoundary) {
  GLTANG_REQUIRE_JIT_BACKEND();
  // The template's last statement leaves an error as its result; the HALT returns from
  // compiled code, and `HALT`'s body, run by the interpreter after the return, records it
  // as lost across the template boundary (HOW_TEMPLATE_RESULT) with its chain.
  Scenario sc = scenario("use card;\nprint(\"[\" + card() + \"]\");\n");
  sc.parts.push_back(card("before<% use t; t.fail(); %>"));
  sc.before = add_failing_library;
  std::vector<CardState> seen;
  sc.after = watch_card(&seen);
  Outcome plain, jit;
  expect_same(sc, &plain, &jit);
  ASSERT_FALSE(HasFailure());
  EXPECT_EQ(jit.raw, "[before]");
  const std::string lost = "card:1[page:2]" + std::to_string((int)GLTANG_ERROR_HOW_TEMPLATE_RESULT) + ":";
  EXPECT_NE(jit.errors.find(lost), std::string::npos) << jit.errors;
  ASSERT_EQ(seen.size(), 2u);
  EXPECT_EQ(seen[1].deopts, 0);
  EXPECT_EQ(seen[1].compiled, 1);
}

TEST(JitTemplates, ABareStatementInAFunctionIsDiscardedInCompiledCodeAndTheFunctionIsNotDiscarded) {
  GLTANG_REQUIRE_JIT_BACKEND();
  // `print(i);` in a function ends in DISCARD; called twenty times, its loop of bare prints
  // makes no exit, so the function is not discarded at its eighth call.
  {
    Scenario sc = scenario("function f(n) { i = 0; while (i < n) { print(i); i = i + 1; } return i; }\n"
                           "k = 0; while (k < 20) { f(3); k = k + 1; }\n");
    Outcome plain, jit;
    expect_same(sc, &plain, &jit);
    ASSERT_FALSE(HasFailure());
    std::string expected;
    for (int k = 0; k < 20; ++k) {
      expected += "012";
    }
    EXPECT_EQ(jit.raw, expected);
    EXPECT_EQ(jit.stats.deopts, 0u) << "no exit at a DISCARD";
    EXPECT_EQ(jit.stats.functions_discarded, 0u);
    EXPECT_EQ(jit.stats.output_calls, 60u);
  }
  // A discarded error, made on line 3 and discarded by the bare statement on line 4: entered
  // in the error list from compiled code, with the error's own origin (line 3), and the
  // statement's position recorded as the interpreter's DISCARD records it (planted 164).
  {
    // Three calls and no loop: no poll after the last DISCARD records another position.
    Scenario sc = scenario("function g() {\n  use t;\n  e = t.fail();\n  t.same(e);\n  return 1;\n}\ng(); g(); g();\n");
    sc.before = add_failing_library;
    Outcome plain, jit;
    expect_same_position(sc, &plain, &jit);
    ASSERT_FALSE(HasFailure());
    const std::string discarded = std::to_string((int)GLTANG_ERROR_HOW_DISCARDED) + ":";
    size_t count = 0;
    for (size_t at = jit.errors.find(discarded); at != std::string::npos; at = jit.errors.find(discarded, at + 1)) {
      ++count;
    }
    EXPECT_EQ(count, 3u) << jit.errors;
    EXPECT_NE(jit.errors.find("page:3["), std::string::npos) << "each at the error's origin, the line that made it: " << jit.errors;
    EXPECT_EQ(jit.errors.find("page:4["), std::string::npos) << "not the line that discarded it: " << jit.errors;
    EXPECT_EQ(jit.stats.native_calls, 6u) << "fail() and same() were called from compiled code";
    EXPECT_EQ(jit.stats.deopts, 0u);
  }
}

TEST(JitTemplates, AScriptsTopLevelAndATemplateModeRunEndAtTheirHaltAsInterpreted) {
  GLTANG_REQUIRE_JIT_BACKEND();
  // The main activation's HALT: the run finishes, with its result, output and fuel.
  for (const char * source : {"x = 5; x + 1;\n", "print(1); return 7;\n", "while (true) { break; }\n", "print(2); x = 3;\n"}) {
    Scenario sc = scenario(source);
    Outcome plain, jit;
    expect_same(sc, &plain, &jit);
    ASSERT_FALSE(HasFailure()) << source;
    EXPECT_TRUE(jit.finished) << source;
    EXPECT_EQ(jit.fuel, plain.fuel) << source;
    EXPECT_EQ(jit.stats.deopts, 0u) << source;
    EXPECT_EQ(jit.stats.returns, 1u) << source << ": the HALT is a return";
  }
  // A Template mode run is the main activation too.
  {
    Scenario sc = scenario("head<% x = 2; %><%= x * 2 %>tail", Mode::Template);
    Outcome plain, jit;
    expect_same(sc, &plain, &jit);
    ASSERT_FALSE(HasFailure());
    EXPECT_EQ(jit.raw, "head4tail");
    EXPECT_EQ(jit.stats.deopts, 0u);
    EXPECT_EQ(jit.stats.returns, 1u);
  }
}

TEST(JitTemplates, ARawFloatStoredMadeTheResultOrDiscardedIsTheDesignedBoxExitOfThatOperation) {
  GLTANG_REQUIRE_JIT_BACKEND();
  // `1.5 * 2.0` is a raw double in compiled code. Stored in a top-level variable
  // (STORE_GLOBAL), made the statement result (SET_RESULT) or discarded (DISCARD), it is the
  // box exit at that operation, as story 1's print of one is, and the interpreter runs the
  // operation with the box. Each operation in a scenario of its own, with exact counts; the
  // loop before it keeps the function from the static decline (a function whose every path
  // ends at a box exit is not compiled at all). Planted 165 takes STORE_GLOBAL off the list.
  struct Case {
    const char * name;
    const char * source;
    const char * template_source;
    uint64_t expected, counted;
  };
  const Case cases[] = {
      // The template is entered by the interpreter at each of its two calls (the script's
      // first template call is its one exit, counted) and leaves at its store each time.
      {"STORE_GLOBAL", "use card; print(card()); print(card());\n",
       "<% i = 0; while (i < 2) { i = i + 1; } y = 1.5 * 2.0; %><%= y %>", 2, 1},
      // The top level leaves at its last statement's result, once.
      {"SET_RESULT", "i = 0; while (i < 2) { i = i + 1; } 2.5 * 2.0;\n", nullptr, 1, 0},
      // f leaves at its discarded float at each call: the first from the compiled top level
      // (the chain is rebuilt), the second from the interpreter.
      {"DISCARD", "function f() { i = 0; while (i < 2) { i = i + 1; } 1.5 * 2.0; return 1; }\nf(); f();\n", nullptr, 2, 0},
  };
  for (const Case & c : cases) {
    Scenario sc = scenario(c.source);
    if (c.template_source) {
      sc.parts.push_back(card(c.template_source));
    }
    Outcome plain, jit;
    expect_same(sc, &plain, &jit);
    ASSERT_FALSE(HasFailure()) << c.name;
    EXPECT_EQ(jit.result, plain.result) << c.name;
    EXPECT_EQ(jit.stats.exits_expected, c.expected) << c.name << ": one box exit per run of the operation";
    EXPECT_EQ(jit.stats.values_boxed, c.expected) << c.name << ": the one raw value, boxed at each";
    EXPECT_EQ(jit.stats.exits_counted, c.counted) << c.name;
    EXPECT_EQ(jit.stats.deopts, c.expected + c.counted) << c.name;
    EXPECT_EQ(jit.stats.functions_declined_expected, 0u) << c.name << ": the operation was compiled, not declined";
  }
}

TEST(JitTemplates, AFailureToBuildATemplatesOutputIsTheInterpretersAtEveryMemoryBudget) {
  GLTANG_REQUIRE_JIT_BACKEND();
  // The output string is built by HALT's body after compiled code returned: it allocates
  // (the string, its grapheme offsets and the sink's buffer), and a memory budget that runs
  // out there makes the call's value the interpreter's `Out of memory`. The template's text
  // is 100000 bytes, so printing it charges half the run's fuel and building the result the
  // other half (both are paced by bytes): an `Out of memory` after more than half the fuel
  // is a failure while the result was built. Swept from far below the run's peak to above
  // it, the tiers agree at every budget, and the sweep sees that case.
  Scenario sc = scenario("use card; a = card(); print(\"|\"); a;\n");
  sc.parts.push_back(card(std::string(100000, 'y') + "<% k = 1; %>"));
  sc.memory_reserve = 0;
  Outcome measured = run(sc, 0);
  Outcome compiled_measured = run(sc, 1);
  ASSERT_TRUE(measured.finished);
  ASSERT_TRUE(compiled_measured.finished);
  // The compiled run is one: the script's top level is entered and leaves at its template
  // call (its one counted exit), and the template's function 0 is entered and returns at its
  // HALT, so the sweep does not compare the interpreter with itself.
  EXPECT_EQ(compiled_measured.stats.entries, 2u) << "the top level and the template's function 0";
  EXPECT_EQ(compiled_measured.stats.returns, 1u) << "the template returned at its HALT";
  EXPECT_EQ(compiled_measured.stats.deopts, 1u);
  EXPECT_EQ(compiled_measured.stats.exits_counted, 1u);
  const uint64_t low = std::min(measured.memory_peak, compiled_measured.memory_peak) / 8;
  const uint64_t high = std::max(measured.memory_peak, compiled_measured.memory_peak) + 2000;
  std::set<std::string> kinds;
  bool failed_building = false;
  for (uint64_t i = 0; i < 64; ++i) {
    Scenario tight = sc;
    tight.memory_bytes = low + (high - low) * i / 63;
    Outcome plain = run(tight, 0);
    Outcome jit = run(tight, 1);
    kinds.insert(plain.key());
    EXPECT_EQ(plain.key(), jit.key()) << "memory " << tight.memory_bytes;
    EXPECT_EQ(plain.polls, jit.polls) << "memory " << tight.memory_bytes;
    failed_building = failed_building || (plain.result.find("Out of memory") != std::string::npos && plain.fuel > measured.fuel / 2 && plain.fuel < measured.fuel);
  }
  EXPECT_GE(kinds.size(), 3u) << "the sweep did not cross both of the budgets it is meant to";
  EXPECT_TRUE(failed_building) << "no budget ran out while the result was built";
}

TEST(JitTemplates, EveryFuelBudgetAcrossATemplateCallStopsAtTheSamePollOnBothTiers) {
  GLTANG_REQUIRE_JIT_BACKEND();
  // A run that stops at each budget in turn, from too little to enough: the pause (its
  // location, identity and fuel) is the same on both tiers, before, inside and after the
  // template's compiled function 0 and its HALT. The template spans four lines, and its
  // HALT is on the last, apart from its first instruction's.
  Scenario sc = scenario("use card; i = 0; while (i < 3) { print(card()); i = i + 1; }\n");
  sc.parts.push_back(card("<% x = 1;\nwhile (x < 4) {\n  x = x + 1;\n} %>[<%= x %>]\n"));
  Outcome whole = run(sc, 0);
  ASSERT_TRUE(whole.finished);
  ASSERT_GT(whole.fuel, 20u);
  {
    std::vector<CardState> seen;
    Scenario watched = sc;
    watched.after = watch_card(&seen);
    Outcome compiled = run(watched, 1);
    ASSERT_TRUE(compiled.finished);
    ASSERT_EQ(seen.size(), 1u);
    EXPECT_EQ(seen[0].deopts, 0) << "the template ran compiled to its HALT";
    EXPECT_EQ(seen[0].compiled, 1);
    EXPECT_EQ(compiled.stats.entries, 4u) << "the top level, and the template's function 0 at each of its three calls";
    EXPECT_EQ(compiled.stats.returns, 3u) << "each call returned at its HALT";
  }
  for (uint64_t fuel = 1; fuel <= whole.fuel + 1; ++fuel) {
    Scenario tight = sc;
    tight.fuel = fuel;
    Outcome plain = run(tight, 0);
    Outcome jit = run(tight, 1);
    ASSERT_EQ(plain.key(), jit.key()) << "fuel " << fuel;
    ASSERT_EQ(plain.polls, jit.polls) << "fuel " << fuel;
  }
}

TEST(JitTemplates, HaltsBodyRecordsTheHaltsPositionAfterACompiledReturn) {
  GLTANG_REQUIRE_JIT_BACKEND();
  // A template call's HALT records where it is before its body runs (the interpreter's
  // SYNC), and a compiled HALT passes that index in its halted word. Nothing after the
  // call records another position here (the script's top level stores a result and halts),
  // so the position the run ends with is the template HALT's, on both tiers (planted 167).
  Scenario sc = scenario("use card;\nx = card();\n");
  sc.parts.push_back(card("<% a = 1;\nb = a + 1;\n%>[<%= b %>]\n"));
  std::vector<CardState> seen;
  sc.after = watch_card(&seen);
  Outcome plain, jit;
  expect_same_position(sc, &plain, &jit);
  ASSERT_FALSE(HasFailure());
  ASSERT_EQ(seen.size(), 2u);
  EXPECT_EQ(seen[1].deopts, 0);
  EXPECT_EQ(jit.stats.returns, 1u) << "the template returned at its HALT";
}

TEST(JitTemplates, TheTopLevelExitTheOtherSuitesPutFirstStillLeavesOnceAndCounts) {
  GLTANG_REQUIRE_JIT_BACKEND();
  // kTopLevelLeaves (jit_harness.h) alone: the top level leaves compiled code once, a counted
  // exit charged to function 0, and then ends in the interpreter. It is not free: it adds its own
  // fuel and polls (the literal's and the store's), on both tiers alike, which the suites that use
  // it count as before. (It was a loop over an empty array, which declared a global, until story 10
  // of spec-tang-host-extensibility compiled iteration.)
  Scenario sc = scenario(kTopLevelLeaves);
  int main_deopts = -2;
  sc.after = [&main_deopts](Context & context) { main_deopts = gltang_vm_jit_test_function_deopts(context.execution, 0); };
  Outcome plain, jit;
  expect_same(sc, &plain, &jit);
  ASSERT_FALSE(HasFailure());
  EXPECT_EQ(jit.stats.entries, 1u);
  EXPECT_EQ(jit.stats.deopts, 1u);
  EXPECT_EQ(jit.stats.exits_counted, 1u);
  EXPECT_EQ(jit.stats.exits_expected, 0u);
  EXPECT_EQ(jit.stats.returns, 0u) << "the HALT ran in the interpreter";
  EXPECT_EQ(main_deopts, 1) << "the exit is charged to function 0";
}

// ---------------------------------------------------------------------------
// The value operations (story 3)
// ---------------------------------------------------------------------------

namespace {

/// `t.items(n)`: an array of n maps, each `{name: "<item k>" (tagged HTML), row: [k, "r<k>"]}`,
/// made by the host, so that a template reads maps and arrays with no `MAP` or `ARRAY` of its own
/// (those were story 4's, and an exit until then; the story 3 counts below are kept so).
bool items_native(GLTANG_NativeCall * call, void *) {
  GLTANG_Handle count;
  if (gltang_call_arg(call, 0, &count) != GLTANG_OK) {
    return false;
  }
  const int64_t n = gltang_handle_integer(call, count);
  GLTANG_Handle array;
  if (gltang_handle_make_array(call, static_cast<size_t>(n), &array) != GLTANG_OK) {
    return false;
  }
  for (int64_t k = 0; k < n; ++k) {
    if (gltang_handle_push_frame(call) != GLTANG_OK) {
      return false;
    }
    const std::string name = "<item " + std::to_string(k) + ">";
    const std::string cell = "r" + std::to_string(k);
    GLTANG_Handle map, text, row, number, second;
    bool ok = gltang_handle_make_map(call, 2, &map) == GLTANG_OK
        && gltang_handle_make_string(call, name.data(), name.size(), GLTANG_UNICODE_STRING_TYPE_HTML, &text) == GLTANG_OK
        && gltang_handle_map_set(call, map, "name", 4, GLTANG_UNICODE_STRING_TYPE_TRUSTED, text) == GLTANG_OK
        && gltang_handle_make_array(call, 2, &row) == GLTANG_OK
        && gltang_handle_make_integer(call, k, &number) == GLTANG_OK
        && gltang_handle_array_push(call, row, number) == GLTANG_OK
        && gltang_handle_make_string(call, cell.data(), cell.size(), GLTANG_UNICODE_STRING_TYPE_TRUSTED, &second) == GLTANG_OK
        && gltang_handle_array_push(call, row, second) == GLTANG_OK
        && gltang_handle_map_set(call, map, "row", 3, GLTANG_UNICODE_STRING_TYPE_TRUSTED, row) == GLTANG_OK
        && gltang_handle_array_push(call, array, map) == GLTANG_OK;
    if (gltang_handle_pop_frame(call) != GLTANG_OK || !ok) {
      return false;
    }
  }
  gltang_call_return_handle(call, array);
  return true;
}

void add_items_library(Context & context) {
  GLTANG_Library * t = nullptr;
  ASSERT_EQ(gltang_library_create("t", &t), GLTANG_OK);
  ASSERT_EQ(gltang_library_add_native(t, "items", &items_native, nullptr), GLTANG_OK);
  ASSERT_EQ(gltang_library_add_library(context.library(), t), GLTANG_OK);
  gltang_library_release(t);
}

/// The template the spec is about: text, `<%= item.name %>` (a map's attribute), `<%= row[0] %>`
/// (an array's element) and a concatenation, in a loop over the host's items.
const char * const kItemsTemplate =
    "<% use t; items = t.items(5); n = items.size; i = 0; while (i < n) { item = items[i]; row = item.row; %>"
    "<li><%= item.name %>|<%= row[0] %>|<%= \"<b>\" + row[1] + \"</b>\" %></li>\n<% i += 1; } %>";

}  // namespace

TEST(JitTemplates, ATemplateOfAttributesElementsAndConcatenationsIsCalledManyTimesWithNoExitAndIsNeverDiscarded) {
  GLTANG_REQUIRE_JIT_BACKEND();
  // Before story 3 each call left compiled code at its first string constant, attribute,
  // index or concatenation, and at the eighth call the function was discarded.
  Scenario sc = scenario("use card; i = 0; while (i < 40) { print(card()); i = i + 1; }\n");
  sc.parts.push_back(card(kItemsTemplate));
  sc.before = add_items_library;
  std::vector<CardState> seen;
  sc.after = watch_card(&seen);
  Outcome plain, jit;
  expect_same(sc, &plain, &jit);
  ASSERT_FALSE(HasFailure());
  EXPECT_NE(jit.raw.find("<li><item 3>|3|<b>r3</b></li>"), std::string::npos) << jit.raw.substr(0, 200);
  EXPECT_NE(jit.rendered.find("&lt;item 3&gt;"), std::string::npos) << "the name keeps its tag: " << jit.rendered.substr(0, 200);
  ASSERT_EQ(seen.size(), 2u);
  EXPECT_EQ(seen[1].deopts, 0) << "no exit was charged to the template's function 0";
  EXPECT_EQ(seen[1].compiled, 1) << "it was still compiled after forty calls";
  EXPECT_EQ(jit.stats.functions_discarded, 0u);
  EXPECT_EQ(jit.stats.deopts, 1u) << "the one exit is the script's first template call";
  EXPECT_EQ(jit.stats.exits_counted, 1u);
  // Each call: `.size`, and five times `items[i]`, `.row`, `.name`, `row[0]`, `row[1]`, and the
  // two string constants and two `+` of the concatenation: 1 + 5 * 9.
  EXPECT_EQ(jit.stats.value_calls, 40u * (1u + 5u * 9u));
  EXPECT_EQ(plain.stats.value_calls, 0u);
}

TEST(JitTemplates, AConcatenationInALoopRunsCompiledWithTheInterpretersOutputAndFuel) {
  GLTANG_REQUIRE_JIT_BACKEND();
  // Strings, a string and an integer (converted as printing it would), and arrays.
  Scenario sc = scenario(
      "function f(n) { s = \"\"; i = 0; while (i < n) { s = s + \"<li>\" + i + \"</li>\"; i = i + 1; } return s; }\n"
      "function g(x, y) { return x + y; }\n"
      "use t; a = t.items(2); b = g(a, a); x = f(30); print(x); print(f(3)); print(b.size); print(g(\"n=\", 3.5));\n");
  sc.before = add_items_library;
  Outcome plain, jit;
  expect_same(sc, &plain, &jit);
  ASSERT_FALSE(HasFailure());
  EXPECT_NE(jit.raw.find("<li>29</li><li>0</li><li>1</li><li>2</li>4n=3.5"), std::string::npos) << jit.raw;
  EXPECT_EQ(jit.stats.deopts, 0u) << "no concatenation left compiled code";
  // f's calls: its "" once and, at each of the 33 iterations, its two constants and three `+`
  // (5 * 33 + 2); g's two `+`. The top level runs interpreted: it is statically declined, since its
  // one end is the box exit of the raw 3.5 passed to g, so its constants and `.size` are not here.
  EXPECT_EQ(jit.stats.value_calls, 5u * 33u + 2u + 2u);
  EXPECT_EQ(jit.stats.functions_declined_expected, 1u) << "the top level";
  EXPECT_EQ(jit.fuel, plain.fuel);
}

TEST(JitTemplates, ALongConcatenationAndALongSlicePollAsOftenAndAScopeThatRunsOutInsideOneStopsAtTheSamePoll) {
  GLTANG_REQUIRE_JIT_BACKEND();
  // 20480 bytes, then a concatenation of 40961, slices of a string (by a step, reversed) and of an
  // array, a retag and a render of the 20480 bytes, and the index of one grapheme of 6001 bytes (a
  // base and three thousand combining marks), each past the pacing interval, inside compiled
  // functions: every poll inside them is compared with its identity (the frame header's, which the
  // helpers and the interpreter each stand at the operation), the position each run ends with is
  // compared, and the pacing polls are counted by native.
  {
    std::string grapheme = "e";
    for (int k = 0; k < 3000; ++k) {
      grapheme += "\xcc\x81";  // U+0301, combining acute accent
    }
    Scenario sc = scenario(
        "function cat(s) { r = s + \"|\" + s; return r; }\n"
        "function sl(s, a) { b = s[::-1]; c = s[1:20000:3]; d = a[::2]; return b.length + c.length + d.size; }\n"
        "function tag(s) { h = s.html; r = h.render; return h.length + r.length; }\n"
        "function ix(g) { c = g[0]; return c.byte_length + g.length; }\n"
        "s = \"0123456789\"; for (k = 0; k < 11; k += 1) { s = s + s; }\n"
        "g = \"" + grapheme + "\";\n"
        "use t; a = t.items(1)[0].row * 3000;\n"
        "x = cat(s); print(x.length); y = sl(s, a); print(y); print(\",\"); print(tag(s)); print(\",\"); print(ix(g));\n");
    sc.before = add_items_library;
    std::vector<uint64_t> concat, string_slice, array_slice, retag, render, substring;
    sc.after = [&](Context & context) {
      concat.push_back(native_polls(context, "STRING_CONCAT"));
      string_slice.push_back(native_polls(context, "STRING_SLICE"));
      array_slice.push_back(native_polls(context, "ARRAY_SLICE"));
      retag.push_back(native_polls(context, "STRING_RETAG"));
      render.push_back(native_polls(context, "STRING_RENDER"));
      substring.push_back(native_polls(context, "STRING_SUBSTRING"));
    };
    Outcome plain, jit;
    expect_same_position(sc, &plain, &jit);
    ASSERT_FALSE(HasFailure());
    EXPECT_EQ(jit.raw, "40961" + std::to_string(20480 + 6667 + 3000) + "," + std::to_string(2 * 20480) + "," + std::to_string(6001 + 1));
    ASSERT_EQ(concat.size(), 2u);
    EXPECT_EQ(concat[0], concat[1]);
    EXPECT_EQ(string_slice[0], string_slice[1]);
    EXPECT_EQ(array_slice[0], array_slice[1]);
    EXPECT_EQ(retag[0], retag[1]);
    EXPECT_EQ(render[0], render[1]);
    EXPECT_EQ(substring[0], substring[1]);
    EXPECT_GE(concat[1], 10u);
    EXPECT_GE(string_slice[1], 10u);
    EXPECT_GE(array_slice[1], 1u);
    EXPECT_GE(retag[1], 1u) << "the retag polled inside its compiled call";
    EXPECT_GE(render[1], 1u) << "the render polled inside its compiled call";
    EXPECT_GE(substring[1], 1u) << "the index of the long grapheme polled inside its compiled call";
    EXPECT_EQ(jit.stats.functions_discarded, 0u);
    // The array repeat (`* 3000`, an array operand of `*`) is the interpreter's `*` called from
    // compiled code: nothing leaves.
    EXPECT_EQ(jit.stats.deopts, 0u);
  }
  // A template whose scope runs out inside one of its long concatenations: the helper reports
  // the unwind, compiled code leaves through the chain deopt, and the run goes on as interpreted.
  {
    Scenario sc = scenario("use big; print(\"[\"); r = big(); print(\"]\"); print(r);\n");
    sc.parts.push_back(Part{"big", "<% s = \"0123456789\"; k = 0; while (k < 13) { s = s + s; k += 1; } %><%= s.length %>", 400,
        GLTANG_SCOPE_EMPTY, Mode::Template});
    Outcome plain, jit;
    expect_same(sc, &plain, &jit);
    ASSERT_FALSE(HasFailure());
    EXPECT_EQ(jit.raw.substr(0, 2), "[]") << jit.raw;
    EXPECT_NE(jit.errors.find(std::to_string((int)GLTANG_ERROR_HOW_SCOPE_LIMIT) + ":"), std::string::npos) << jit.errors;
    EXPECT_EQ(jit.stats.native_status_unwinds, 1u) << "the unwind left compiled code from inside the concatenation";
  }
}

TEST(JitTemplates, APollInsideALongOperationReportsThatOperationsOwnPositionInCompiledCode) {
  GLTANG_REQUIRE_JIT_BACKEND();
  // The compiled tier on its own (the interpreter's is the test of the same name outside the JIT
  // arm, which runs in both arms): every long operation runs compiled, and every poll inside one
  // names its line, which holds no other operation that polls.
  GLTANG_JitStats stats = {};
  expect_polls_at_their_operations(1, &stats);
  EXPECT_EQ(stats.deopts, 0u) << "every operation ran compiled";
  EXPECT_GE(stats.value_calls, 8u);
  EXPECT_GE(stats.output_calls, 1u);
}

TEST(JitTemplates, AStringsIndexAndSliceAreTheInterpretersGraphemesInCompiledCode) {
  GLTANG_REQUIRE_JIT_BACKEND();
  Scenario sc = scenario(
      "function g(s) { a = s[1]; b = s[1:7]; c = s[::-1]; d = s[-1]; e = s[2:]; return a + \"|\" + b + \"|\" + c + \"|\" + d + \"|\" + e; }\n"
      "s = \"h\xc3\xa9llo\xf0\x9f\x91\x8d\xf0\x9f\x8f\xbdw\xc3\xb6rld\"; print(g(s)); print(\";\"); print(g(s));\n");
  Outcome plain, jit;
  expect_same(sc, &plain, &jit);
  ASSERT_FALSE(HasFailure());
  EXPECT_EQ(jit.raw, plain.raw);
  EXPECT_NE(jit.raw.find("\xc3\xa9|\xc3\xa9llo\xf0\x9f\x91\x8d\xf0\x9f\x8f\xbdw|"), std::string::npos) << "the emoji and its modifier are one grapheme: " << jit.raw;
  EXPECT_EQ(jit.stats.deopts, 0u);
}

TEST(JitTemplates, ARetagAndARenderInCompiledCodeKeepTheInterpretersSegmentsAndTags) {
  GLTANG_REQUIRE_JIT_BACKEND();
  Scenario sc = scenario(
      "function h(s) { x = s.html; y = (x + \"<i>\").render; z = s.html_attribute + s.percent + s.javascript + s.raw; return x + \"/\" + y + \"/\" + z + \"/\" + x.byte_length; }\n"
      "print(h(\"<b>&\")); print(h(\"q\\\"r\"));\n");
  Outcome plain, jit;
  expect_same(sc, &plain, &jit);
  ASSERT_FALSE(HasFailure());
  EXPECT_EQ(jit.rendered, plain.rendered);
  EXPECT_NE(jit.rendered.find("&lt;b&gt;&amp;"), std::string::npos) << jit.rendered;
  EXPECT_EQ(jit.stats.deopts, 0u);
  // Each call of h: `.html`, `.render`, the four retags of z, `.byte_length` (7 attributes), the
  // constant "<i>" and three "/" (4 constants), and 1 + 3 + 6 `+` (10): 21. The top level's two
  // string constants: 2.
  EXPECT_EQ(jit.stats.value_calls, 2u * 21u + 2u);
}

TEST(JitTemplates, ValueOperationErrorsAreTheInterpretersWithTheirOrigins) {
  GLTANG_REQUIRE_JIT_BACKEND();
  // Each on a line of its own, so each error's origin names it: `null + "x"`, an array indexed
  // by a string, an integer indexed, an index past the end (null, no error), a slice of an
  // integer and a slice by a string, an attribute a string does not have.
  Scenario sc = scenario(
      "function f(a, s) {\n"
      "  e1 = null + s;\n"
      "  e2 = a[s];\n"
      "  e3 = 5[0];\n"
      "  e4 = a[5];\n"
      "  e5 = 5[1:2];\n"
      "  e6 = s[s:];\n"
      "  e7 = s.nothing;\n"
      "  print(e1); print(e2); print(e3); print(e4); print(e5); print(e6); print(e7);\n"
      "  return 1;\n"
      "}\n"
      "use t; a = t.items(2); f(a, \"x\"); f(a, \"y\");\n");
  sc.before = add_items_library;
  Outcome plain, jit;
  expect_same(sc, &plain, &jit);
  ASSERT_FALSE(HasFailure());
  EXPECT_EQ(jit.errors, plain.errors);
  for (const char * text : {"Not supported", "Invalid index", "Not implemented"}) {
    EXPECT_NE(jit.errors.find(text), std::string::npos) << text << ": " << jit.errors;
  }
  for (int line = 2; line <= 8; ++line) {
    if (line == 5) {
      continue;  // a[5] is null
    }
    EXPECT_NE(jit.errors.find("page:" + std::to_string(line) + "["), std::string::npos) << "line " << line << ": " << jit.errors;
  }
  EXPECT_EQ(jit.stats.deopts, 0u) << "every error was made by the interpreter's own operation, called from compiled code";
}

TEST(JitTemplates, AHostDefinedOperandOfAValueOperationGoesToItsTypeThroughTheHelper) {
  GLTANG_REQUIRE_JIT_BACKEND();
  // A host type's operation is a host callback (an activation record, a handle scope, `in_host`,
  // and possible re-entry), which the operation's helper runs from compiled code, as the
  // interpreter's operation runs it (spec-tang-host-extensibility story 10; a type with no
  // operations: the interpreter's answer). Nothing leaves: f is charged no exit.
  Boxes boxes;
  struct Case {
    const char * name;
    const char * body;
    uint64_t constants;  // the calls of the string constant helper before the operation
  };
  const Case cases[] = {
      {"attribute", "return m.amount;", 0},
      {"index", "return m[0];", 0},
      {"slice", "return m[1:2];", 0},
      {"left of +", "return m + 1;", 0},
      {"right of +", "return \"x\" + m;", 3},
  };
  for (const Case & c : cases) {
    Scenario sc = scenario(std::string(kTopLevelLeaves) + "function f(m) { " + c.body + " }\nuse t; b = t.box(); f(b); f(b); f(b);\n");
    sc.before = [&](Context & context) {
      GLTANG_Library * t = nullptr;
      ASSERT_EQ(gltang_library_create("t", &t), GLTANG_OK);
      ASSERT_EQ(gltang_library_add_native(t, "box", &Boxes::make, &boxes), GLTANG_OK);
      ASSERT_EQ(gltang_library_add_library(context.library(), t), GLTANG_OK);
      gltang_library_release(t);
      ASSERT_EQ(gltang_execution_attach_types(context.execution, boxes.registry), GLTANG_OK);
    };
    int f_deopts = -2;
    sc.after = [&f_deopts](Context & context) { f_deopts = gltang_vm_jit_test_function_deopts(context.execution, 1); };
    Outcome plain, jit;
    expect_same(sc, &plain, &jit);
    ASSERT_FALSE(HasFailure()) << c.name;
    EXPECT_EQ(jit.result, plain.result) << c.name;
    EXPECT_EQ(f_deopts, 0) << c.name << ": f is charged no exit";
    EXPECT_EQ(jit.stats.exits_counted, 1u) << c.name << ": the top level's only";
    EXPECT_EQ(jit.stats.native_exits_stack, 0u) << c.name << ": not taken for a refused native call";
    // kTopLevelLeaves' empty array is a compiled literal since story 4 (one value call); its loop is the exit.
    EXPECT_EQ(jit.stats.value_calls, 1u + c.constants + 3u) << c.name << ": the operation's helper, once in each call";
    EXPECT_EQ(jit.stats.custom_calls, 3u) << c.name << ": each given the host-defined value";
  }
}

TEST(JitTemplates, ARawFloatBesideAStringIsCompiledWhereTheStringIsEvidentAndAGuardWhereItIsNot) {
  GLTANG_REQUIRE_JIT_BACKEND();
  // `"x" + f` with f raw is a concatenation, which converts the float to text. Until
  // spec-template-compiled story 4g it was the designed box exit; now it is the interpreter's
  // concatenation given the double, with no exit, and so is a string from a variable whose every
  // store is a string constant. A string the compiler has no evidence of beside a raw float (a
  // concatenation's value stored in a variable, here) is still float arithmetic in compiled code,
  // whose unbox of the string is a real guard exit, unless the sum is printed at once (the tests of
  // story 4g below). An index or a slice by a raw float is the designed box exit. The loop keeps
  // each function from the static decline.
  struct Case {
    const char * name;
    const char * body;
    uint64_t expected, counted;
  };
  const Case cases[] = {
      {"a string constant on the left", "x = 1.5 * 2.0; return \"x\" + x;", 0, 0},
      {"a string constant on the right", "x = 1.5 * 2.0; return x + \"x\";", 0, 0},
      {"a string from a variable", "t = \"x\"; x = 1.5 * 2.0; return t + x;", 0, 0},
      // `label + f`, the label a concatenation stored in a variable: a store of no string constant,
      // so no evidence, and the `+` is float arithmetic whose unbox of the label is the counted guard
      // exit (design.md, raw floats).
      {"label + f", "label = \"n=\" + i; x = 1.5 * 2.0; return label + x;", 0, 2},
      {"an index by a raw float", "t = \"abc\"; x = 0.5 * 2.0; return t[x];", 2, 0},
      {"a slice by a raw float", "t = \"abc\"; x = 0.5 * 2.0; return t[x:];", 2, 0},
  };
  for (const Case & c : cases) {
    Scenario sc = scenario(std::string("function f() { i = 0; while (i < 2) { i = i + 1; } ") + c.body + " }\nprint(f()); print(\";\"); print(f());\n");
    Outcome plain, jit;
    expect_same(sc, &plain, &jit);
    ASSERT_FALSE(HasFailure()) << c.name;
    EXPECT_EQ(jit.raw, plain.raw) << c.name;
    EXPECT_EQ(jit.stats.exits_expected, c.expected) << c.name;
    EXPECT_EQ(jit.stats.exits_counted, c.counted) << c.name;
    EXPECT_EQ(jit.stats.functions_declined_expected, 0u) << c.name;
  }
}

TEST(JitTemplates, ANumberOperatorTheInterpreterRunsSlowAndCompiledCodeInlineLeavesThePollIdentityAlone) {
  GLTANG_REQUIRE_JIT_BACKEND();
  // The interpreter runs `*` (and `/`, `%`, float arithmetic) through gltang_vm_op_binary;
  // compiled code computes it inline and does not stand its frame there. A poll that reads the
  // frame's identity without setting it (the memory budget refusing the string constant's
  // allocation, made by a call that stands nowhere) must read the same on both tiers. Story 3 kept the
  // interpreter from standing at an operator of two numbers (gltang_vm_binary_may_pace) because a
  // stand then outlived its operation; since story 4b a stand lasts only the operation's call and
  // writes nothing unless a poll happens inside it, so that defect (planted 178) is retired. What this
  // states now holds by construction (such an operator stands nowhere, and any stand ends with its
  // operation); the ending is guarded by the sweep after a short standing operation and by the scope
  // that runs out inside an attribute's name (planted 202 to 204), and this sweep has no planted
  // defect of its own. Swept over memory budgets from below the run's need to above it.
  Scenario sc = scenario("x = 7; y = x * 3; w = x / 2 + x % 3; s = \"abcdefghijklmnopqrstuvwxyz0123456789\"; print(s); print(y + w);\n");
  sc.memory_reserve = 0;
  Outcome measured = run(sc, 0);
  ASSERT_TRUE(measured.finished);
  Outcome compiled = run(sc, 1);
  EXPECT_EQ(compiled.stats.deopts, 0u);
  EXPECT_EQ(compiled.stats.value_calls, 1u) << "the string constant, made in compiled code";
  std::set<std::string> kinds;
  size_t refused_polls = 0;
  for (uint64_t budget = sweep_floor(sc, measured.memory_peak / 2); budget <= measured.memory_peak + 64; budget += 8) {
    Scenario tight = sc;
    tight.memory_bytes = budget;
    Outcome plain, jit;
    expect_same(tight, &plain, &jit);
    ASSERT_FALSE(HasFailure()) << "memory " << budget;
    kinds.insert(plain.key());
    refused_polls += plain.polls > measured.polls ? 1u : 0u;
  }
  EXPECT_GE(kinds.size(), 2u) << "the sweep crossed the budget the constant needs";
  EXPECT_GE(refused_polls, 1u) << "some budget made the refusal poll, whose identity was compared";
}

TEST(JitTemplates, AStandingOperationThatDidNotPollLeavesNoIdentityForALaterRefusedAllocation) {
  GLTANG_REQUIRE_JIT_BACKEND();
  // An operation that may poll partway stands only while its own call runs (story 4b): a short
  // one, which does not poll, must leave the frame's identity as it found it on both tiers. Each
  // program puts such an operation (a short index, slice, cast to string, copying ADOPT, retag and
  // render) before a string constant whose allocation the memory budget refuses, made by a call
  // that stands nowhere, and the refusal's poll reads the frame's identity without writing it. A
  // stand left set after its operation (a missing clear, on either tier) would make that poll write
  // the constant's position, which the other tier does not. Swept over memory budgets from below
  // each run's need to above it.
  const std::string constant = "t = \"abcdefghijklmnopqrstuvwxyz0123456789\"; print(t); ";
  const std::vector<std::string> programs = {
      "s = \"abcdef\"; c = s[1]; " + constant + "print(c);\n",
      "s = \"abcdef\"; c = s[1:3]; " + constant + "print(c);\n",
      "a = [1, 2]; c = a as string; " + constant + "print(c);\n",
      "a = [1, 2]; m = [a]; " + constant + "print(m.size);\n",
      "s = \"abcdef\"; c = s.html; " + constant + "print(c);\n",
      "s = \"abcdef\"; c = s.render; " + constant + "print(c);\n",
  };
  for (const std::string & source : programs) {
    Scenario sc = scenario(source);
    sc.memory_reserve = 0;
    Outcome measured = run(sc, 0);
    ASSERT_TRUE(measured.finished) << source;
    Outcome compiled = run(sc, 1);
    EXPECT_EQ(compiled.stats.deopts, 0u) << source;
    EXPECT_GE(compiled.stats.value_calls, 2u) << source << ": the standing operation and the constant, compiled";
    std::set<std::string> kinds;
    size_t refused_polls = 0;
    for (uint64_t budget = sweep_floor(sc, measured.memory_peak / 2); budget <= measured.memory_peak + 64; budget += 8) {
      Scenario tight = sc;
      tight.memory_bytes = budget;
      Outcome plain, jit;
      expect_same(tight, &plain, &jit);
      ASSERT_FALSE(HasFailure()) << source << "memory " << budget;
      kinds.insert(plain.key());
      refused_polls += plain.polls > measured.polls ? 1u : 0u;
    }
    EXPECT_GE(kinds.size(), 2u) << source << ": the sweep crossed the budget the constant needs";
    EXPECT_GE(refused_polls, 1u) << source << ": some budget made the refusal poll, whose identity was compared";
  }
}

TEST(JitTemplates, AScopeThatRunsOutInsideAStandingOperationLeavesNoStandForTheCaller) {
  GLTANG_REQUIRE_JIT_BACKEND();
  // A template with a scope of one unit of fuel, which it has spent by its first poll after its
  // entry, swept over memory budgets: at some of them the memory budget refuses the name of an
  // attribute (the attribute stands while its name is made, so that refusal's poll is inside it),
  // the scope has run out at that poll, the call unwinds from inside the attribute and the caller
  // goes on. The poll that stops the scope writes the attribute's identity and so ends its stand,
  // on both tiers (the interpreter's `unwound` has no clear of its own for that reason). A stand
  // left set would make the caller's next runtime poll outside a standing operation write the
  // caller's identity at that operation: here the refusal of the caller's long constant, made by
  // the interpreter on both tiers (compiled code left the caller at the template call), where the
  // frame's identity is the call's.
  Scenario sc = scenario("use t; r = t(); u = \"" + std::string(8000, 'u') + "\"; print(r); print(u.length);\n");
  // The attribute's name is long (an attribute a string does not have: its value is an error), so
  // the heap allocates it alone, and some memory budget refuses it and nothing before it.
  const std::string name(4000, 'n');
  sc.parts.push_back(Part{"t", "<% s = \"abcdef\"; c = s." + name + "; %><%= c %>", 1, GLTANG_SCOPE_EMPTY, Mode::Template});
  sc.memory_reserve = 0;
  Outcome measured = run(sc, 0);
  ASSERT_TRUE(measured.finished);
  std::set<std::string> kinds;
  size_t scope_stops = 0;
  for (uint64_t budget = sweep_floor(sc, measured.memory_peak / 2); budget <= measured.memory_peak + 64; budget += 8) {
    Scenario tight = sc;
    tight.memory_bytes = budget;
    Outcome plain, jit;
    expect_same(tight, &plain, &jit);
    ASSERT_FALSE(HasFailure()) << "memory " << budget;
    kinds.insert(plain.key());
    scope_stops += plain.errors.find(std::to_string((int)GLTANG_ERROR_HOW_SCOPE_LIMIT) + ":") != std::string::npos ? 1u : 0u;
  }
  EXPECT_GE(kinds.size(), 3u) << "the sweep crossed the template's allocations and the caller's";
  EXPECT_GE(scope_stops, 1u) << "some budget stopped the template's scope at a refusal inside it";
}

TEST(JitTemplates, WhereNativesCannotBeCalledTheValueOperationsStayExitsAndTheOutputIsTheSame) {
  GLTANG_REQUIRE_JIT_BACKEND();
  Scenario sc = scenario("function f(s, n) { r = 0; i = 0; while (i < n) { r = r + (s + s)[1:3].length + s[0].length; i = i + 1; } return r; }\nx = f(\"ab\", 3); x;\n");
  sc.natives_off = true;
  Outcome plain, jit;
  expect_same(sc, &plain, &jit);
  ASSERT_FALSE(HasFailure());
  EXPECT_EQ(jit.result, plain.result);
  EXPECT_EQ(jit.stats.value_calls, 0u);
  EXPECT_GE(jit.stats.deopts, 1u) << "a value operation left compiled code";
}

// ---------------------------------------------------------------------------
// The value-building operations (story 4)
// ---------------------------------------------------------------------------

TEST(JitTemplates, ATemplateOfCastsLiteralsAndStoredContainersIsCalledManyTimesWithNoExitAndIsNeverDiscarded) {
  GLTANG_REQUIRE_JIT_BACKEND();
  // Before story 4 each call left compiled code at its first cast to bool or to string, literal or
  // ADOPT, and at the eighth call the function was discarded. `"12" as int` is the interpreter's cast
  // called from compiled code (a string is not a small integer), `3.9 as int` is folded, the rest are
  // calls. `[name, row]` stores `row`, a variable holding an array: ADOPT copies it (of `name`, a
  // string, ADOPT does nothing and calls nothing). The map literal names `k` twice: the last wins.
  Scenario sc = scenario("use card; i = 0; while (i < 30) { print(card()); i = i + 1; }\n");
  sc.parts.push_back(card(
      "<% name = \"n\"; row = [1, 2]; pair = [name, row]; m = {k: name, v: 2, k: \"last\"}; %>"
      "<%= \"12\" as int %>|<%= 3.9 as int %>|<%= 5 as string %>|<%= 1 as bool %>|<%= pair %>|<%= m.k %>|<%= [name, \"c\", 3] %>\n"));
  std::vector<CardState> seen;
  sc.after = watch_card(&seen);
  Outcome plain, jit;
  expect_same(sc, &plain, &jit);
  ASSERT_FALSE(HasFailure());
  EXPECT_EQ(jit.raw, plain.raw);
  EXPECT_NE(jit.raw.find("12|3|5|true|"), std::string::npos) << jit.raw.substr(0, 200);
  EXPECT_NE(jit.raw.find("|[n, [1, 2]]|last|[n, c, 3]"), std::string::npos) << "the last `k` wins: " << jit.raw.substr(0, 200);
  ASSERT_EQ(seen.size(), 2u);
  EXPECT_EQ(seen[1].deopts, 0) << "no exit was charged to the template's function 0";
  EXPECT_EQ(seen[1].compiled, 1) << "it was still compiled after thirty calls";
  EXPECT_EQ(jit.stats.functions_discarded, 0u);
  EXPECT_EQ(jit.stats.deopts, 1u) << "the one exit is the script's first template call";
  // Each call: the string constants "n", "k", "v", "k", "last", "12" and "c" (7); the literals [1, 2],
  // [name, row], the map and [name, "c", 3] (4); the ADOPT of row (1); the casts of "12" to int, of 5
  // to string and of 1 to bool (3; 3.9 as int is folded); `m.k` (1): 16.
  EXPECT_EQ(jit.stats.value_calls, 30u * 16u);
  EXPECT_EQ(plain.stats.value_calls, 0u);
}

TEST(JitTemplates, ACastToStringOfALargeArrayPollsAsOftenAtTheSameFramesAndADeepOneIsTheRecursionLimit) {
  GLTANG_REQUIRE_JIT_BACKEND();
  // An array of three thousand strings rendered by `as string` paces by the bytes it renders: the
  // polls inside the compiled cast are compared one by one with their identity (both tiers stand at
  // the CAST), and their count by native. Nesting an array in itself past the value-depth limit
  // (`a = [a]`: the stored `a` is copied by ADOPT, in compiled code) is the interpreter's
  // `Recursion limit` error, which the cast to string then renders, in both tiers.
  //
  // Scaled under heavy instruments (torture, verify, relocation, a moving stack, Valgrind: a
  // collection and a full verify at every allocation), where the plain sizes took 537 s under
  // torture and verify and 1.8 h under relocation: the first array is built by doubling to 2048
  // strings rather than by 3000 appends (quadratic allocations), the copied array has 2047
  // elements rather than 8191, and each still renders or copies past the pacing interval more than
  // twice (`paced >= 2` below). The deep array is skipped there: building one past the depth limit
  // copies the whole chain at every level (a container stored into a literal is copied, ADOPT), so
  // its allocations are quadratic in the 2048 levels it needs, and no smaller nesting reaches the
  // limit. The plain run, and the JIT-threshold arm, keep every block at its full size.
  const bool heavy = tt::heavy_instruments();
  {
    Scenario sc = scenario(heavy
        ? "function big(n) { a = [\"item\"]; i = 0; while (i < n) { a = a + a; i = i + 1; } return a; }\n"
          "function show(a) { s = a as string; return s.length; }\n"
          "x = big(11); print(show(x)); print(\",\"); print(show(x));\n"
        : "function big(n) { a = []; i = 0; while (i < n) { a = a + [\"item\"]; i = i + 1; } return a; }\n"
          "function show(a) { s = a as string; return s.length; }\n"
          "x = big(3000); print(show(x)); print(\",\"); print(show(x));\n");
    std::vector<uint64_t> paced;
    sc.after = [&](Context & context) { paced.push_back(native_polls(context, "RENDER_TO_STRING")); };
    Outcome plain, jit;
    expect_same_position(sc, &plain, &jit);
    ASSERT_FALSE(HasFailure());
    ASSERT_EQ(paced.size(), 2u);
    EXPECT_EQ(paced[0], paced[1]);
    EXPECT_GE(paced[1], 2u) << "the cast polled inside its compiled call";
    EXPECT_EQ(jit.raw, plain.raw);
    EXPECT_EQ(jit.stats.deopts, 0u);
  }
  // A stored array of 8191 strings, copied by ADOPT into a literal: the deep copy paces by its
  // elements, so it polls inside the compiled copy, where both tiers stand at the ADOPT.
  {
    Scenario sc = scenario(
        "function hold(a) { h = [a, 1]; return h[0].size; }\n"
        "a = []; for (k = 0; k < " + std::string(heavy ? "11" : "13") + "; k += 1) { a = a + a + [\"item\"]; }\n"
        "print(hold(a)); print(\",\"); print(hold(a));\n");
    std::vector<uint64_t> paced;
    sc.after = [&](Context & context) { paced.push_back(native_polls(context, "DEEP_COPY")); };
    Outcome plain, jit;
    expect_same_position(sc, &plain, &jit);
    ASSERT_FALSE(HasFailure());
    ASSERT_EQ(paced.size(), 2u);
    EXPECT_EQ(paced[0], paced[1]);
    EXPECT_GE(paced[1], 2u) << "the copy polled inside its compiled call";
    EXPECT_EQ(jit.raw, heavy ? "2047,2047" : "8191,8191");
    EXPECT_EQ(jit.stats.deopts, 0u);
  }
  if (heavy) {
    return;  // the deep array: quadratic under heavy instruments (above); the plain run covers it
  }
  {
    Scenario sc = scenario(
        "function deep(n) { a = 1; i = 0; while (i < n) { a = [a]; i = i + 1; } return a; }\n"
        "function show(a) { s = a as string; return s; }\n"
        "x = deep(2050); e = show(x); print(e); print(\"|\"); print(show([1, [2]]));\n");
    Outcome plain, jit;
    expect_same(sc, &plain, &jit);
    ASSERT_FALSE(HasFailure());
    EXPECT_EQ(jit.errors, plain.errors);
    EXPECT_NE(jit.raw.find("Recursion Limit Exceeded"), std::string::npos) << jit.raw.substr(0, 200);
    EXPECT_GE(jit.stats.value_calls, 2050u) << "each copy was a compiled ADOPT";
    EXPECT_NE(jit.raw.find("|[1, [2]]"), std::string::npos) << jit.raw;
    EXPECT_EQ(jit.stats.deopts, 0u);
  }
}

TEST(JitTemplates, LiteralsInALoopAreTheInterpretersValuesWithTheLastKeyWinningAndAStoredContainerCopied) {
  GLTANG_REQUIRE_JIT_BACKEND();
  // A literal longer than one fill call (twenty-one elements, nine pairs), a key that comes again in
  // another fill call, an empty array, a literal of literals, and a stored array and a stored map that
  // the literal copies (ADOPT, both of its container kinds): the caller changes each afterwards (its
  // SET_INDEX and SET_ATTR are exits, after f has run compiled), and the copies held do not see it.
  Scenario sc = scenario(
      "function f(n, row, mp) {\n"
      "  i = 0; out = \"\"; held = null;\n"
      "  while (i < n) {\n"
      "    a = i; b = \"b\" + i;\n"
      "    l = [a, b, \"c\", a, b, \"c\", a, b, \"c\", a, b, \"c\", a, b, \"c\", a, b, \"c\", a, i, row];\n"
      "    m = {k: a, j: b, x: 1, y: 2, z: 3, w: 4, k: b, u: 5, v: [a]};\n"
      "    e = []; nest = [[a], {q: [b]}];\n"
      "    held = [row, b, mp];\n"
      "    out = out + (l as string) + (m as string) + (e as string) + (nest as string) + \";\";\n"
      "    i = i + 1;\n"
      "  }\n"
      "  print(out);\n"
      "  return held;\n"
      "}\n"
      "r = [3, 4]; q = {z: 5}; h = f(6, r, q); g = f(2, r, q); r[0] = 99; q.z = 77; print(h); print(g); print(r); print(q);\n");
  Outcome plain, jit;
  expect_same(sc, &plain, &jit);
  ASSERT_FALSE(HasFailure());
  EXPECT_EQ(jit.raw, plain.raw);
  EXPECT_NE(jit.raw.find("\"k\": b3, \"j\": b3"), std::string::npos) << "the last `k` wins: " << jit.raw.substr(0, 400);
  EXPECT_EQ(jit.raw.find("[[99"), std::string::npos) << "the stored row was copied, so 99 is not seen through it: " << jit.raw;
  EXPECT_NE(jit.raw.find("[[3, 4], b5, {\"z\": 5}]"), std::string::npos) << "the stored map was copied, so 77 is not seen through it: " << jit.raw;
  EXPECT_NE(jit.raw.find("{\"z\": 77}"), std::string::npos) << "the map itself changed: " << jit.raw;
  EXPECT_EQ(jit.stats.deopts, 1u) << "the one exit is the top level's SET_INDEX `r[0] = 99`, after both calls of f";
}

TEST(JitTemplates, ALiteralsElementsSurviveTheAllocationOfItsContainerUnderTortureVerifyAndAMovingStack) {
  GLTANG_REQUIRE_JIT_BACKEND();
  // The elements are fresh strings that nothing but compiled code's registers holds while the
  // container is allocated: under torture that allocation collects, so an element left out of the
  // call's stack map is freed before the fill stores it (and, under relocation torture, moved and
  // left stale). Every literal is read back and printed.
  Scenario sc = scenario(
      "function f(n) {\n"
      "  out = \"\"; i = 0;\n"
      "  while (i < n) {\n"
      "    l = [\"a\" + i, \"b\" + i, \"c\" + i, \"d\" + i, \"e\" + i];\n"
      "    m = {p: \"x\" + i, q: \"y\" + i, r: \"z\" + i};\n"
      "    out = out + l[0] + l[1] + l[2] + l[3] + l[4] + m.p + m.q + m.r + \";\";\n"
      "    i = i + 1;\n"
      "  }\n"
      "  return out;\n"
      "}\n"
      "print(f(8)); print(f(3));\n");
  sc.torture = 1;
  sc.verify = 1;
  sc.moving = 1;
  Outcome plain, jit;
  expect_same(sc, &plain, &jit);
  ASSERT_FALSE(HasFailure());
  EXPECT_NE(jit.raw.find("a7b7c7d7e7x7y7z7;"), std::string::npos) << jit.raw;
  EXPECT_EQ(jit.raw, plain.raw);
  EXPECT_EQ(jit.stats.deopts, 0u);
  EXPECT_EQ(jit.heap_invalid_pointers, 0u);
}

TEST(JitTemplates, ALiteralWhoseAllocationTheMemoryBudgetRefusesFailsAsInterpretedAtEveryBudget) {
  GLTANG_REQUIRE_JIT_BACKEND();
  // A compiled function that builds an array and a map literal of small integers at every iteration:
  // after the first, whose string constants are made once, the only allocations of the run are the
  // literals' own (the containers and their storage). Swept over memory budgets from below the run's
  // need to above it, with no reserve, every budget gives the interpreter's verdict, and some budget
  // refuses an allocation inside f after its first iteration, which is a literal's.
  Scenario sc = scenario(
      "function f(n) { i = 0; r = 0; while (i < n) { l = [i, i + 1, i + 2, i + 3]; m = {k: i, v: i + 4}; r = r + l[3] + m.v; i = i + 1; } return r; }\n"
      "x = f(40); print(x);\n");
  sc.memory_reserve = 0;
  Outcome measured = run(sc, 0);
  ASSERT_TRUE(measured.finished);
  Outcome compiled = run(sc, 1);
  EXPECT_EQ(compiled.stats.deopts, 0u);
  // Per iteration: the two literals, the two keys' constants and `l[3]`, `m.v`: 6.
  EXPECT_EQ(compiled.stats.value_calls, 40u * 6u);
  std::set<std::string> kinds;
  size_t refused_in_a_literal = 0;
  for (uint64_t budget = sweep_floor(sc, measured.memory_peak / 2); budget <= measured.memory_peak + 64; budget += 8) {
    Scenario tight = sc;
    tight.memory_bytes = budget;
    Outcome plain, jit;
    expect_same(tight, &plain, &jit);
    ASSERT_FALSE(HasFailure()) << "memory " << budget;
    kinds.insert(plain.key());
    // Nothing printed and f's first iteration done: the refusal was an allocation after it, a literal's.
    refused_in_a_literal += !jit.finished || jit.raw.empty() ? (jit.stats.value_calls > 6u ? 1u : 0u) : 0u;
  }
  EXPECT_GE(kinds.size(), 2u) << "the sweep crossed the budget the run needs";
  EXPECT_GE(refused_in_a_literal, 1u) << "some budget refused a literal's own allocation in compiled code";
}

TEST(JitTemplates, AMapLiteralWhoseKeyTheMemoryBudgetRefusesIsTheOutOfMemoryErrorOnBothTiers) {
  GLTANG_REQUIRE_JIT_BACKEND();
  // A key's string constant is made at its first use, and a budget that refuses it leaves the key the
  // out-of-memory error (gltang_vm_constant); the literal's value is then that error
  // (gltang_vm_map_fill, one implementation for both tiers). Swept over memory budgets, both tiers give
  // the same verdict and some budget gives the error. A budget cannot refuse the key and still let
  // the map be made (every allocation after a refused one is refused too), so the case that tells the
  // error from a map that silently lacks the entry is the allocation-failure sweep below.
  const std::string key(400, 'k');
  Scenario sc = scenario("function f(n) { m = {" + key + ": n}; return m; }\nx = f(1); x;\n");
  sc.memory_reserve = 0;
  Outcome measured = run(sc, 0);
  ASSERT_TRUE(measured.finished);
  Outcome compiled = run(sc, 1);
  EXPECT_EQ(compiled.stats.deopts, 0u);
  size_t out_of_memory = 0, maps = 0;
  for (uint64_t budget = sweep_floor(sc, measured.memory_peak / 2); budget <= measured.memory_peak + 64; budget += 8) {
    Scenario tight = sc;
    tight.memory_bytes = budget;
    Outcome plain, jit;
    expect_same(tight, &plain, &jit);
    ASSERT_FALSE(HasFailure()) << "memory " << budget;
    out_of_memory += jit.result.find("Out of memory") != std::string::npos ? 1u : 0u;
    maps += jit.result == measured.result ? 1u : 0u;
  }
  EXPECT_GE(out_of_memory, 1u) << "some budget refused the key, and the literal is the out-of-memory error";
  EXPECT_GE(maps, 1u) << "and the budgets above it made the map: " << measured.result;
}

TEST(JitTemplates, AMapLiteralWhoseKeyAloneCouldNotBeMadeIsTheOutOfMemoryErrorAndNeverAMapLackingTheEntry) {
  GLTANG_REQUIRE_JIT_BACKEND();
  // The key is 200 KB, so its string needs pages of its own, and the map is small, so it fits a block
  // the heap already holds: a budget between the two refuses the key alone and lets the map be made.
  // Swept across that window, both tiers give the same verdict, the literal is then the out-of-memory
  // error (a cast to bool of an error is an error, which prints as nothing), and never a map with no
  // entry (`false`), which is what skipping the refused key gave. The cast allocates nothing, so it
  // cannot fail in the window itself, as a rendering of the 200 KB key would.
  const std::string key(200000, 'k');
  Scenario sc = scenario("function f(n) { m = {" + key + ": n}; return m; }\nx = f(1); print(x as bool); print(\"|\"); y = f(2); print(y as bool);\n");
  sc.memory_reserve = 0;
  Outcome measured = run(sc, 0);
  ASSERT_TRUE(measured.finished);
  ASSERT_EQ(measured.raw, "true|true");
  size_t lacking = 0, refused_key = 0;
  // From a little below what the run needs without the key to all it needs.
  ASSERT_GT(measured.memory_peak, key.size() + 32768u);
  const uint64_t low = measured.memory_peak - key.size() - 32768u;
  for (uint64_t budget = low; budget <= measured.memory_peak; budget += 2048) {
    Scenario tight = sc;
    tight.memory_bytes = budget;
    Outcome plain, jit;
    expect_same(tight, &plain, &jit);
    ASSERT_FALSE(HasFailure()) << "memory " << budget;
    const size_t bar = jit.raw.find('|');
    const std::string first = jit.raw.substr(0, bar);
    lacking += jit.raw.find("false") != std::string::npos ? 1u : 0u;
    // The first literal failed (nothing printed for it) and the run went on to print the bar.
    refused_key += bar != std::string::npos && first.empty() ? 1u : 0u;
  }
  EXPECT_EQ(lacking, 0u) << "a map literal lacking its entry";
  EXPECT_GE(refused_key, 1u) << "some budget made the first literal the out-of-memory error";
}

TEST(JitTemplates, ACastToIntOfAFloatConstantIsFoldedInsideTheRangeAndAnExitOutsideItAndTheFunctionCompiles) {
  GLTANG_REQUIRE_JIT_BACKEND();
  // Story 2 found that `99999999999999999999999.0 as int` made the whole top level fail to compile:
  // runtime-jit's verifier judges a TRUNC_S of a CONST as it stands, ignoring the guards before it.
  // Now no such TRUNC_S is emitted: inside the small-integer range the cast is folded, and outside it
  // it is an unconditional exit, the interpreter making the boxed integer or the error from the
  // constant the rebuild boxes: a designed exit, which does not count toward the discard limit. The
  // three corpus scripts that hold such constants compile.
  for (const char * name : {"cast-int-too-large-float", "cast-int-too-small-float", "cast-largest-float-that-fits"}) {
    std::ifstream in(std::string(GLTANG_TEST_DATA) + "/corpus/script/" + name + ".tang", std::ios::binary);
    ASSERT_TRUE(in.good()) << name;
    std::stringstream text;
    text << in.rdbuf();
    Scenario sc = scenario(text.str());
    Outcome plain, jit;
    expect_same(sc, &plain, &jit);
    ASSERT_FALSE(HasFailure()) << name;
    EXPECT_EQ(jit.errors, plain.errors) << name;
    EXPECT_EQ(jit.stats.compile_failures, 0u) << name << ": the function compiles";
    EXPECT_EQ(jit.stats.functions_compiled, 1u) << name;
    EXPECT_EQ(jit.stats.entries, 1u) << name;
    EXPECT_EQ(jit.stats.deopts, 1u) << name << ": the out-of-range cast is the one exit";
    EXPECT_EQ(jit.stats.exits_expected, 1u) << name << ": a designed one";
    EXPECT_EQ(jit.stats.exits_counted, 0u) << name;
  }
  // Inside the range, both bounds: folded, no exit, no call. `-3.9 as int` is `-(3.9 as int)`: a
  // cast binds tighter than a unary minus; a parenthesized negative literal is one CONST (compile.c),
  // so `(-576460752303423488.0) as int`, -2^59, is the lowest constant the fold takes.
  {
    Scenario sc = scenario("x = 3.9 as int; y = -3.9 as int; z = 576460752303423424.0 as int; w = (-576460752303423488.0) as int;\n"
                           "print(x); print(y); print(z); print(w);\n");
    Outcome plain, jit;
    expect_same(sc, &plain, &jit);
    ASSERT_FALSE(HasFailure());
    EXPECT_EQ(jit.raw, "3-3576460752303423424-576460752303423488");
    EXPECT_EQ(jit.stats.deopts, 0u);
    EXPECT_EQ(jit.stats.value_calls, 0u) << "a folded cast calls nothing";
  }
  // 2^59, the first constant past the range: the exit, and the interpreter's boxed integer.
  {
    Scenario sc = scenario("x = 576460752303423488.0 as int; print(x); print(\"|\"); print(x - 1);\n");
    Outcome plain, jit;
    expect_same(sc, &plain, &jit);
    ASSERT_FALSE(HasFailure());
    EXPECT_EQ(jit.raw, "576460752303423488|576460752303423487");
    EXPECT_EQ(jit.stats.deopts, 1u);
    EXPECT_EQ(jit.stats.exits_expected, 1u);
  }
  // A function holding such a cast, called many times: one designed exit per call, none counted, and
  // the function is never discarded (a counted exit would let it go at the eighth call).
  {
    Scenario sc = scenario(std::string(kTopLevelLeaves) +
        "function g(k) { r = 9223372036854775807.0 as int; return k; }\ns = 0; for (i = 0; i < 20; i += 1) { s = s + g(i); } print(s);\n");
    int g_deopts = -2;
    sc.after = [&g_deopts](Context & context) { g_deopts = gltang_vm_jit_test_function_deopts(context.execution, 1); };
    Outcome plain, jit;
    expect_same(sc, &plain, &jit);
    ASSERT_FALSE(HasFailure());
    EXPECT_EQ(jit.raw, "190");
    EXPECT_EQ(jit.stats.functions_discarded, 0u) << "g was not let go";
    EXPECT_EQ(jit.stats.exits_expected, 20u) << "one designed exit at each call";
    EXPECT_EQ(jit.stats.exits_counted, 1u) << "only the top level's";
    EXPECT_EQ(g_deopts, 0) << "nothing charged to g";
  }
}

TEST(JitTemplates, ARawFloatInALiteralOrCastToBoolIsTheDesignedBoxExit) {
  GLTANG_REQUIRE_JIT_BACKEND();
  // The helpers are given value words only: a raw float as an element, a map value, ADOPT's operand
  // or the operand of a cast to bool is boxed by the exit and the interpreter runs the operation (a
  // cast to string was too until spec-template-compiled story 4g compiled it). A fresh element (`a * 2.0`,
  // with `a` a parameter) has no ADOPT in front of it, so the exit is the literal's own, before its
  // allocation (no ARRAY or MAP call is made); an element read from a local is not fresh, so its
  // exit is the ADOPT in front of it. The loop keeps each function from the static decline.
  struct Case {
    const char * name;
    const char * body;
    uint64_t value_calls;  ///< The helper calls before the exit: the string constants only (a key, "s").
  };
  const Case cases[] = {
      {"a fresh array element (ARRAY)", "return [a * 2.0];", 0},
      {"a fresh array element beside others (ARRAY)", "return [1, a * 2.0, \"s\"];", 1},
      {"a fresh map value (MAP)", "return {k: a * 1.5};", 1},
      {"an array element from a local (ADOPT)", "x = a * 2.0; return [x];", 0},
      {"an array element from a local beside others (ADOPT)", "x = a * 2.0; return [1, x, \"s\"];", 0},
      {"a map value from a local (ADOPT)", "x = a * 1.5; return {k: x};", 1},
      {"a cast to bool", "x = a * 0.0; return x as bool;", 0},
  };
  for (const Case & c : cases) {
    Scenario sc = scenario(std::string("function f(a) { i = 0; while (i < 2) { i = i + 1; } ") + c.body + " }\nprint(f(1)); print(\";\"); print(f(2));\n");
    Outcome plain, jit;
    expect_same(sc, &plain, &jit);
    ASSERT_FALSE(HasFailure()) << c.name;
    EXPECT_EQ(jit.raw, plain.raw) << c.name;
    EXPECT_EQ(jit.stats.exits_expected, 2u) << c.name;
    EXPECT_EQ(jit.stats.exits_counted, 0u) << c.name;
    EXPECT_EQ(jit.stats.functions_declined_expected, 0u) << c.name;
    EXPECT_EQ(jit.stats.value_calls, 2u * c.value_calls) << c.name << ": no literal, copy or cast call was made before the exit";
  }
}

TEST(JitTemplates, CastErrorsAreTheInterpretersWithNoExitIncludingTheCastOfAHostDefinedOperand) {
  GLTANG_REQUIRE_JIT_BACKEND();
  // A cast of an error (`Not implemented`), of a function, of an array to int and of a host-defined value
  // (`Not supported`, the interpreter's answer: the type has no `cast`), each on a line of its own so each
  // error's origin names it. A host-defined value stored into a literal is a reference (ADOPT copies only
  // arrays and maps). The casts of the host-defined value go to its type through the cast helper, from
  // compiled code (host-extensibility story 10), so nothing leaves.
  Boxes boxes;
  Scenario sc = scenario(
      "function f(e, b) {\n"
      "  c1 = e as string;\n"
      "  c2 = f as bool;\n"
      "  c3 = [1] as int;\n"
      "  c4 = b as string;\n"
      "  c5 = b as int;\n"
      "  l = [b, b];\n"
      "  print(c1); print(c2); print(c3); print(c4); print(c5); print(l.size);\n"
      "  return l.size;\n"
      "}\n"
      "use t; b = t.box(); print(f(t.fail(), b)); print(f(t.fail(), b));\n");
  sc.before = [&](Context & context) {
    GLTANG_Library * t = nullptr;
    ASSERT_EQ(gltang_library_create("t", &t), GLTANG_OK);
    ASSERT_EQ(gltang_library_add_native(t, "box", &Boxes::make, &boxes), GLTANG_OK);
    ASSERT_EQ(gltang_library_add_native(t, "fail", &fail_native, nullptr), GLTANG_OK);
    ASSERT_EQ(gltang_library_add_library(context.library(), t), GLTANG_OK);
    gltang_library_release(t);
    ASSERT_EQ(gltang_execution_attach_types(context.execution, boxes.registry), GLTANG_OK);
  };
  Outcome plain, jit;
  expect_same(sc, &plain, &jit);
  ASSERT_FALSE(HasFailure());
  EXPECT_EQ(jit.errors, plain.errors);
  EXPECT_EQ(jit.raw, plain.raw);
  for (const char * text : {"Not supported", "Not implemented"}) {
    EXPECT_NE(jit.errors.find(text), std::string::npos) << text << ": " << jit.errors;
  }
  for (int line = 2; line <= 6; ++line) {
    EXPECT_NE(jit.errors.find("page:" + std::to_string(line) + "["), std::string::npos) << "line " << line << ": " << jit.errors;
  }
  EXPECT_EQ(jit.stats.deopts, 0u) << "every cast was the interpreter's own, called from compiled code";
  EXPECT_EQ(jit.stats.custom_calls, 4u) << "the two casts of the host-defined value, in each of the two calls";
}

TEST(JitTemplates, TheTopLevelExitOfTheOtherSuitesIsAtItsStoreAfterACompiledArray) {
  GLTANG_REQUIRE_JIT_BACKEND();
  // kTopLevelLeaves' `[null]` is a compiled literal since story 4 (one value call), so its one exit is the
  // index store into it (store_into_literal; the loop over an empty array until spec-tang-host-extensibility
  // story 10 compiled iteration): still one counted exit, charged to function 0.
  Scenario sc = scenario(kTopLevelLeaves);
  Outcome plain, jit;
  expect_same(sc, &plain, &jit);
  ASSERT_FALSE(HasFailure());
  EXPECT_EQ(jit.stats.value_calls, 1u) << "the array ran compiled, so the exit is after it";
  EXPECT_EQ(jit.stats.deopts, 1u);
  EXPECT_EQ(jit.stats.exits_counted, 1u);
}

TEST(JitTemplates, WhereNativesCannotBeCalledCastsAndLiteralsStayExitsAndTheOutputIsTheSame) {
  GLTANG_REQUIRE_JIT_BACKEND();
  Scenario sc = scenario("function f(n) { r = \"\"; i = 0; while (i < n) { r = r + ([i, \"x\"] as string) + ({k: i} as string) + (\"7\" as int); i = i + 1; } return r; }\nx = f(3); x;\n");
  sc.natives_off = true;
  Outcome plain, jit;
  expect_same(sc, &plain, &jit);
  ASSERT_FALSE(HasFailure());
  EXPECT_EQ(jit.result, plain.result);
  EXPECT_EQ(jit.stats.value_calls, 0u);
  EXPECT_GE(jit.stats.deopts, 1u);
}

// ---------------------------------------------------------------------------
// The fast paths (story 4d): a text, a print of a short string and a map's attribute by a
// constant name are done in compiled code, by a second implementation of the common case
// (text.c, ops.c), with no call through the native table, wherever the interpreter's function
// would do nothing but the copy or the lookup. Everything else is the slow path, the call of the
// interpreter's function as before. Each test forces the slow path one way and says so in numbers
// (`fast_prints`, `fast_attrs`), beside the tiers compared as everywhere else, and the heap objects
// made: a fast path may make none the slow one would.
// ---------------------------------------------------------------------------

namespace {

/// expect_same, and the two runs made the same heap objects.
void expect_same_heap(const Scenario & sc, Outcome * plain, Outcome * jit) {
  expect_same(sc, plain, jit);
  EXPECT_EQ(plain->heap_allocations, jit->heap_allocations) << "a fast path made, or skipped, a heap object";
}

/**
 * How many of the prints of a run of texts of `lengths`, one after another into one empty output,
 * the fast path can take: the bytes and their terminator fit what the output has (it starts empty
 * and grows by doubling from 64 bytes, text.c `grow`), the output already has a segment of the
 * text's tag (all one tag here, so every print but the first), and the text is shorter than the
 * pacing interval. The requirement the fast path is held to, written out, not the code's own loop.
 */
uint64_t texts_the_fast_path_takes(const std::vector<size_t> & lengths) {
  size_t length = 0, capacity = 0;
  uint64_t fast = 0;
  bool segment = false;
  for (size_t n : lengths) {
    if (segment && n < GLTANG_POLL_BYTES && length + n + 1u <= capacity) {
      ++fast;
    }
    else {
      size_t grown = capacity ? capacity : 64u;
      while (grown < length + n + 1u) {
        grown *= 2u;
      }
      capacity = grown;
    }
    length += n;
    segment = segment || n != 0;
  }
  return fast;
}

}  // namespace

TEST(JitTemplates, TextsAndAShortStringAfterACallsFirstPrintAreTheFastPathWithTheInterpretersOutputAndFuel) {
  GLTANG_REQUIRE_JIT_BACKEND();
  // Each call's output starts empty, so its first text grows it (the slow path); the string and the
  // text after it fit and carry its tag, and are copied by the fast path.
  Scenario sc = scenario("use card; i = 0; while (i < 20) { print(card()); i = i + 1; }\n");
  sc.parts.push_back(card("<% s = \"x\" + \"y\"; %><p><%= s %></p>\n"));
  std::vector<CardState> seen;
  sc.after = watch_card(&seen);
  Outcome plain, jit;
  expect_same_heap(sc, &plain, &jit);
  ASSERT_FALSE(HasFailure());
  std::string expected;
  for (int i = 0; i < 20; ++i) {
    expected += "<p>xy</p>\n";
  }
  EXPECT_EQ(jit.raw, expected);
  ASSERT_EQ(seen.size(), 2u);
  EXPECT_EQ(seen[1].deopts, 0);
  EXPECT_EQ(seen[1].compiled, 1);
  EXPECT_EQ(jit.stats.output_calls, 60u) << "three compiled prints a call, by either path";
  EXPECT_EQ(jit.stats.fast_prints, 40u) << "the string and the second text of each call; the first text grew the output";
  EXPECT_EQ(plain.stats.fast_prints, 0u);
}

TEST(JitTemplates, ATextTheHostsSinkIsGivenIsTheSlowPathAndATemplatesTextWhichIsNotDeliveredIsNot) {
  GLTANG_REQUIRE_JIT_BACKEND();
  // The main activation's output is delivered to the sink at every print (output_deliver), so with a
  // sink no print of it is the fast path; without one, every text after the first is. A template's
  // output is never delivered, so its texts are the fast path with a sink too.
  const std::string script = "function f(n) { i = 0; while (i < n) { print(\"ab\"); i = i + 1; } return i; }\nf(10);\n";
  for (int with_sink = 0; with_sink < 2; ++with_sink) {
    Scenario sc = scenario(script);
    std::vector<Delivery> deliveries;
    deliveries.reserve(2);
    if (with_sink) {
      sc.before = [&](Context & context) {
        deliveries.emplace_back();
        ASSERT_EQ(gltang_execution_set_output_sink(context.execution, sink_fn, &deliveries.back()), GLTANG_OK);
      };
    }
    Outcome plain, jit;
    expect_same_heap(sc, &plain, &jit);
    ASSERT_FALSE(HasFailure());
    EXPECT_EQ(jit.raw, "abababababababababab");
    EXPECT_EQ(jit.stats.output_calls, 10u);
    if (with_sink) {
      ASSERT_EQ(deliveries.size(), 2u);
      EXPECT_EQ(deliveries[0].bytes, "abababababababababab");
      EXPECT_EQ(deliveries[1].bytes, deliveries[0].bytes) << "compiled code's prints were each delivered as the interpreter's";
      EXPECT_EQ(deliveries[1].calls, deliveries[0].calls);
      EXPECT_EQ(jit.stats.fast_prints, 0u) << "a delivered print is never the fast path";
    }
    else {
      EXPECT_EQ(jit.stats.fast_prints, 9u) << "the control: the same texts without a sink, every one after the first";
    }
  }
  {
    Scenario sc = scenario("use card; i = 0; while (i < 10) { x = card(); i = i + 1; }\nprint(x);\n");
    sc.parts.push_back(card("<p><% k = 1; %></p>"));
    std::vector<Delivery> deliveries;
    deliveries.reserve(2);
    sc.before = [&](Context & context) {
      deliveries.emplace_back();
      ASSERT_EQ(gltang_execution_set_output_sink(context.execution, sink_fn, &deliveries.back()), GLTANG_OK);
    };
    Outcome plain, jit;
    expect_same_heap(sc, &plain, &jit);
    ASSERT_FALSE(HasFailure());
    ASSERT_EQ(deliveries.size(), 2u);
    EXPECT_EQ(deliveries[0].bytes, "<p></p>");
    EXPECT_EQ(deliveries[1].bytes, deliveries[0].bytes);
    EXPECT_EQ(jit.stats.fast_prints, 10u) << "each call's second text: a template's output is not the sink's";
  }
}

TEST(JitTemplates, ATextThatDoesNotFitTheOutputOrReachesThePacingIntervalIsTheSlowPathWithTheSamePolls) {
  GLTANG_REQUIRE_JIT_BACKEND();
  // Sixteen bytes 32 times: the output grows to 64 bytes and doubles after, and each text that would
  // fill it exactly (the 4th, 8th, 16th and 32nd) has no room for its terminator, so it grows it. The
  // count ends on such a text, so that a room test one byte short is a count one too many.
  {
    Scenario sc = scenario("function f(n) { i = 0; while (i < n) { print(\"0123456789abcdef\"); i = i + 1; } return i; }\nf(32);\n");
    Outcome plain, jit;
    expect_same_heap(sc, &plain, &jit);
    ASSERT_FALSE(HasFailure());
    EXPECT_EQ(jit.raw.size(), 512u);
    EXPECT_EQ(jit.stats.output_calls, 32u);
    EXPECT_EQ(jit.stats.fast_prints, texts_the_fast_path_takes(std::vector<size_t>(32, 16)));
    EXPECT_EQ(jit.stats.fast_prints, 27u) << "32 less the five that grew the output: the 1st, 4th, 8th, 16th and 32nd";
  }
  // A string one byte short of the pacing interval never polls inside its print, and one of the
  // interval's own length polls once inside, at its end: only the first can be the fast path, once
  // the output has room for it. (Strings in variables, so that each is a `PRINT` of a value, which
  // compiled code tests only when it runs; a text that long is never even tried, build.c.)
  {
    const std::string below(GLTANG_POLL_BYTES - 1u, 'b');
    const std::string at(GLTANG_POLL_BYTES, 'a');
    Scenario sc = scenario("function f(n, b, a) { i = 0; while (i < n) { print(b); print(a); i = i + 1; } return i; }\nf(6, \"" + below + "\", \"" + at + "\");\n");
    Outcome plain, jit;
    expect_same_heap(sc, &plain, &jit);
    ASSERT_FALSE(HasFailure());
    EXPECT_EQ(jit.raw.size(), 6u * (2u * GLTANG_POLL_BYTES - 1u));
    Scenario shorter = scenario("function f(n, b, a) { i = 0; while (i < n) { print(b); print(b); i = i + 1; } return i; }\nf(6, \"" + below + "\", \"\");\n");
    Outcome shorter_plain = run(shorter, 0);
    EXPECT_EQ(plain.polls, shorter_plain.polls + 6u) << "each print of the interval's length polled once inside, and the others never";
    std::vector<size_t> lengths;
    for (int k = 0; k < 6; ++k) {
      lengths.push_back(below.size());
      lengths.push_back(at.size());
    }
    EXPECT_EQ(jit.stats.fast_prints, texts_the_fast_path_takes(lengths));
    EXPECT_GE(jit.stats.fast_prints, 2u) << "the short one, once the output had room for it";
  }
}

TEST(JitTemplates, ATextAfterAnotherTagAndAStringOfTwoTagsAreTheSlowPathAndTheTagsAreTheInterpreters) {
  GLTANG_REQUIRE_JIT_BACKEND();
  // The text and the HTML string alternate, so each print starts a segment (no fast path); then two
  // HTML strings in a row (the second is the fast path), a string of two runs after an HTML one,
  // whose second run is plain text (the slow path, which keeps both tags), and a text that goes on
  // in the plain text that string ended with (the fast path).
  Scenario sc = scenario("<% h = \"<b>\".html; two = h + \"[<i>]\"; %>[<i>]<%= h %>[<i>]<%= h %><%= h %><%= two %>|", Mode::Template);
  Outcome plain, jit;
  expect_same_heap(sc, &plain, &jit);
  ASSERT_FALSE(HasFailure());
  EXPECT_EQ(jit.raw, "[<i>]<b>[<i>]<b><b><b>[<i>]|");
  EXPECT_EQ(jit.rendered, "[<i>]&lt;b&gt;[<i>]&lt;b&gt;&lt;b&gt;&lt;b&gt;[<i>]|");
  EXPECT_EQ(jit.stats.output_calls, 7u);
  EXPECT_EQ(jit.stats.fast_prints, 2u) << "the second of the two HTML strings in a row, and the last text";
}

TEST(JitTemplates, AMapsAttributeIsTheFastPathOnceItsNameIsMadeAndAMissingKeyOrAnotherKindIsTheSlowPath) {
  GLTANG_REQUIRE_JIT_BACKEND();
  // At the first iteration no name has been made, so each attribute is the slow path, which makes it;
  // after that `m.name` and `m.missing` (null, which the slow path's map arm answers with no
  // allocation either) are the fast path, and a string's `.length` and a library's member through a
  // variable are not. (No `== null`: that comparison is an exit.)
  Scenario sc = scenario(
      "use t;\n"
      "function f(n, lib) {\n"
      "  m = {name: \"ann\", age: 7}; s = \"text\"; out = 0; i = 0;\n"
      "  while (i < n) {\n"
      "    a = m.name; b = m.missing; c = s.length; d = lib.items;\n"
      "    out = out + a.length + c; held = [b, d];\n"
      "    i = i + 1;\n"
      "  }\n"
      "  return out;\n"
      "}\n"
      "x = f(12, t);\n"
      "x;\n");
  sc.before = add_items_library;
  Outcome plain, jit;
  expect_same_heap(sc, &plain, &jit);
  ASSERT_FALSE(HasFailure());
  EXPECT_NE(jit.result.find("84"), std::string::npos) << jit.result;
  EXPECT_EQ(jit.stats.deopts, 0u);
  EXPECT_EQ(jit.stats.fast_attrs, 22u) << "`m.name` and `m.missing` after their first iteration, and nothing else";
  EXPECT_EQ(plain.stats.fast_attrs, 0u);
}

TEST(JitTemplates, APrintThatFailsAfterFastTextsRollsBackToTheSameByteOnBothTiersAtEveryMemoryBudget) {
  GLTANG_REQUIRE_JIT_BACKEND();
  // The one way a print fails without a sink is memory. A string of 10240 bytes is printed 102
  // times, so the output fills most of 1 MiB; the short string fits after it and is the fast path;
  // the long string after that must grow the output to 2 MiB while the 1 MiB one is live, the
  // largest request of the run by far, so a band of budgets refuses that print and nothing before
  // it on every heap mode, and the failed print rolls back what it appended to the end of the last
  // print that finished: the short string, which the fast path must have moved that point to as the
  // slow path does. The output is the main activation's (no sink), so the bytes are read as they
  // are, with nothing built from them afterwards. (The first version printed into a template's
  // output, about 4 KiB, then 128 KiB: under torture and verify a collection's own working memory
  // was larger than that growth, so no budget refused the print alone, and where it was refused the
  // template's output string, built after it, was refused too and hid the rollback.) Swept from an
  // eighth of the run's peak to above it; the tiers agree at every budget, and the sweep sees the
  // rolled-back output by its bytes. The sweep's lowest budgets cannot hold the context itself, on
  // either tier under torture and verify: such a budget is counted and passed over (a budget where
  // only one tier's context can be made is a failure).
  Scenario sc = scenario(
      "function p(b, n) { i = 0; while (i < n) { print(b); i += 1; } return 0; }\n"
      "function f() { s = \"two\"; b = \"0123456789\"; k = 0; while (k < 10) { b = b + b; k += 1; }\n"
      "  print(\"<p>one</p>\"); p(b, 102); print(s); print(b); print(\"<p>three</p>\"); return 1; }\n"
      "f();\n");
  sc.memory_reserve = 0;
  Outcome measured = run(sc, 0);
  Outcome compiled = run(sc, 1);
  ASSERT_TRUE(measured.finished);
  ASSERT_TRUE(compiled.finished);
  EXPECT_EQ(compiled.stats.fast_prints, 2u) << "the short string, and the last text";
  std::string b = "0123456789";
  for (int k = 0; k < 10; ++k) {
    b += b;
  }
  std::string rolled = "<p>one</p>";
  for (int k = 0; k < 102; ++k) {
    rolled += b;
  }
  rolled += "two<p>three</p>";
  const uint64_t peak = std::max(measured.memory_peak, compiled.memory_peak);
  bool rolled_back = false;
  std::set<std::string> kinds;
  uint64_t no_context = 0;
  for (uint64_t i = 0; i <= 256; ++i) {
    const uint64_t budget = peak / 8 + (peak - peak / 8 + 2000) * i / 256;
    Scenario tight = sc;
    tight.memory_bytes = budget;
    const bool made_plain = context_can_be_made(tight, 0);
    const bool made_jit = context_can_be_made(tight, 1);
    EXPECT_EQ(made_plain, made_jit) << "memory " << budget << ": a context made on one tier only";
    if (!made_plain || !made_jit) {
      ++no_context;
      continue;
    }
    Outcome plain = run(tight, 0);
    Outcome jit = run(tight, 1);
    // Compared whole, reported by size: a key holds the megabyte of output, and a message per
    // budget that printed both would hold gigabytes when a defect makes every one differ.
    const std::string plain_key = plain.key(), jit_key = jit.key();
    kinds.insert(std::to_string(std::hash<std::string>{}(plain_key)));
    EXPECT_TRUE(plain_key == jit_key) << "memory " << budget << ": the runs differ (output " << plain.raw.size() << " and "
                                      << jit.raw.size() << " bytes; results " << plain.result.substr(0, 60) << " and " << jit.result.substr(0, 60) << ")";
    EXPECT_EQ(plain.polls, jit.polls) << "memory " << budget;
    rolled_back = rolled_back || plain.raw == rolled;
  }
  EXPECT_LT(no_context, 256u) << "almost no budget of the sweep could make a context";
  EXPECT_TRUE(rolled_back) << "no budget refused the last long print alone (" << no_context << " budgets could not make a context)";
  EXPECT_GE(kinds.size(), 3u);
}

TEST(JitTemplates, AMapsAttributeInATemplateReadsTheTemplatesOwnConstantsNotTheCallers) {
  GLTANG_REQUIRE_JIT_BACKEND();
  // `exec->constants` is the running program's: inside a template call it is the template's. The
  // script makes thirty string constants before its first call, so the template's name constants
  // share their indices with constants the script has already made; a fast path that looked at the
  // script's would read the name as made at the template's first `m.name` and never make it.
  std::string source = "use card;\n";
  for (int k = 0; k < 30; ++k) {
    source += "z" + std::to_string(k) + " = \"q" + std::to_string(k) + "\";\n";
  }
  source += "i = 0; while (i < 10) { print(card()); i = i + 1; }\n";
  Scenario sc = scenario(source);
  sc.parts.push_back(card("<% use t; it = t.items(2); m = it[0]; %><%= m.name %>|<%= m.name %>;"));
  sc.before = add_items_library;
  Outcome plain, jit;
  expect_same_heap(sc, &plain, &jit);
  ASSERT_FALSE(HasFailure());
  std::string expected;
  for (int k = 0; k < 10; ++k) {
    expected += "<item 0>|<item 0>;";
  }
  EXPECT_EQ(jit.raw, expected);
  EXPECT_EQ(jit.stats.fast_attrs, 18u) << "every `m.name` but the first call's two, each of which made its own name constant";
}

TEST(JitTemplates, AStringPrintedWhereItsTemporaryCannotBeHeldIsTheInterpretersAtEveryMemoryBudget) {
  GLTANG_REQUIRE_JIT_BACKEND();
  // The first print of a string in an execution pushes its first temporary, which allocates the
  // temporaries' storage (`output_string`): the fast path is not taken where that push would
  // allocate, so a memory budget that refuses it refuses it on both tiers. Swept across the run.
  Scenario sc = scenario("function f() { print(\"x\"); s = \"ab\"; print(s); print(\"y\"); print(s); return 1; }\nf();\n");
  sc.memory_reserve = 0;
  Outcome measured = run(sc, 0);
  // The precondition: nothing before the first print of `s` pushes a temporary (the storage is
  // unallocated when the run starts and allocated by its end), and that print is the slow path,
  // so the fast path takes exactly "y" and the second print of `s`.
  Scenario watched = sc;
  uint64_t before_run = 1, after_run = 0;
  watched.before = [&](Context & context) { before_run = gltang_vm_test_temp_capacity(context.execution); };
  watched.after = [&](Context & context) { after_run = gltang_vm_test_temp_capacity(context.execution); };
  Outcome compiled = run(watched, 1);
  ASSERT_TRUE(measured.finished);
  ASSERT_TRUE(compiled.finished);
  EXPECT_EQ(compiled.raw, "xabyab");
  EXPECT_EQ(before_run, 0u) << "the temporaries are unallocated when the run starts";
  EXPECT_GT(after_run, 0u) << "and the first print of a string allocated them";
  EXPECT_EQ(compiled.stats.fast_prints, 2u) << "\"y\" and the second print of `s`; the first could not hold its temporary";
  const uint64_t low = sweep_floor(sc, std::min(measured.memory_peak, compiled.memory_peak) / 2);
  const uint64_t high = std::max(measured.memory_peak, compiled.memory_peak) + 64;
  std::set<std::string> kinds;
  for (uint64_t budget = low; budget <= high; budget += 8) {
    Scenario tight = sc;
    tight.memory_bytes = budget;
    Outcome plain = run(tight, 0);
    Outcome jit = run(tight, 1);
    kinds.insert(plain.key());
    EXPECT_EQ(plain.key(), jit.key()) << "memory " << budget;
    EXPECT_EQ(plain.polls, jit.polls) << "memory " << budget;
  }
  EXPECT_GE(kinds.size(), 3u) << "the sweep did not cross the allocations of the prints";
}

// ---------------------------------------------------------------------------
// A raw float's text (story 4g): compiled code holds a float it computed raw and never boxes it
// (AD-27); its print, its `+` with a string (on either side) and its cast to string are the
// interpreter's functions of a float given the double (text.c, ops.c), so a float's text has one
// implementation. Each test compares the tiers as everywhere else and says in numbers that the
// float was given raw (`raw_float_texts`) and that nothing left compiled code to box it.
// ---------------------------------------------------------------------------

namespace {

/// Every special value, each a float object at the top level: zeros, infinities, NaN, the largest
/// and smallest finite magnitudes, a subnormal, integers held as floats (2^53 + 1 is not one a
/// double holds, so it is 2^53), and ordinary values. A function multiplies one by 1.0 to hold it raw.
/// The top level leaves compiled code first (kTopLevelLeaves, its one exit, which counts), so that
/// these are made by the interpreter, as float objects: compiled, a float the top level computes is
/// raw, and its store to a variable the designed box exit.
const std::string kFloatValues = std::string(kTopLevelLeaves) +
    "big = \"1.7976931348623157e308\" as float; pinf = big * 10.0; ninf = 0.0 - pinf; nan = pinf - pinf; nz = -0.0;\n"
    "least = \"5e-324\" as float; small = \"2.2250738585072014e-308\" as float; sub = \"1e-310\" as float;\n"
    "vals = [0.0, nz, pinf, ninf, nan, big, 0.0 - big, least, small, sub, 3.0, -7.0, 1000000000000000.0, 9007199254740993 as float, 0.1, 2.5, -0.000001, 0.0000004, 123456.789];\n";
constexpr uint64_t kFloatValueCount = 19;

}  // namespace

TEST(JitTemplates, ARawFloatsPrintConcatenationOnEitherSideAndCastToStringRunCompiledWithTheInterpretersText) {
  GLTANG_REQUIRE_JIT_BACKEND();
  // Per value: a print; a string constant on the left and on the right; a parameter (no evidence of a
  // string, so the `+` and its print are emitted together, emit_add_fused) on either side; a map's
  // attribute on either side; a chain whose left part concatenates a constant (`t + "a"`, evidence);
  // a cast to string; two concatenations with a constant stored and joined; a local whose one store
  // is a string constant beside the float. Thirteen of a raw float's texts a value, all made in
  // compiled code (`x + "a"` is the one of the right-hand chain).
  Scenario sc = scenario(kFloatValues +
      "function f(a, t, m) { x = a * 1.0; i = 0; while (i < 1) { i = i + 1; }\n"
      "  print(x); print(\"|\"); print(\"v=\" + x); print(\"|\"); print(x + \"=v\"); print(\"|\");\n"
      "  print(t + x); print(\"|\"); print(x + t); print(\"|\"); print(m.name + x); print(\"|\"); print(x + m.name); print(\"|\");\n"
      "  print(t + \"a\" + x); print(\"|\"); print(x + \"a\" + t); print(\"|\"); s = x as string; print(s); print(\"|\");\n"
      "  y = \"w\" + x; z = x + \"w\"; print(y + z); print(\"|\"); l = \"k\"; u = l + x; print(u); print(\";\\n\"); return 0; }\n"
      "m = {name: \"n\"}; k = 0; while (k < " + std::to_string(kFloatValueCount) + ") { f(vals[k], \"t\", m); k += 1; }\n");
  Outcome plain, jit;
  expect_same(sc, &plain, &jit);
  ASSERT_FALSE(HasFailure());
  for (const char * text : {"|v=nan|nan=v|", "|v=-0.|", "|v=inf|", "|v=-inf|", "3.|v=3.|3.=v|", "|v=1000000000000000.|", "|v=9007199254740992.|",
           "0.1|v=0.1|", "|v=-0.000001|", "|v=0.|", "|tnan|nant|nnan|nann|tanan|nanat|nan|wnannanw|knan;", "179769313486231570"}) {
    EXPECT_NE(jit.raw.find(text), std::string::npos) << text << " in " << jit.raw;
  }
  EXPECT_EQ(jit.stats.exits_expected, 0u) << "no raw float was boxed for its consumer";
  EXPECT_EQ(jit.stats.exits_counted, 1u) << "the top level's, and no guard failed: each string beside a float was taken for one";
  EXPECT_EQ(jit.stats.values_boxed, 0u);
  EXPECT_EQ(jit.stats.raw_float_texts, 13u * kFloatValueCount) << "every one of a raw float's texts was made in compiled code, given the double";
  EXPECT_EQ(jit.stats.functions_discarded, 0u);
  EXPECT_EQ(plain.stats.raw_float_texts, 0u);
}

TEST(JitTemplates, ATemplateThatPrintsAndConcatenatesAComputedFloatIsCalledManyTimesWithNoExitAndIsNeverDiscarded) {
  GLTANG_REQUIRE_JIT_BACKEND();
  // `<%= %>` of a computed float, of a constant, a variable and an attribute beside it on either
  // side, of two chains and of a cast: the template's function 0 runs from its entry to its HALT in
  // compiled code at every call. Before story 4g its first print left at the designed box exit, and
  // the variable's `+` was a counted exit that discarded it at the eighth call. (The float is written
  // out each time: a template's variables are the template's globals, and a raw float stored in one
  // is still the designed box exit.)
  Scenario sc = scenario("use card; i = 0; while (i < 60) { print(card()); i = i + 1; }\n");
  sc.parts.push_back(card(
      "<% label = \"v=\"; item = {name: \"n\"}; k = 0; while (k < 3) { %>"
      "<%= k * 0.5 - 0.25 %>,<%= \"c=\" + (k * 0.5 - 0.25) %>,<%= k * 0.5 - 0.25 + \"=c\" %>,<%= label + (k * 0.5 - 0.25) %>,"
      "<%= k * 0.5 - 0.25 + label %>,<%= item.name + (k * 0.5 - 0.25) %>,<%= k * 0.5 - 0.25 + item.name %>,"
      "<%= label + \"a\" + (k * 0.5 - 0.25) %>,<%= (k * 0.5 - 0.25) as string %>,<%= item.name + (k * 0.5 - 0.25) + \"!\" %>;<% k += 1; } %>\n"));
  std::vector<CardState> seen;
  sc.after = watch_card(&seen);
  Outcome plain, jit;
  expect_same(sc, &plain, &jit);
  ASSERT_FALSE(HasFailure());
  const std::string one = "-0.25,c=-0.25,-0.25=c,v=-0.25,-0.25v=,n-0.25,-0.25n,v=a-0.25,-0.25,n-0.25!;"
                          "0.25,c=0.25,0.25=c,v=0.25,0.25v=,n0.25,0.25n,v=a0.25,0.25,n0.25!;"
                          "0.75,c=0.75,0.75=c,v=0.75,0.75v=,n0.75,0.75n,v=a0.75,0.75,n0.75!;\n";
  std::string expected;
  for (int i = 0; i < 60; ++i) {
    expected += one;
  }
  EXPECT_EQ(jit.raw, expected);
  ASSERT_EQ(seen.size(), 2u);
  EXPECT_EQ(seen[1].deopts, 0) << "no exit was charged to the template";
  EXPECT_EQ(seen[1].compiled, 1) << "it was still compiled after sixty calls";
  EXPECT_EQ(jit.stats.exits_expected, 0u);
  EXPECT_EQ(jit.stats.functions_discarded, 0u);
  EXPECT_EQ(jit.stats.raw_float_texts, 60u * 3u * 10u) << "ten of a raw float's texts in each of three iterations of each call";
}

TEST(JitTemplates, APrintedSumOfARawFloatAndAValueWordIsFloatArithmeticOrAConcatenationAsTheValueIsAndAnythingElseExits) {
  GLTANG_REQUIRE_JIT_BACKEND();
  // `print(v + x)` and `print(x + v)`, with v a parameter: the compiler cannot know which `+` it is,
  // so both are emitted with the print (emit_add_fused). A small integer and a float object are
  // float arithmetic, the sum printed raw; a string is the concatenation; anything else (a boxed
  // integer, null, an array) is the guard exit before the `+`, a counted one, and the interpreter
  // makes its value. Each of the three kinds is its own function, so that no call of one is let go
  // for another's exits.
  struct Case {
    const char * name;
    const char * values;
    uint64_t counted;  ///< The calls that exit at the guard.
  };
  const Case cases[] = {
      {"small integers", "[3, -4, 0, 576460752303423487]", 0},
      {"float objects", "[1.25, -0.0, \"1e308\" as float, \"5e-324\" as float]", 0},
      {"strings", "[\"s\", \"\", \"<b>\"]", 0},
      {"a boxed integer, null and an array", "[576460752303423488, null, [1]]", 3},
  };
  for (const Case & c : cases) {
    // The top level leaves first (kTopLevelLeaves, counted), so that its values are the interpreter's float objects.
    Scenario sc = scenario(std::string(kTopLevelLeaves) +
        "function f(v, a) { x = a * 1.0; i = 0; while (i < 1) { i = i + 1; } print(v + x); print(\"|\"); print(x + v); print(\";\"); return 0; }\n" +
        "vals = " + c.values + "; k = 0; while (k < vals.size) { f(vals[k], 0.5); k += 1; }\n");
    Outcome plain, jit;
    expect_same(sc, &plain, &jit);
    ASSERT_FALSE(HasFailure()) << c.name;
    EXPECT_EQ(jit.stats.exits_counted, 1u + c.counted) << c.name << ": the top level's exit, and one at the guard for each value that is no number or string";
    EXPECT_EQ(jit.stats.exits_expected, 0u) << c.name;
    EXPECT_EQ(jit.stats.functions_discarded, 0u) << c.name;
    EXPECT_GE(jit.stats.raw_float_texts, c.counted ? 0u : 2u) << c.name << ": the sums were printed in compiled code";
  }
}

TEST(JitTemplates, AStringTheScanCannotSeeInAVariableIsNoEvidenceAndOneItTakesWronglyExitsWithTheInterpretersAnswer) {
  GLTANG_REQUIRE_JIT_BACKEND();
  // A variable is taken for a string when every store of it the compiler scans stores a string
  // constant (build.c, scan_strings). A store that a jump lands on takes its value from more than
  // the constant before it, so `t = c ? 2 : "s"` is no evidence: beside a raw float, not printed at
  // once, `t + x` is float arithmetic, compiled for the integer with no exit. A store the scan does
  // not see (another function's) can make the guess wrong: the global then holds a number and the
  // concatenation's guard exits, counted, and the interpreter adds.
  {
    Scenario sc = scenario("function f(c, a) { x = a * 1.0; t = c ? 2 : \"s\"; i = 0; while (i < 1) { i = i + 1; } r = t + x; return r as int; }\n"
                           "k = 0; while (k < 10) { print(f(true, k)); print(\",\"); k += 1; }\n");
    Outcome plain, jit;
    expect_same(sc, &plain, &jit);
    ASSERT_FALSE(HasFailure());
    EXPECT_EQ(jit.stats.exits_counted, 0u) << "an integer from the merge is float arithmetic, compiled";
    EXPECT_EQ(jit.stats.functions_discarded, 0u);
  }
  {
    Scenario sc = scenario("label = \"v=\";\nfunction set() { global label; label = 5; return 0; }\n"
                           "function f(a) { global label; x = a * 1.0; i = 0; while (i < 1) { i = i + 1; } r = label + x; return r as string; }\n"
                           "print(f(1)); print(\",\"); set(); k = 0; while (k < 3) { print(f(k)); print(\",\"); k += 1; }\n");
    Outcome plain, jit;
    expect_same(sc, &plain, &jit);
    ASSERT_FALSE(HasFailure());
    EXPECT_EQ(jit.raw, "v=1.,5.,6.,7.,");
    EXPECT_EQ(jit.stats.exits_counted, 3u) << "the three calls after the number was stored left at the guard";
  }
}

TEST(JitTemplates, ARawFloatPrintedToTheHostsSinkIsTheSlowPathDeliveredAsTheInterpretersAndARefusalIsRolledBack) {
  GLTANG_REQUIRE_JIT_BACKEND();
  // A print delivered to the sink is never the fast path (output_deliver): every print of a raw float
  // goes through the native-table call, which is a GC point for that reason, among others (a refused
  // delivery makes the print's error, a heap object). The sink refuses its fifth delivery: that
  // print is rolled back, its value is the error, whose origin is the print's line, and the run goes on.
  Scenario sc = scenario(kFloatValues +
      "function f(n) { global vals;\n"
      "  r = null;\n"
      "  i = 0;\n"
      "  while (i < n) {\n"
      "    p = print(vals[i] * 1.0);\n"
      "    if (i == 4) { r = p; }\n"
      "    i = i + 1;\n"
      "  }\n"
      "  return r;\n"
      "}\n"
      "x = f(" + std::to_string(kFloatValueCount) + ");\nprint(x);\nx;\n");
  for (int refuse = 0; refuse < 2; ++refuse) {
    std::vector<Delivery> deliveries;
    deliveries.reserve(2);
    sc.before = [&](Context & context) {
      deliveries.emplace_back();
      deliveries.back().refuse_at = refuse ? 4 : -1;
      ASSERT_EQ(gltang_execution_set_output_sink(context.execution, sink_fn, &deliveries.back()), GLTANG_OK);
    };
    Outcome plain, jit;
    expect_same(sc, &plain, &jit);
    ASSERT_FALSE(HasFailure()) << refuse;
    ASSERT_EQ(deliveries.size(), 2u);
    EXPECT_EQ(deliveries[1].bytes, deliveries[0].bytes) << "compiled code's prints were delivered as the interpreter's";
    EXPECT_EQ(deliveries[1].calls, deliveries[0].calls);
    EXPECT_EQ(deliveries[0].bytes, jit.raw);
    EXPECT_EQ(jit.stats.raw_float_texts, kFloatValueCount);
    EXPECT_EQ(jit.stats.fast_prints, 0u) << "a delivered print is never the fast path";
    EXPECT_EQ(jit.stats.exits_expected, 0u);
    EXPECT_EQ(jit.stats.exits_counted, 1u) << "the top level's alone";
    if (refuse) {
      EXPECT_EQ(jit.raw.find("nan"), std::string::npos) << "the fifth print, of the NaN, was taken back: " << jit.raw;
      EXPECT_NE(jit.result.find("Host function failed"), std::string::npos) << jit.result;
      EXPECT_NE(jit.errors.find("page:8["), std::string::npos) << "the error's origin is the print's line: " << jit.errors;
    }
    else {
      EXPECT_NE(jit.raw.find("nan"), std::string::npos) << jit.raw;
    }
  }
}

TEST(JitTemplates, ARawFloatPrintedIntoAnOutputAtItsLimitIsTheSlowPathWhereItWouldNotFitItsTerminator) {
  GLTANG_REQUIRE_JIT_BACKEND();
  // Prints of a three-byte float text into one output: the first print grows it to 64 bytes (and
  // starts its segment), and each print whose bytes and terminator would pass the output's capacity
  // grows it again, by the slow path; every other one is the fast path. The count is the requirement
  // written out (texts_the_fast_path_takes), and ends on a print that fills the output to its last
  // byte but the terminator's, so that a room test one byte short is a count one too many.
  for (uint64_t n : {21u, 42u, 85u, 100u}) {
    Scenario sc = scenario("function f(n) { x = 0.5 * 3.0; i = 0; while (i < n) { print(x); i = i + 1; } return i; }\nf(" + std::to_string(n) + ");\n");
    Outcome plain, jit;
    expect_same(sc, &plain, &jit);  // not the heap objects: the interpreter boxes the float, compiled code does not
    ASSERT_FALSE(HasFailure()) << n;
    EXPECT_EQ(jit.raw, [&] { std::string s; for (uint64_t k = 0; k < n; ++k) { s += "1.5"; } return s; }()) << n;
    EXPECT_EQ(jit.stats.raw_float_texts, n);
    EXPECT_EQ(jit.stats.fast_prints, texts_the_fast_path_takes(std::vector<size_t>(n, 3))) << n;
  }
  EXPECT_EQ(texts_the_fast_path_takes(std::vector<size_t>(21, 3)), 20u) << "the 21st fills 63 bytes of 64, and fits";
  EXPECT_EQ(texts_the_fast_path_takes(std::vector<size_t>(22, 3)), 20u) << "the 22nd would need 67";
}

TEST(JitTemplates, ALongStringConcatenatedWithARawFloatPollsAsOftenAtTheSameIdentitiesAndAScopeThatRunsOutInsideStopsThere) {
  GLTANG_REQUIRE_JIT_BACKEND();
  // 40960 bytes beside a raw float, on either side (the parameter cast to string, which is evidence of
  // one): the concatenation paces by its bytes and polls inside the call, at the `+`, standing as the
  // interpreter's `+` of a string does. Every poll takes
  // the slow path and is compared with its identity (expect_same), and a template whose fuel runs out
  // inside such a `+` unwinds at the same poll on both tiers.
  Scenario sc = scenario(
      "function f(s, n) { x = n * 0.5; i = 0; r = 0; while (i < n) { a = (s as string) + x; b = x + (s as string); c = \"<\" + x + s; r = r + a.length + b.length + c.length; i = i + 1; } return r; }\n"
      "s = \"0123456789\"; for (k = 0; k < 12; k += 1) { s = s + s; }\nfor (j = 0; j < 3; j += 1) { y = f(s, 2); } print(y);\n");
  Outcome plain, jit;
  expect_same(sc, &plain, &jit);
  ASSERT_FALSE(HasFailure());
  EXPECT_EQ(jit.raw, std::to_string(2 * (3 * 40960 + 6 + 1)));
  EXPECT_EQ(jit.stats.exits_expected + jit.stats.exits_counted, 0u);
  EXPECT_EQ(jit.stats.raw_float_texts, 3u * 2u * 3u);
  EXPECT_GT(plain.polls, 3u * 2u * 3u * 10u) << "each `+` polled inside, about ten times";
  // The template's fuel swept across its run: some budget runs out inside the `+` of the float, the
  // compiled call having been made (its text counted) and the run unwound from inside it.
  bool inside = false;
  for (uint64_t fuel = 40; fuel <= 3000; fuel += 20) {
    Scenario tpl = scenario("use big; print(\"[\"); r = big(); print(\"]\"); print(\"after\");");
    Part big{"big", "<% s = \"0123456789\"; k = 0; while (k < 12) { s = s + s; k += 1; } %><%= (s + \"|\" + k * 0.5).length %>", fuel,
        GLTANG_SCOPE_SEGMENTS, Mode::Template};
    tpl.parts.push_back(big);
    Outcome tp, tj;
    expect_same(tpl, &tp, &tj);
    ASSERT_FALSE(HasFailure()) << fuel;
    inside = inside || (tj.stats.raw_float_texts == 1u && tj.stats.native_status_unwinds == 1u);
  }
  EXPECT_TRUE(inside) << "no budget ran out inside the compiled concatenation of the float";
}

TEST(JitTemplates, ARawFloatsTextWhoseAllocationTheMemoryBudgetRefusesFailsAsSomeInterpretedRunDoesAtEveryBudget) {
  GLTANG_REQUIRE_JIT_BACKEND();
  // Tiers agree on fuel, not on memory (AD-27): the interpreter boxes every float it computes and
  // compiled code boxes none, so at one budget the two refuse different allocations. What must hold
  // is that every way compiled code's print, concatenation and cast of a raw float fail is a way the
  // interpreter's fail: the same output, rolled back to the same byte, the same result and errors and
  // fuel. So the sweep runs both tiers over budgets from below the run's need to above it, and every
  // compiled outcome must be one some interpreted run had; and the sweep crossed the allocations of
  // the three operations (several outcomes) on both tiers.
  Scenario sc = scenario(
      "function f(n) { s = \"\"; x = 0.0; i = 0; while (i < n) { x = i * 0.5 + 0.25; print(x); print(\";\"); s = s + \"\" + x; t = (x * 3.0) as string; s = t + s; i = i + 1; } return s.length; }\n"
      "print(f(24));\n");
  sc.memory_reserve = 0;
  Outcome measured = run(sc, 0);
  Outcome compiled = run(sc, 1);
  ASSERT_TRUE(measured.finished);
  ASSERT_TRUE(compiled.finished);
  EXPECT_EQ(compiled.stats.raw_float_texts, 24u * 3u);
  EXPECT_EQ(compiled.stats.exits_expected + compiled.stats.exits_counted, 0u);
  // The peak is the context's making; what the run needs after it is far less. The sweep is from the
  // least budget a run can start in to the least at which each tier's run is whole (found by halving,
  // as a run's outcome only improves with memory), in steps of 64 bytes: the refusals fall in bands
  // whose edges are the heap's and the output's growth, tens of KiB apart, and compiled code (which
  // boxes nothing, but holds a pool of boxes for its rebuilds) needs a little less or a little more.
  const uint64_t floor = sweep_floor(sc, std::min(measured.memory_peak, compiled.memory_peak) / 4);
  auto least_whole = [&](long threshold, const std::string & whole) {
    uint64_t lo = floor, hi = std::max(measured.memory_peak, compiled.memory_peak) + 64;
    while (lo + 8 < hi) {
      const uint64_t mid = lo + (hi - lo) / 2;
      Scenario tight = sc;
      tight.memory_bytes = mid;
      (run(tight, threshold).key() == whole ? hi : lo) = mid;
    }
    return hi;
  };
  const uint64_t to = std::max(least_whole(0, measured.key()), least_whole(1, compiled.key())) + 64;
  std::set<std::string> interpreted, jitted;
  for (uint64_t budget = floor; budget <= to; budget += 64) {
    Scenario tight = sc;
    tight.memory_bytes = budget;
    interpreted.insert(run(tight, 0).key());
    jitted.insert(run(tight, 1).key());
  }
  for (const std::string & k : jitted) {
    EXPECT_TRUE(interpreted.count(k)) << "a compiled outcome no interpreted run had: " << k.substr(0, 400);
  }
  // Three outcomes at least on each tier: the run whole, its last print refused, and the prints of the
  // floats refused once the output must grow, each rolled back.
  EXPECT_GE(interpreted.size(), 3u) << "the sweep did not cross the allocations of the operations";
  EXPECT_GE(jitted.size(), 3u) << "nor on the compiled tier";
}

TEST(JitTemplates, WhereNativesCannotBeCalledARawFloatsPrintConcatenationAndCastStayExitsAsBeforeStory4g) {
  GLTANG_REQUIRE_JIT_BACKEND();
  // The three are calls of the table; with no table a print and a cast to string of a raw float are
  // each the designed box exit, as before story 4g, and a concatenation with a string constant leaves
  // at the constant, which with no table is not compiled either (an exit that counts).
  struct Case {
    const char * body;
    uint64_t expected, counted;
  };
  const Case cases[] = {
      {"print(x);", 2, 0},
      {"y = \"v=\" + x; print(y);", 0, 2},
      {"y = x as string; print(y);", 2, 0},
  };
  for (const Case & c : cases) {
    Scenario sc = scenario(std::string("function f(n) { x = n * 0.5; i = 0; while (i < 1) { i = i + 1; } ") + c.body + " return 0; }\nf(3); f(5);\n");
    sc.natives_off = true;
    Outcome plain, jit;
    expect_same(sc, &plain, &jit);
    ASSERT_FALSE(HasFailure()) << c.body;
    EXPECT_EQ(jit.stats.raw_float_texts, 0u) << c.body;
    EXPECT_EQ(jit.stats.exits_expected, c.expected) << c.body;
    EXPECT_EQ(jit.stats.exits_counted, c.counted) << c.body;
  }
}

#else  // JIT=no

TEST(JitTemplates, WithoutTheJitPrintsRunInTheInterpreterAndNothingIsCompiled) {
  Compiled page("function f(n) { i = 0; while (i < n) { print(i); i = i + 1; } return i; }\nf(5);\n", Mode::Script, "nojit.tang");
  ASSERT_TRUE(page.ok());
  Context context(page.program);
  ASSERT_TRUE(context.ok());
  ASSERT_TRUE(context.execute());
  EXPECT_EQ(context.raw(), "01234");
  GLTANG_JitStats st = context.jit_stats();
  EXPECT_EQ(st.output_calls, 0u);
  EXPECT_EQ(st.result_clears, 0u);
  EXPECT_EQ(st.functions_compiled, 0u);
  EXPECT_EQ(st.fast_prints, 0u);
  EXPECT_EQ(st.fast_attrs, 0u);
  // A template, whose text clears its result: still nothing compiled or counted.
  Compiled text("head<% if (1 < 2) { %>yes<% } %>tail", Mode::Template, "nojit-template.tang");
  ASSERT_TRUE(text.ok());
  Context tcontext(text.program);
  ASSERT_TRUE(tcontext.ok());
  ASSERT_TRUE(tcontext.execute());
  EXPECT_EQ(tcontext.raw(), "headyestail");
  GLTANG_JitStats tst = tcontext.jit_stats();
  EXPECT_EQ(tst.output_calls, 0u);
  EXPECT_EQ(tst.result_clears, 0u);
  EXPECT_EQ(tst.functions_compiled, 0u);
  EXPECT_EQ(tst.fast_prints, 0u);
  EXPECT_EQ(tst.fast_attrs, 0u);
}

#endif

int main(int argc, char ** argv) {
  ::testing::InitGoogleTest(&argc, argv);
  return RUN_ALL_TESTS();
}
