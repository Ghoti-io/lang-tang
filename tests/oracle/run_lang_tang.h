/**
 * @file
 *
 * lang-tang's side of the execution differential: a program run with the
 * default libraries and a generous fuel budget, and its output and result
 * reduced to the same verdict the oracle runner prints for ctang.
 *
 * The canonical result rule is the one in oracle_ctang.c, applied to
 * lang-tang's result accessors: a kind and a canonical text, so an error is
 * its kind and message and never the file and line it came from, and a
 * container is a count (an array also lists its elements one level deep).
 *
 * Nothing here includes ctang. It is shared by the oracle differential, the
 * differential fuzz run, and the tests that run the same programs on lang-tang
 * alone (so the lang-tang side is also exercised under GC torture, where the
 * child ctang is not the subject).
 *
 * Copyright 2026 by Corey Pennycuff
 */

#ifndef GHOTI_IO_GLTANG_TESTS_ORACLE_RUN_LANG_TANG_H
#define GHOTI_IO_GLTANG_TESTS_ORACLE_RUN_LANG_TANG_H

#include "exec_harness.h"
#include "observer.h"
#include "oracle/host_fixture.h"
#include "oracle/oracle.h"
#include "test_helpers.h"

#include <cstdio>

namespace oracle {

/// The fuel a differential run is given. Generous: a program that spends it is
/// a runaway, and lang-tang pauses where ctang would be killed (AD-16).
constexpr uint64_t kDifferentialFuel = 200000000;

inline const char * kind_text(GLTANG_ValueKind kind) {
  switch (kind) {
    case GLTANG_KIND_NULL: return "null";
    case GLTANG_KIND_BOOL: return "bool";
    case GLTANG_KIND_INTEGER: return "integer";
    case GLTANG_KIND_FLOAT: return "float";
    case GLTANG_KIND_STRING: return "string";
    case GLTANG_KIND_ARRAY: return "array";
    case GLTANG_KIND_MAP: return "map";
    case GLTANG_KIND_FUNCTION: return "function";
    case GLTANG_KIND_ERROR: return "error";
    case GLTANG_KIND_LIBRARY: return "library";
    case GLTANG_KIND_RNG: return "rng";
    case GLTANG_KIND_CUSTOM: return "custom";
  }
  return "other";
}

inline std::string hex_of(const std::string & bytes) {
  std::string out;
  char buf[4];
  for (unsigned char c : bytes) {
    std::snprintf(buf, sizeof(buf), "%02x", c);
    out += buf;
  }
  return out;
}

inline std::string float_text(double d) {
  char buf[64];
  std::snprintf(buf, sizeof(buf), "%.17g", d);
  return buf;
}

/// The canonical text of a scalar item, or the count of a container.
inline std::string item_text(const GLTANG_ResultItem & item) {
  switch (item.kind) {
    case GLTANG_KIND_BOOL: return item.boolean ? "true" : "false";
    case GLTANG_KIND_INTEGER: return std::to_string(item.integer);
    case GLTANG_KIND_FLOAT: return float_text(item.number);
    case GLTANG_KIND_STRING: return item.text ? std::string(item.text, item.length) : std::string();
    case GLTANG_KIND_ERROR: return gltang_error_kind_message(item.error);
    case GLTANG_KIND_ARRAY:
    case GLTANG_KIND_MAP: return std::to_string(item.size);
    default: return "";
  }
}

/// The result of a finished execution as (kind, canonical text).
inline void canonical_result(const GLTANG_Execution * execution, std::string * kind, std::string * text) {
  GLTANG_ValueKind k = gltang_execution_result_kind(execution);
  *kind = kind_text(k);
  switch (k) {
    case GLTANG_KIND_BOOL: *text = gltang_execution_result_bool(execution) ? "true" : "false"; break;
    case GLTANG_KIND_INTEGER: *text = std::to_string(gltang_execution_result_integer(execution)); break;
    case GLTANG_KIND_FLOAT: *text = float_text(gltang_execution_result_float(execution)); break;
    case GLTANG_KIND_STRING: {
      size_t length = 0;
      const char * t = gltang_execution_result_text(execution, &length);
      *text = t ? std::string(t, length) : std::string();
      break;
    }
    case GLTANG_KIND_ERROR: {
      GLTANG_ErrorKind ek = GLTANG_ERROR_KIND_COUNT;
      gltang_execution_result_error(execution, &ek, nullptr);
      *text = gltang_error_kind_message(ek);
      break;
    }
    case GLTANG_KIND_MAP: *text = std::to_string(gltang_execution_result_size(execution)); break;
    case GLTANG_KIND_ARRAY: {
      size_t n = gltang_execution_result_size(execution);
      *text = std::to_string(n) + "[";
      for (size_t i = 0; i < n; ++i) {
        GLTANG_ResultItem item;
        if (!gltang_execution_result_element(execution, i, &item)) {
          *text += "?";
          continue;
        }
        *text += std::string(i ? ";" : "") + kind_text(item.kind) + ":" + hex_of(item_text(item));
      }
      *text += "]";
      break;
    }
    default: text->clear(); break;
  }
}

/// How a lang-tang run came out, beyond the verdict, for the tests that look
/// at more than the comparison (a torture run checks the heap too).
struct LangTangRun {
  Verdict verdict = Verdict::reject();
  std::string error; ///< Why a harness-level failure (not a verdict) happened.
};

/// Why a threshold-1 rerun cannot be required to have made compiled calls, or
/// nullptr when it must: a build without the JIT, or a target without a native
/// backend, compiles nothing, and the rerun is then only the interpreter again.
/// (The context's native stack budget is the harness's default, 1 MiB, never
/// unlimited, which would compile no call either.)
inline const char * no_compiled_calls_reason() {
#ifdef GLTANG_WITH_JIT
  return ::jit_backend_present() ? nullptr : "this target has no native code backend";
#else
  return "built with JIT=no";
#endif
}

/// Compiles and runs `source` on lang-tang, as the corpus and the generator do.
/// `compiled_calls`, when given, is increased by the calls between compiled functions the run made. `fuel` is the budget and `jit_threshold` the tier-up threshold (-1: the
/// environment's, then the library's, 0: off, 1: every function at its first
/// poll); a run that spends the fuel, or is unwound with the limit, is `paused`. A program that does not compile is `reject`.
/// Runs a program to its verdict. `host` gives it the host fixture
/// (host_fixture.h): the library `h` and the type `point`.
inline Verdict lang_tang_run(const std::string & source, bool script, uint64_t fuel = kDifferentialFuel, long jit_threshold = -1,
    uint64_t * compiled_calls = nullptr, bool host = false) {
  tt::Compiled compiled(source, script ? tt::Mode::Script : tt::Mode::Template, "program.tang");
  if (compiled.result == GLTANG_ERR_FORMAT) {
    return Verdict::reject();
  }
  if (!compiled.ok()) {
    // Any other refusal of a program is not a verdict: a harness failure.
    throw std::runtime_error(std::string("lang-tang answered ") + gltang_result_string(compiled.result) + " to a compile");
  }
  tt::Config config;
  config.fuel = fuel;
  config.jit_threshold = jit_threshold;  // -1: the environment's, then the library's
  tt::Context context(compiled.program, config);
  if (!context.ok()) {
    throw std::runtime_error("lang-tang could not make a context");
  }
  if (host) {
    host::install(context.library(), context.execution);
  }
  context.attach();
  GRCORE_Result r = grcore_run(context.context, gltang_execution_entry, context.execution, &context.outcome);
  context.has_run = true;
  if (compiled_calls) {
    *compiled_calls += context.jit_stats().calls;
  }
  if (r == GRCORE_ERR_LIMIT || (r == GRCORE_OK && context.outcome == GRCORE_OUTCOME_PAUSED)) {
    return Verdict::paused();
  }
  if (r != GRCORE_OK) {
    throw std::runtime_error("lang-tang's run ended with core result " + std::to_string((int)r));
  }
  std::string kind, text;
  canonical_result(context.execution, &kind, &text);
  return Verdict::ran(context.rendered(), kind, text);
}

/// Like lang_tang_run, with the frame observer attached for the whole run so that the
/// trace holds, at each poll (the first `limit` of them; the rest are counted), the
/// frames with every float slot and variable as its 64 bits. The interpreter against
/// the JIT over a generated program is two of these (`jit_threshold` 0 and 1), compared
/// by observer::first_divergence, floats by bits and any two NaNs equal. The same fuel,
/// libraries and verdict rules as lang_tang_run.
inline Verdict lang_tang_run_traced(const std::string & source, bool script, long jit_threshold, observer::Trace * trace, size_t limit,
    uint64_t * compiled_calls = nullptr, size_t sample_every = 0, size_t sample_cap = 0, GLTANG_JitStats * jit_stats = nullptr, int torture = -1, int verify = -1,
    std::string * errors = nullptr) {
  tt::Compiled compiled(source, script ? tt::Mode::Script : tt::Mode::Template, "program.tang");
  if (compiled.result == GLTANG_ERR_FORMAT) {
    return Verdict::reject();
  }
  if (!compiled.ok()) {
    throw std::runtime_error(std::string("lang-tang answered ") + gltang_result_string(compiled.result) + " to a compile");
  }
  tt::Config config;
  config.fuel = kDifferentialFuel;
  config.jit_threshold = jit_threshold;
  config.torture = torture;
  config.verify = verify;
  tt::Context context(compiled.program, config);
  if (!context.ok()) {
    throw std::runtime_error("lang-tang could not make a context");
  }
  context.attach();
  if (errors) {
    // Every error is entered when it is created, so that the list says what each tier made, not
    // only the errors a program swallowed.
    if (gltang_execution_set_log_all_errors(context.execution, true) != GLTANG_OK) {
      throw std::runtime_error("lang-tang would not log every error");
    }
  }
  observer::Observer obs;
  obs.trace.limit = limit;
  obs.trace.sample_every = sample_every;
  obs.trace.sample_cap = sample_cap;
  obs.float_bits = &gltang_vm_test_float_bits;
  obs.float_text = &gltang_vm_test_float_text;
  if (obs.attach(context.context) != GRCORE_OK) {
    throw std::runtime_error("the frame observer could not be attached");
  }
  GRCORE_Result r = grcore_run(context.context, gltang_execution_entry, context.execution, &context.outcome);
  context.has_run = true;
  if (compiled_calls) {
    *compiled_calls += context.jit_stats().calls;
  }
  if (jit_stats) {
    *jit_stats = context.jit_stats();
  }
  *trace = std::move(obs.trace);
  if (errors) {
    // The error list, in order, as the JIT harness reads it: the tiers must agree on it.
    errors->clear();
    for (size_t i = 0; i < context.error_count(); ++i) {
      auto e = context.error(i);
      *errors += e.template_name() + ":" + std::to_string(e.e.line) + "[" + e.chain_text() + "]" + std::to_string((int)e.e.how) + ":" + e.message() + ";";
    }
  }
  if (r == GRCORE_ERR_LIMIT || (r == GRCORE_OK && context.outcome == GRCORE_OUTCOME_PAUSED)) {
    return Verdict::paused();
  }
  if (r != GRCORE_OK) {
    throw std::runtime_error("lang-tang's run ended with core result " + std::to_string((int)r));
  }
  std::string kind, text;
  canonical_result(context.execution, &kind, &text);
  return Verdict::ran(context.rendered(), kind, text);
}

}  // namespace oracle

#endif
