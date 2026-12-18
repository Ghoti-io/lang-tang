/**
 * @file
 *
 * The poll identity inside a host callback (AD-18, AD-23): the operation's function and offset,
 * extended by the dispatch step and the callback poll index, which runtime-core keeps in the guest
 * frame (GRCORE_CallbackPosition). Every poll of a run is recorded by the frame observer, on the
 * interpreter and with every function compiled, and a suspended callback's frame is carried through
 * a context snapshot.
 *
 * Copyright 2026 by Corey Pennycuff
 */

#include "../exec_harness.h"
#include "../observer.h"
#include "../watchdog.h"

#include <ghoti.io/lang-tang/handle.h>
#include <ghoti.io/lang-tang/type.h>

#include <string>
#include <tuple>
#include <vector>

using tt::Compiled;
using tt::Config;
using tt::Context;

namespace {

struct Types;

void poll(GLTANG_NativeCall * call, int times) {
  for (int i = 0; i < times; ++i) {
    EXPECT_EQ(gltang_call_poll(call, 1), GLTANG_OK);
  }
}

GLTANG_OpStatus answer(GLTANG_NativeCall * call, int64_t v) {
  gltang_call_return_integer(call, v);
  return GLTANG_OP_OK;
}

// `shy` polls once and declines `+`, so the right operand is asked (step 1).
GLTANG_OpStatus shy_add(GLTANG_NativeCall * call, void *, GLTANG_Handle, GLTANG_Handle, bool, bool) {
  poll(call, 1);
  return GLTANG_OP_DECLINE;
}
GLTANG_OpStatus eager_add(GLTANG_NativeCall * call, void *, GLTANG_Handle, GLTANG_Handle, bool, bool) {
  poll(call, 2);
  return answer(call, 7);
}
GLTANG_OpStatus eager_equal(GLTANG_NativeCall * call, void *, GLTANG_Handle, GLTANG_Handle, bool) {
  poll(call, 1);
  gltang_call_return_bool(call, true);
  return GLTANG_OP_OK;
}
GLTANG_OpStatus eager_print(GLTANG_NativeCall * call, void *, GLTANG_Handle) {
  poll(call, 1);
  return GLTANG_OP_DECLINE;
}
GLTANG_OpStatus eager_to_string(GLTANG_NativeCall * call, void *, GLTANG_Handle) {
  poll(call, 1);
  gltang_call_return_string(call, "E", 1, GLTANG_UNICODE_STRING_TYPE_TRUSTED);
  return GLTANG_OP_OK;
}

// `asker(f)`: `+` and a call ask for f, polling twice before and twice after.
GLTANG_OpStatus ask(GLTANG_NativeCall * call, GLTANG_Handle f) {
  poll(call, 2);
  EXPECT_EQ(gltang_call_guest(call, f, nullptr, 0, 0, GLTANG_Handle{0, 0}), GLTANG_OK);
  return GLTANG_OP_PENDING;
}
GLTANG_OpStatus asker_add(GLTANG_NativeCall * call, void *, GLTANG_Handle self, GLTANG_Handle, bool, bool) {
  GLTANG_Handle f;
  EXPECT_EQ(gltang_handle_custom_slot_get(call, self, 0, &f), GLTANG_OK);
  return ask(call, f);
}
GLTANG_OpStatus asker_call(GLTANG_NativeCall * call, void *, GLTANG_Handle self, const GLTANG_Handle *, size_t) {
  GLTANG_Handle f;
  EXPECT_EQ(gltang_handle_custom_slot_get(call, self, 0, &f), GLTANG_OK);
  return ask(call, f);
}
GLTANG_OpStatus continued(GLTANG_NativeCall * call, void *, GLTANG_Handle, GLTANG_Handle result) {
  poll(call, 2);
  gltang_call_return_handle(call, result);
  return GLTANG_OP_OK;
}
const GLTANG_Continuation kContinued[] = {{"continued", continued}};

// A value type whose `copy` polls once: the handle API makes it from inside another callback.
struct ValUser {
  const GLTANG_Type * type = nullptr;
};
GLTANG_OpStatus val_copy(GLTANG_NativeCall * call, void * user, GLTANG_Handle) {
  poll(call, 1);
  GLTANG_Handle h;
  if (gltang_handle_make_custom(call, static_cast<ValUser *>(user)->type, &h) != GLTANG_OK) {
    return GLTANG_OP_ERROR;
  }
  gltang_call_return_handle(call, h);
  return GLTANG_OP_OK;
}

// A cast that answers a long string whatever was asked for, and does not poll: the engine makes the
// string (polling as it goes) before it refuses it for its kind.
GLTANG_OpStatus wordy_cast(GLTANG_NativeCall * call, void *, GLTANG_Handle, GLTANG_CastTarget) {
  const std::string text(20000, 'x');
  gltang_call_return_string(call, text.data(), text.size(), GLTANG_UNICODE_STRING_TYPE_TRUSTED);
  return GLTANG_OP_OK;
}

struct Types {
  GLTANG_TypeRegistry * registry = nullptr;
  const GLTANG_Type * shy = nullptr;
  const GLTANG_Type * eager = nullptr;
  const GLTANG_Type * asker = nullptr;
  const GLTANG_Type * val = nullptr;
  const GLTANG_Type * wordy = nullptr;
  ValUser val_user;

  Types() {
    EXPECT_EQ(gltang_type_registry_create(&registry), GLTANG_OK);
    GLTANG_TypeDescriptor d = GLTANG_TYPE_DESCRIPTOR_INIT;
    d.header.name = "shy";
    d.table.add = shy_add;
    EXPECT_EQ(gltang_type_registry_add(registry, &d, &shy), GLTANG_OK);

    d = GLTANG_TYPE_DESCRIPTOR_INIT;
    d.header.name = "eager";
    d.table.add = eager_add;
    d.table.equal = eager_equal;
    d.table.print = eager_print;
    d.table.to_string = eager_to_string;
    EXPECT_EQ(gltang_type_registry_add(registry, &d, &eager), GLTANG_OK);

    d = GLTANG_TYPE_DESCRIPTOR_INIT;
    d.header.name = "asker";
    d.header.slot_count = 1;
    d.table.add = asker_add;
    d.table.call = asker_call;
    d.table.resumable_ops = (1u << GLTANG_TYPE_OP_ADD) | (1u << GLTANG_TYPE_OP_CALL);
    d.table.continuations = kContinued;
    d.table.continuation_count = 1;
    EXPECT_EQ(gltang_type_registry_add(registry, &d, &asker), GLTANG_OK);

    val_user.type = nullptr;
    d = GLTANG_TYPE_DESCRIPTOR_INIT;
    d.header.name = "val";
    d.header.user = &val_user;
    d.header.flags |= GRCORE_HOST_TYPE_VALUE;
    d.table.copy = val_copy;
    EXPECT_EQ(gltang_type_registry_add(registry, &d, &val), GLTANG_OK);
    val_user.type = val;

    d = GLTANG_TYPE_DESCRIPTOR_INIT;
    d.header.name = "wordy";
    d.table.cast = wordy_cast;
    EXPECT_EQ(gltang_type_registry_add(registry, &d, &wordy), GLTANG_OK);
  }
  ~Types() { gltang_type_registry_release(registry); }
  Types(const Types &) = delete;
  Types & operator=(const Types &) = delete;
};

bool make(GLTANG_NativeCall * call, const GLTANG_Type * type) {
  GLTANG_Handle h;
  if (gltang_handle_make_custom(call, type, &h) != GLTANG_OK) {
    return false;
  }
  gltang_call_return_handle(call, h);
  return true;
}
bool make_shy(GLTANG_NativeCall * call, void * t) { return make(call, static_cast<Types *>(t)->shy); }
bool make_eager(GLTANG_NativeCall * call, void * t) { return make(call, static_cast<Types *>(t)->eager); }
bool make_wordy(GLTANG_NativeCall * call, void * t) { return make(call, static_cast<Types *>(t)->wordy); }
bool make_val(GLTANG_NativeCall * call, void * t) { return make(call, static_cast<Types *>(t)->val); }
bool make_asker(GLTANG_NativeCall * call, void * t) {
  GLTANG_Handle h;
  GLTANG_Handle f;
  if (gltang_handle_make_custom(call, static_cast<Types *>(t)->asker, &h) != GLTANG_OK || gltang_call_arg(call, 0, &f) != GLTANG_OK
      || gltang_handle_custom_slot_set(call, h, 0, f) != GLTANG_OK) {
    return false;
  }
  gltang_call_return_handle(call, h);
  return true;
}

bool tick(GLTANG_NativeCall * call, void *) {
  poll(call, 3);
  gltang_call_return_integer(call, 1);
  return true;
}

// `nest(v)`: polls, stores a copy of v (its type's `copy` polls), polls again.
bool nest(GLTANG_NativeCall * call, void *) {
  poll(call, 1);
  GLTANG_Handle array;
  GLTANG_Handle v;
  EXPECT_EQ(gltang_handle_make_array(call, 1, &array), GLTANG_OK);
  EXPECT_EQ(gltang_call_arg(call, 0, &v), GLTANG_OK);
  EXPECT_EQ(gltang_handle_array_push(call, array, v), GLTANG_OK);
  poll(call, 1);
  gltang_call_return_integer(call, 1);
  return true;
}

// `each(f)`: a resumable native.
bool each(GLTANG_NativeCall * call, void *) {
  poll(call, 2);
  GLTANG_Handle f;
  EXPECT_EQ(gltang_call_arg(call, 0, &f), GLTANG_OK);
  EXPECT_EQ(gltang_call_guest(call, f, nullptr, 0, 0, GLTANG_Handle{0, 0}), GLTANG_OK);
  return true;
}

bool made(GLTANG_NativeCall * call, void *) {
  poll(call, 1);
  gltang_call_return_integer(call, 5);
  return true;
}

void install(Context & context, Types & types) {
  GLTANG_Library * lib = nullptr;
  ASSERT_EQ(gltang_library_create("t", &lib), GLTANG_OK);
  ASSERT_EQ(gltang_library_add_native(lib, "shy", make_shy, &types), GLTANG_OK);
  ASSERT_EQ(gltang_library_add_native(lib, "eager", make_eager, &types), GLTANG_OK);
  ASSERT_EQ(gltang_library_add_native(lib, "val", make_val, &types), GLTANG_OK);
  ASSERT_EQ(gltang_library_add_native(lib, "wordy", make_wordy, &types), GLTANG_OK);
  ASSERT_EQ(gltang_library_add_native(lib, "asker", make_asker, &types), GLTANG_OK);
  ASSERT_EQ(gltang_library_add_native(lib, "tick", tick, nullptr), GLTANG_OK);
  ASSERT_EQ(gltang_library_add_native(lib, "nest", nest, nullptr), GLTANG_OK);
  ASSERT_EQ(gltang_library_add_native(lib, "each", each, nullptr), GLTANG_OK);
  ASSERT_EQ(gltang_library_mark_resumable(lib, "each", kContinued, 1), GLTANG_OK);
  ASSERT_EQ(gltang_library_add_handle_factory(lib, "made", made, nullptr), GLTANG_OK);
  ASSERT_EQ(gltang_library_add_library(context.library(), lib), GLTANG_OK);
  gltang_library_release(lib);
  ASSERT_EQ(gltang_execution_attach_types(context.execution, types.registry), GLTANG_OK);
}

/// A poll made inside a callback: the line of its operation, then the step, the callback poll index
/// and the continuation.
typedef std::tuple<int, uint32_t, uint32_t, uint32_t> Site;

struct Observed {
  observer::Trace trace;
  std::string result;
  uint64_t compiled = 0;
};

Observed observe(const std::string & source, long threshold) {
  Observed run;
  Compiled page(source);
  EXPECT_TRUE(page.ok()) << page.error.message;
  if (!page.ok()) {
    return run;
  }
  Types types;
  Config config;
  config.jit_threshold = threshold;
  Context context(page.program, config);
  install(context, types);
  observer::Observer obs;
  EXPECT_EQ(obs.attach(context.context), GRCORE_OK);
  EXPECT_TRUE(context.execute()) << context.describe();
  run.result = context.describe();
  run.compiled = context.jit_stats().functions_compiled;
  run.trace = obs.trace;
  return run;
}

/// The callback polls of the innermost frame, in order.
std::vector<Site> sites(const observer::Trace & trace) {
  std::vector<Site> out;
  for (const observer::PollRecord & p : trace.polls) {
    EXPECT_TRUE(p.captured);
    if (!p.frames.empty() && p.frames[0].position.in_callback) {
      const GRCORE_CallbackPosition & c = p.frames[0].position;
      out.emplace_back(p.frames[0].line, c.step, c.poll_index, c.continuation);
    }
  }
  return out;
}

/// Runs `body` in a function, three times, on the interpreter and with every function compiled; checks
/// that the traces agree poll for poll and that one time's callback polls are `once`.
void expect_sites(const std::string & body, const std::vector<Site> & once) {
  const std::string source = "use t;\n"
                             "function g() { return 1; }\n"
                             "function f(s, e, v, a, g) { use t;\n" + body + "\nreturn 0; }\n"
                             "s = t.shy(); e = t.eager(); v = t.val(); a = t.asker(g);\n"
                             "i = 0; while (i < 3) { f(s, e, v, a, g); i += 1; }\n";
  Observed interpreted = observe(source, 0);
  Observed compiled = observe(source, 1);
  EXPECT_EQ(interpreted.result, compiled.result);
  observer::Divergence d;
  EXPECT_FALSE(observer::first_divergence(interpreted.trace, compiled.trace, &d)) << d.str();
#ifdef GLTANG_WITH_JIT
  EXPECT_GT(compiled.compiled, 0u);
#endif
  // The setup line makes its instances through natives that do not poll.
  std::vector<Site> expected;
  for (int i = 0; i < 3; ++i) {
    expected.insert(expected.end(), once.begin(), once.end());
  }
  EXPECT_EQ(sites(interpreted.trace), expected);
  EXPECT_EQ(sites(compiled.trace), expected);
}

// The body's first line is line 4 of the program.

TEST(PollIdentity, AReflectedOperatorIsAStepForEachOperandAndTheIndexCountsItsPolls) {
  expect_sites("x = s + e;", {{4, 0, 0, 0}, {4, 1, 0, 0}, {4, 1, 1, 0}});
}

TEST(PollIdentity, APrintThatDeclinesLeavesItsTextToTheSecondStep) {
  expect_sites("print(e);", {{4, 0, 0, 0}, {4, 1, 0, 0}});
}

TEST(PollIdentity, ANativesPollsAreStepZeroFromTheInterpreterAndFromCompiledCode) {
  expect_sites("x = t.tick();\ny = t.tick();", {{4, 0, 0, 0}, {4, 0, 1, 0}, {4, 0, 2, 0}, {5, 0, 0, 0}, {5, 0, 1, 0}, {5, 0, 2, 0}});
}

TEST(PollIdentity, AFactorysPollsAreNamedByTheUseThatCalledIt) {
  expect_sites("use t.made as m;", {{4, 0, 0, 0}});
}

TEST(PollIdentity, ACallbackMadeFromInsideAnotherCountsOnTheOutersIndex) {
  expect_sites("x = t.nest(v);", {{4, 0, 0, 0}, {4, 0, 1, 0}, {4, 0, 2, 0}});
}

// The index restarts at 0 in the continuation, and the continuation number (1 for the table's first
// entry, 0 for the callback's body) tells a continuation's poll from the body's of the same step and index.
TEST(PollIdentity, AContinuationCountsFromZeroAtItsRecordsStepUnderItsOwnNumber) {
  expect_sites("x = a();", {{4, 0, 0, 0}, {4, 0, 1, 0}, {4, 0, 0, 1}, {4, 0, 1, 1}});
  expect_sites("x = s + a;", {{4, 0, 0, 0}, {4, 1, 0, 0}, {4, 1, 1, 0}, {4, 1, 0, 1}, {4, 1, 1, 1}});
  expect_sites("t.each(g);", {{4, 0, 0, 0}, {4, 0, 1, 0}, {4, 0, 0, 1}, {4, 0, 1, 1}});
}

// Every element's `equal` runs inside one instruction, and the elements after it are compared by the
// engine, which polls as it goes: those polls are no callback's, so the step does not outlive it.
TEST(PollIdentity, AnEnginesOwnPollAfterACallbackIsNotTheCallbacks) {
  const std::string source = "use t;\n"
                             "s = [t.eager()] + [1] * 100000; r = [t.eager()] + [1] * 100000;\n"
                             "function f(a, b) { return a == b; }\n"
                             "f(s, r);\n";
  for (long threshold : {0l, 1l}) {
    Observed run = observe(source, threshold);
    size_t callback_at = SIZE_MAX;
    size_t engine_after = 0;
    for (size_t p = 0; p < run.trace.polls.size(); ++p) {
      const observer::FrameRecord & f = run.trace.polls[p].frames.at(0);
      if (f.line != 3) {
        continue;
      }
      if (f.position.in_callback) {
        callback_at = p;
      }
      else if (callback_at != SIZE_MAX) {
        ++engine_after;
      }
    }
    EXPECT_NE(callback_at, SIZE_MAX) << "threshold " << threshold;
    EXPECT_GT(engine_after, 0u) << "threshold " << threshold;
  }
}

// The same when the callback did not poll: the engine's poll after it still names the operation.
TEST(PollIdentity, AnEnginesPollWhileAnAnswerIsMadeNamesTheOperation) {
  const std::string source = "use t;\n"
                             "function f(p) {\n"
                             "  x = 1;\n"
                             "  return p as int; }\n"
                             "f(t.wordy());\n";
  for (long threshold : {0l, 1l}) {
    Observed run = observe(source, threshold);
    size_t at_the_cast = 0;
    for (const observer::PollRecord & p : run.trace.polls) {
      const observer::FrameRecord & f = p.frames.at(0);
      at_the_cast += f.line == 4 && !f.position.in_callback;
    }
    EXPECT_GT(at_the_cast, 0u) << "threshold " << threshold;
  }
}

/// The callback position of every frame, innermost first.
std::vector<Site> positions(const std::vector<observer::FrameRecord> & frames) {
  std::vector<Site> out;
  for (const observer::FrameRecord & f : frames) {
    out.emplace_back(f.position.in_callback, f.position.step, f.position.poll_index, f.position.continuation);
  }
  return out;
}

/// Pauses inside the callee that `operation` asked for, checks that the caller waits inside `step`, takes
/// an image, restores it into another context, and finishes both.
void snapshot_while_waiting(const std::string & operation, uint32_t step, long threshold) {
  const std::string source = "use t;\n"
                             "function g() { n = 0; while (n < 50) { n += 1; } return n; }\n"
                             "function f(s, a) { return " + operation + "; }\n"
                             "f(t.shy(), t.asker(g));\n";
  Compiled page(source);
  ASSERT_TRUE(page.ok()) << page.error.message;
  Types src_types;
  Config config;
  config.jit_threshold = threshold;
  config.fuel = 40;
  Context src(page.program, config);
  install(src, src_types);
  ASSERT_FALSE(src.execute());
  ASSERT_TRUE(src.paused());
  ASSERT_NE(gltang_vm_test_pending_depth(src.execution), 0u);
  std::vector<observer::FrameRecord> before;
  ASSERT_TRUE(observer::capture(src.context, &before));
  ASSERT_EQ(before.size(), 4u);  // g, the continuation record, f and the program
  // The record holds the step and the continuation it is for (1: the table's first); f waits inside the step.
  const std::vector<Site> waiting = {{0, 0, 0, 0}, {1, step, 0, 1}, {1, step, 0, 0}, {0, 0, 0, 0}};
  EXPECT_EQ(positions(before), waiting) << operation;

  GLTANG_Snapshot * snapshot = nullptr;
  ASSERT_EQ(gltang_snapshot_take(src.execution, &snapshot), GLTANG_OK);
  Types dst_types;
  Config dst_config;
  dst_config.jit_threshold = threshold;
  Context dst(page.program, dst_config);
  install(dst, dst_types);
  dst.attach();
  ASSERT_EQ(gltang_snapshot_restore(dst.execution, snapshot), GLTANG_OK);
  gltang_snapshot_release(snapshot);
  std::vector<observer::FrameRecord> after;
  ASSERT_TRUE(observer::capture(dst.context, &after));
  EXPECT_EQ(positions(after), waiting) << operation;

  observer::Observer obs;
  ASSERT_EQ(obs.attach(dst.context), GRCORE_OK);
  ASSERT_TRUE(dst.resume()) << dst.describe();
  EXPECT_EQ(dst.integer(), 50);
  const std::vector<Site> continuation = {{3, step, 0, 1}, {3, step, 1, 1}};
  EXPECT_EQ(sites(obs.trace), continuation) << operation;
}

TEST(PollIdentity, ASnapshotCarriesTheStepASuspendedCallbackWaitsAt) {
  for (long threshold : {0l, 1l}) {
    snapshot_while_waiting("a()", 0, threshold);
    snapshot_while_waiting("s + a", 1, threshold);
  }
}

}  // namespace

int main(int argc, char ** argv) {
  ::testing::InitGoogleTest(&argc, argv);
  return RUN_ALL_TESTS();
}
