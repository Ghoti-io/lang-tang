// Snapshots and the debugger for host-defined types (type.h, "Snapshots and the
// debugger"): an instance is written by its type's name, version and table hash,
// its slots as values and its raw bytes through the header's `encode`, and is
// restored by name among the destination's attached registries through its
// `decode`. A debugger shows an instance's slots, or its type's `inspect` text,
// and runs no other host code.
//
// Every round trip restores into a second set of types made from the same
// declarations, so that the destination finds its types by name and never by the
// source's pointers, as another process would.
//
// The types under test (each made by a native of the library `s`):
//   acct   a reference type with a finalizer, the hooks and `inspect`: two slots (1 weak) and sixteen bytes,
//          a balance and an id. Its `encode` writes the id before the balance, so that a restore that
//          copied the bytes as they were would read them swapped.
//   box    one slot and no raw bytes: it needs no hook.
//   raw    eight raw bytes and no hook: an image refuses it.
//   fussy  the hooks over eight bytes; `encode` refuses a negative value, and what `decode` does is set
//          by the test (Kit::restore_mode).

#include "exec_harness.h"
#include "test_helpers.h"
#include "watchdog.h"

#include <ghoti.io/lang-tang/bytecode.h>
#include <ghoti.io/lang-tang/type.h>

#include <cstdint>
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

using tt::Compiled;
using tt::Config;
using tt::Context;

namespace {

struct Acct {
  int64_t balance;
  int64_t id;
};

/// One process's types, and what their hooks saw.
struct Kit {
  GLTANG_TypeRegistry * registry = nullptr;
  const GLTANG_Type * acct = nullptr;
  const GLTANG_Type * box = nullptr;
  const GLTANG_Type * raw = nullptr;
  const GLTANG_Type * fussy = nullptr;
  const GLTANG_Type * link = nullptr;
  Context * context = nullptr;
  std::vector<int64_t> finalized;   ///< The ids of the accts finalized, in order.
  int snapshots = 0;                ///< `encode` calls.
  int restores = 0;                 ///< `decode` calls.
  int inspects = 0;                 ///< `inspect` calls.
  int other_calls = 0;              ///< Any other callback of these types.
  /// What fussy's `decode` does: 0 reads its value; 1 answers GRCORE_ERR_INVALID; 2 answers GRCORE_ERR_CORRUPT;
  /// 3 writes half its value and answers GRCORE_ERR_CORRUPT.
  int restore_mode = 0;
  bool acct_restore_fails = false;  ///< acct's `decode` writes its bytes and answers GRCORE_ERR_INVALID.

  struct Options {
    uint32_t acct_version = 1;
    bool acct_extra_operation = false;  ///< Declare `negate` too: the same name and version, another table.
    bool fussy = true;
    bool only_acct = false;             ///< Declare acct alone, so that the kit can be attached beside another.
  };
  Kit() : Kit(Options()) {}
  explicit Kit(const Options & o);
  ~Kit() { gltang_type_registry_release(registry); }
  Kit(const Kit &) = delete;
  Kit & operator=(const Kit &) = delete;
};

Kit * kit_of(void * user) {
  return static_cast<Kit *>(user);
}

GRCORE_Result acct_encode(const GRCORE_HostType * type, const void * bytes, uint8_t * out, size_t capacity, size_t * out_length) {
  Kit * k = kit_of(type->user);
  ++k->snapshots;
  EXPECT_EQ(type->byte_count, sizeof(Acct));
  *out_length = sizeof(Acct);
  if (capacity < sizeof(Acct)) {
    return GRCORE_ERR_LIMIT;
  }
  Acct a;
  std::memcpy(&a, bytes, sizeof a);
  std::memcpy(out, &a.id, sizeof a.id);
  std::memcpy(out + sizeof a.id, &a.balance, sizeof a.balance);
  return GRCORE_OK;
}

GRCORE_Result acct_decode(const GRCORE_HostType * type, const uint8_t * in, size_t length, void * bytes) {
  Kit * k = kit_of(type->user);
  ++k->restores;
  EXPECT_EQ(type->byte_count, sizeof(Acct));
  EXPECT_EQ(length, sizeof(Acct));
  if (length != sizeof(Acct)) {
    return GRCORE_ERR_CORRUPT;
  }
  Acct a;
  std::memcpy(&a.id, in, sizeof a.id);
  std::memcpy(&a.balance, in + sizeof a.id, sizeof a.balance);
  std::memcpy(bytes, &a, sizeof a);
  return k->acct_restore_fails ? GRCORE_ERR_INVALID : GRCORE_OK;
}

void acct_finalize(const GRCORE_HostType * type, void * bytes, size_t) {
  Acct a;
  std::memcpy(&a, bytes, sizeof a);
  kit_of(type->user)->finalized.push_back(a.id);
}

size_t acct_inspect(void * user, const void * bytes, size_t, char * buffer, size_t size) {
  ++kit_of(user)->inspects;
  Acct a;
  std::memcpy(&a, bytes, sizeof a);
  int n = std::snprintf(buffer, size, "#%lld balance %lld", static_cast<long long>(a.id), static_cast<long long>(a.balance));
  return n < 0 ? 0 : static_cast<size_t>(n);
}

/// A view a debugger must never ask for: to_string runs host code.
GLTANG_OpStatus acct_text(GLTANG_NativeCall *, void * user, GLTANG_Handle) {
  ++kit_of(user)->other_calls;
  return GLTANG_OP_DECLINE;
}

GLTANG_OpStatus acct_negate(GLTANG_NativeCall *, void * user, GLTANG_Handle) {
  ++kit_of(user)->other_calls;
  return GLTANG_OP_DECLINE;
}

GRCORE_Result fussy_encode(const GRCORE_HostType * type, const void * bytes, uint8_t * out, size_t capacity, size_t * out_length) {
  ++kit_of(type->user)->snapshots;
  int64_t v;
  std::memcpy(&v, bytes, sizeof v);
  *out_length = sizeof v;
  if (v < 0) {
    return GRCORE_ERR_INVALID;
  }
  if (capacity < sizeof v) {
    return GRCORE_ERR_LIMIT;
  }
  std::memcpy(out, &v, sizeof v);
  return GRCORE_OK;
}

GRCORE_Result fussy_decode(const GRCORE_HostType * type, const uint8_t * in, size_t length, void * bytes) {
  Kit * k = kit_of(type->user);
  ++k->restores;
  int64_t v = 0;
  switch (k->restore_mode) {
    case 1:
      return GRCORE_ERR_INVALID;
    case 2:
      return GRCORE_ERR_CORRUPT;
    case 3:
      // Half written, then refused: nothing is to read what the type did not finish.
      std::memcpy(bytes, in, length / 2u);
      return GRCORE_ERR_CORRUPT;
    default:
      if (length != sizeof v) {
        return GRCORE_ERR_CORRUPT;
      }
      std::memcpy(&v, in, sizeof v);
      std::memcpy(bytes, &v, sizeof v);
      return GRCORE_OK;
  }
}

const uint32_t kAcctWeak[] = {1};
const uint32_t kLinkWeak[] = {0};

Kit::Kit(const Options & o) {
  EXPECT_EQ(gltang_type_registry_create(&registry), GLTANG_OK);
  GLTANG_TypeDescriptor d = GLTANG_TYPE_DESCRIPTOR_INIT;
  d.header.name = "acct";
  d.header.version = o.acct_version;
  d.header.slot_count = 2;
  d.header.byte_count = sizeof(Acct);
  d.header.user = this;
  d.header.finalizer = acct_finalize;
  d.header.weak_slots = kAcctWeak;
  d.header.weak_slot_count = 1;
  d.header.encode = acct_encode;
  d.header.decode = acct_decode;
  d.table.inspect = acct_inspect;
  d.table.to_string = acct_text;
  if (o.acct_extra_operation) {
    d.table.negate = acct_negate;
  }
  EXPECT_EQ(gltang_type_registry_add(registry, &d, &acct), GLTANG_OK);
  if (o.only_acct) {
    return;
  }

  d = GLTANG_TYPE_DESCRIPTOR_INIT;
  d.header.name = "box";
  d.header.slot_count = 1;
  d.header.user = this;
  EXPECT_EQ(gltang_type_registry_add(registry, &d, &box), GLTANG_OK);

  d = GLTANG_TYPE_DESCRIPTOR_INIT;
  d.header.name = "raw";
  d.header.byte_count = 8;
  d.header.user = this;
  EXPECT_EQ(gltang_type_registry_add(registry, &d, &raw), GLTANG_OK);

  d = GLTANG_TYPE_DESCRIPTOR_INIT;
  d.header.name = "link";
  d.header.slot_count = 1;
  d.header.weak_slots = kLinkWeak;
  d.header.weak_slot_count = 1;
  d.header.user = this;
  EXPECT_EQ(gltang_type_registry_add(registry, &d, &link), GLTANG_OK);

  if (o.fussy) {
    d = GLTANG_TYPE_DESCRIPTOR_INIT;
    d.header.name = "fussy";
    d.header.byte_count = 8;
    d.header.user = this;
    d.header.encode = fussy_encode;
    d.header.decode = fussy_decode;
    EXPECT_EQ(gltang_type_registry_add(registry, &d, &fussy), GLTANG_OK);
  }
}

/// acct(balance, id)
bool n_acct(GLTANG_NativeCall * call, void * u) {
  Kit * k = kit_of(u);
  Acct a = {gltang_call_integer(call, 0), gltang_call_integer(call, 1)};
  GLTANG_Handle h;
  if (gltang_handle_make_custom(call, k->acct, &h) != GLTANG_OK ||
      gltang_handle_custom_write_bytes(call, h, 0, &a, sizeof a) != GLTANG_OK) {
    return false;
  }
  gltang_call_return_handle(call, h);
  return true;
}

/// box(v): a box holding v.
bool n_box(GLTANG_NativeCall * call, void * u) {
  GLTANG_Handle h, v;
  if (gltang_handle_make_custom(call, kit_of(u)->box, &h) != GLTANG_OK || gltang_call_arg(call, 0, &v) != GLTANG_OK ||
      gltang_handle_custom_slot_set(call, h, 0, v) != GLTANG_OK) {
    return false;
  }
  gltang_call_return_handle(call, h);
  return true;
}

/// link(v): a link whose one, weak, slot names v.
bool n_link(GLTANG_NativeCall * call, void * u) {
  GLTANG_Handle h, v;
  if (gltang_handle_make_custom(call, kit_of(u)->link, &h) != GLTANG_OK || gltang_call_arg(call, 0, &v) != GLTANG_OK ||
      gltang_handle_custom_slot_set(call, h, 0, v) != GLTANG_OK) {
    return false;
  }
  gltang_call_return_handle(call, h);
  return true;
}

bool n_raw(GLTANG_NativeCall * call, void * u) {
  GLTANG_Handle h;
  if (gltang_handle_make_custom(call, kit_of(u)->raw, &h) != GLTANG_OK) {
    return false;
  }
  gltang_call_return_handle(call, h);
  return true;
}

/// fussy(v)
bool n_fussy(GLTANG_NativeCall * call, void * u) {
  int64_t v = gltang_call_integer(call, 0);
  GLTANG_Handle h;
  if (gltang_handle_make_custom(call, kit_of(u)->fussy, &h) != GLTANG_OK ||
      gltang_handle_custom_write_bytes(call, h, 0, &v, sizeof v) != GLTANG_OK) {
    return false;
  }
  gltang_call_return_handle(call, h);
  return true;
}

/// set(x, i, v) and get(x, i): slot i of x (a weak slot reads its target).
bool n_set(GLTANG_NativeCall * call, void *) {
  GLTANG_Handle x, v;
  if (gltang_call_arg(call, 0, &x) != GLTANG_OK || gltang_call_arg(call, 2, &v) != GLTANG_OK) {
    return false;
  }
  return gltang_handle_custom_slot_set(call, x, static_cast<size_t>(gltang_call_integer(call, 1)), v) == GLTANG_OK;
}

bool n_get(GLTANG_NativeCall * call, void *) {
  GLTANG_Handle x, v;
  if (gltang_call_arg(call, 0, &x) != GLTANG_OK ||
      gltang_handle_custom_slot_get(call, x, static_cast<size_t>(gltang_call_integer(call, 1)), &v) != GLTANG_OK) {
    return false;
  }
  gltang_call_return_handle(call, v);
  return true;
}

/// bal(x) and id(x): an acct's bytes; deposit(x, n) adds n to its balance.
bool read_acct(GLTANG_NativeCall * call, Acct * a) {
  GLTANG_Handle x;
  return gltang_call_arg(call, 0, &x) == GLTANG_OK && gltang_handle_custom_read_bytes(call, x, 0, a, sizeof *a) == GLTANG_OK;
}

bool n_bal(GLTANG_NativeCall * call, void *) {
  Acct a;
  if (!read_acct(call, &a)) {
    return false;
  }
  gltang_call_return_integer(call, a.balance);
  return true;
}

bool n_id(GLTANG_NativeCall * call, void *) {
  Acct a;
  if (!read_acct(call, &a)) {
    return false;
  }
  gltang_call_return_integer(call, a.id);
  return true;
}

bool n_deposit(GLTANG_NativeCall * call, void *) {
  GLTANG_Handle x;
  Acct a;
  if (!read_acct(call, &a) || gltang_call_arg(call, 0, &x) != GLTANG_OK) {
    return false;
  }
  a.balance += gltang_call_integer(call, 1);
  if (gltang_handle_custom_write_bytes(call, x, 0, &a, sizeof a) != GLTANG_OK) {
    return false;
  }
  gltang_call_return_null(call);
  return true;
}

/// fval(x): a fussy's value.
bool n_fval(GLTANG_NativeCall * call, void *) {
  GLTANG_Handle x;
  int64_t v = 0;
  if (gltang_call_arg(call, 0, &x) != GLTANG_OK || gltang_handle_custom_read_bytes(call, x, 0, &v, sizeof v) != GLTANG_OK) {
    return false;
  }
  gltang_call_return_integer(call, v);
  return true;
}

bool n_collect(GLTANG_NativeCall * call, void * u) {
  EXPECT_EQ(grheap_collect(kit_of(u)->context->heap), GRHEAP_OK);
  gltang_call_return_null(call);
  return true;
}

/// finals(): how many accts this process has finalized.
bool n_finals(GLTANG_NativeCall * call, void * u) {
  gltang_call_return_integer(call, static_cast<int64_t>(kit_of(u)->finalized.size()));
  return true;
}

/// Adds the library `s` and attaches the kit's registry (unless `attach_types` is false).
void install(Context & context, Kit & kit, bool attach_types = true) {
  kit.context = &context;
  GLTANG_Library * s = nullptr;
  ASSERT_EQ(gltang_library_create("s", &s), GLTANG_OK);
  const struct {
    const char * name;
    GLTANG_NativeFn fn;
  } natives[] = {
    {"acct", n_acct}, {"box", n_box}, {"link", n_link}, {"raw", n_raw}, {"fussy", n_fussy}, {"set", n_set}, {"get", n_get},
    {"bal", n_bal}, {"id", n_id}, {"deposit", n_deposit}, {"fval", n_fval}, {"collect", n_collect}, {"finals", n_finals},
  };
  for (const auto & n : natives) {
    ASSERT_EQ(gltang_library_add_native(s, n.name, n.fn, &kit), GLTANG_OK);
  }
  ASSERT_EQ(gltang_library_add_library(context.library(), s), GLTANG_OK);
  gltang_library_release(s);
  if (attach_types) {
    ASSERT_EQ(gltang_execution_attach_types(context.execution, kit.registry), GLTANG_OK);
  }
}

Config paced(uint64_t fuel) {
  Config c;
  c.fuel = fuel;
  c.torture = 0;  // a test that collects says so
  return c;
}

/// The answer of `source` run to the end in one go.
std::string straight(const Compiled & compiled) {
  Kit kit;
  Context context(compiled.program, Config());
  install(context, kit);
  EXPECT_TRUE(context.execute()) << context.describe();
  std::string out = context.raw() + "|" + context.describe();
  kit.context = nullptr;
  return out;
}

/// The program pauses in its first loop, after making what it makes, and then uses it.
#define USE "use s; "

}  // namespace

// ---------------------------------------------------------------------------
// Registration and the hash
// ---------------------------------------------------------------------------

TEST(SnapshotTypes, ATypeDeclaresBothHooksOrNeither) {
  GLTANG_TypeRegistry * r = nullptr;
  ASSERT_EQ(gltang_type_registry_create(&r), GLTANG_OK);
  GLTANG_TypeDescriptor d = GLTANG_TYPE_DESCRIPTOR_INIT;
  d.header.name = "t";
  d.header.byte_count = 16;
  const GLTANG_Type * t = nullptr;
  d.header.encode = acct_encode;
  EXPECT_EQ(gltang_type_registry_add(r, &d, &t), GLTANG_ERR_INVALID) << "encode without decode";
  d.header.encode = nullptr;
  d.header.decode = acct_decode;
  EXPECT_EQ(gltang_type_registry_add(r, &d, &t), GLTANG_ERR_INVALID) << "decode without encode";
  d.header.encode = acct_encode;
  EXPECT_EQ(gltang_type_registry_add(r, &d, &t), GLTANG_OK);
  gltang_type_registry_release(r);
}

TEST(SnapshotTypes, TheHooksAndInspectArePartOfTheTableAsWhetherTheyAreThereAndNeverAsAddresses) {
  GLTANG_TypeRegistry * r = nullptr;
  ASSERT_EQ(gltang_type_registry_create(&r), GLTANG_OK);
  GLTANG_TypeDescriptor d = GLTANG_TYPE_DESCRIPTOR_INIT;
  d.header.byte_count = 16;
  const GLTANG_Type * none = nullptr;
  const GLTANG_Type * hooks = nullptr;
  const GLTANG_Type * view = nullptr;
  const GLTANG_Type * other_hooks = nullptr;
  d.header.name = "none";
  ASSERT_EQ(gltang_type_registry_add(r, &d, &none), GLTANG_OK);
  d.header.name = "hooks";
  d.header.encode = acct_encode;
  d.header.decode = acct_decode;
  ASSERT_EQ(gltang_type_registry_add(r, &d, &hooks), GLTANG_OK);
  // The same declaration with other functions, in another registry (the name is part of the hash): the same hash.
  GLTANG_TypeRegistry * r2 = nullptr;
  ASSERT_EQ(gltang_type_registry_create(&r2), GLTANG_OK);
  d.header.encode = fussy_encode;
  d.header.decode = fussy_decode;
  ASSERT_EQ(gltang_type_registry_add(r2, &d, &other_hooks), GLTANG_OK);
  d.header.name = "view";
  d.header.encode = nullptr;
  d.header.decode = nullptr;
  d.table.inspect = acct_inspect;
  ASSERT_EQ(gltang_type_registry_add(r, &d, &view), GLTANG_OK);
  EXPECT_EQ(gltang_type_table_hash(hooks), gltang_type_table_hash(other_hooks));
  EXPECT_NE(gltang_type_table_hash(none), gltang_type_table_hash(hooks));
  EXPECT_NE(gltang_type_table_hash(none), gltang_type_table_hash(view));
  EXPECT_NE(gltang_type_table_hash(hooks), gltang_type_table_hash(view));
  gltang_type_registry_release(r);
  gltang_type_registry_release(r2);
}

// ---------------------------------------------------------------------------
// Round trips
// ---------------------------------------------------------------------------

namespace {

/// Runs `source` paced by `fuel`, takes a snapshot at its first pause and restores it into a new execution with a
/// second kit; answers both ends' output and result, and the two kits.
struct Trip {
  std::string source_end;       ///< The source run, resumed to the end after the take.
  std::string restored_end;     ///< The restored run, resumed to the end.
  GLTANG_Result taken = GLTANG_ERR_INVALID;
  GLTANG_Result restored = GLTANG_ERR_INVALID;
};

Trip round_trip(const Compiled & compiled, uint64_t fuel, Kit & src_kit, Kit & dst_kit, bool dst_attach = true) {
  Trip trip;
  Context src(compiled.program, paced(fuel));
  install(src, src_kit);
  EXPECT_FALSE(src.execute());
  EXPECT_TRUE(src.paused()) << src.describe();
  GLTANG_Snapshot * snapshot = nullptr;
  trip.taken = gltang_snapshot_take(src.execution, &snapshot);
  if (trip.taken == GLTANG_OK) {
    Context dst(compiled.program, paced(GRCORE_UNLIMITED));
    install(dst, dst_kit, dst_attach);
    dst.attach();
    trip.restored = gltang_snapshot_restore(dst.execution, snapshot);
    gltang_snapshot_release(snapshot);
    if (trip.restored == GLTANG_OK) {
      EXPECT_TRUE(dst.resume()) << dst.describe();
      trip.restored_end = dst.raw() + "|" + dst.describe();
    }
    dst_kit.context = nullptr;
  }
  EXPECT_TRUE(src.finished_after_raising(GRCORE_UNLIMITED / 2)) << src.describe();
  trip.source_end = src.raw() + "|" + src.describe();
  src_kit.context = nullptr;
  return trip;
}

const char * kAccounts =
  USE "a = s.acct(10, 7); b = s.box(a); s.set(a, 0, [1, 2]); s.set(a, 1, b); c = s.acct(3, 8);\n"
  "i = 0; while (i < 100) { i += 1; }\n"
  "s.deposit(a, 5); print(s.bal(a)); print(\",\"); print(s.id(a)); print(\",\"); print(s.bal(c)); print(\",\"); print(s.id(c)); print(\";\");\n"
  "[s.get(b, 0) == a, s.get(a, 0), s.get(a, 1) == b, s.bal(s.get(b, 0))];";

}  // namespace

TEST(SnapshotRoundTrip, AnInstanceIsRestoredByNameWithItsSlotsAndTheBytesItsTypeWrote) {
  Compiled compiled(kAccounts);
  ASSERT_TRUE(compiled.ok());
  const std::string expected = straight(compiled);
  EXPECT_EQ(expected, "15,7,3,8;|[true, [1, 2], true, 15]");
  Kit src_kit, dst_kit;
  Trip trip = round_trip(compiled, 60, src_kit, dst_kit);
  ASSERT_EQ(trip.taken, GLTANG_OK);
  ASSERT_EQ(trip.restored, GLTANG_OK);
  EXPECT_EQ(trip.restored_end, expected);
  EXPECT_EQ(trip.source_end, expected) << "taking the image leaves the source's instances as they were";
  EXPECT_EQ(src_kit.snapshots, 2) << "one call per acct; a box has no bytes and no hook";
  EXPECT_EQ(dst_kit.restores, 2);
  EXPECT_EQ(src_kit.restores + dst_kit.snapshots, 0);
  EXPECT_EQ(src_kit.other_calls + dst_kit.other_calls + src_kit.inspects + dst_kit.inspects, 0);
}

TEST(SnapshotRoundTrip, EachRestoredFinalizableInstanceIsFinalizedOnceInItsOwnProcess) {
  // After the pause the program drops both accts and collects: each process finalizes its own two, once.
  Compiled compiled(USE "a = s.acct(1, 21); c = s.acct(2, 22); i = 0; while (i < 100) { i += 1; }\n"
                        "a = null; c = null; s.collect(); s.finals();");
  ASSERT_TRUE(compiled.ok());
  Kit src_kit, dst_kit;
  Trip trip = round_trip(compiled, 40, src_kit, dst_kit);
  ASSERT_EQ(trip.restored, GLTANG_OK);
  EXPECT_EQ(trip.restored_end, "|2");
  EXPECT_EQ(trip.source_end, "|2");
  EXPECT_EQ(src_kit.finalized, (std::vector<int64_t>{21, 22})) << "ids in the order the heap met them";
  std::vector<int64_t> dst = dst_kit.finalized;
  std::sort(dst.begin(), dst.end());
  EXPECT_EQ(dst, (std::vector<int64_t>{21, 22})) << "the restored bytes are what each finalizer reads";
}

TEST(SnapshotRoundTrip, AWeakSlotKeepsATargetReachableElsewhereAndLosesOneThatIsNot) {
  // a's weak slot names k (held by a global) or a box held by nothing else; the image keeps a weak target only where
  // something else reaches it, as a collection would. (A weak slot holds things stored by reference: a box, not an
  // array.)
  for (bool held : {true, false}) {
    std::string source = std::string(USE "a = s.acct(0, 1); k = s.box(9); s.set(a, 1, ") + (held ? "k" : "s.box(8)") +
                         "); i = 0; while (i < 100) { i += 1; }\n s.collect(); t = s.get(a, 1); t == null ? null : [s.get(t, 0)];";
    Compiled compiled(source);
    ASSERT_TRUE(compiled.ok());
    Kit src_kit, dst_kit;
    Trip trip = round_trip(compiled, 40, src_kit, dst_kit);
    ASSERT_EQ(trip.restored, GLTANG_OK) << source;
    EXPECT_EQ(trip.restored_end, held ? "|[9]" : "|null") << source;
    EXPECT_EQ(trip.source_end, held ? "|[9]" : "|null") << source;
  }
}

TEST(SnapshotRoundTrip, AnInstanceAtEveryPauseOfARunRestoresToTheSameAnswer) {
  // One image at every pause of a paced run, each restored and finished in a process of its own.
  Compiled compiled(USE "a = s.acct(10, 7); t = 0; for (j = 0; j < 20; j += 1) { s.deposit(a, j); b = s.box(a); t += s.bal(s.get(b, 0)); }\n"
                        "f = s.fussy(4); [t, s.bal(a), s.fval(f)];");
  ASSERT_TRUE(compiled.ok());
  const std::string expected = straight(compiled);
  Kit src_kit;
  Context src(compiled.program, paced(4));
  install(src, src_kit);
  bool finished = src.execute();
  size_t pauses = 0;
  while (!finished && src.paused()) {
    ++pauses;
    GLTANG_Snapshot * snapshot = nullptr;
    ASSERT_EQ(gltang_snapshot_take(src.execution, &snapshot), GLTANG_OK) << "pause " << pauses;
    {
      Kit dst_kit;
      Context dst(compiled.program, paced(GRCORE_UNLIMITED));
      install(dst, dst_kit);
      dst.attach();
      ASSERT_EQ(gltang_snapshot_restore(dst.execution, snapshot), GLTANG_OK) << "pause " << pauses;
      EXPECT_TRUE(dst.resume());
      EXPECT_EQ(dst.raw() + "|" + dst.describe(), expected) << "pause " << pauses;
      dst_kit.context = nullptr;
    }
    gltang_snapshot_release(snapshot);
    finished = src.finished_after_raising(4);
  }
  EXPECT_TRUE(finished);
  EXPECT_GT(pauses, 10u) << "the run pauses often enough to cut it at many places";
  EXPECT_EQ(src.raw() + "|" + src.describe(), expected);
  src_kit.context = nullptr;
}

namespace {

bool holds(const void * bytes, size_t size, const void * pattern, size_t length) {
  const unsigned char * p = static_cast<const unsigned char *>(bytes);
  for (size_t i = 0; i + length <= size; ++i) {
    if (std::memcmp(p + i, pattern, length) == 0) {
      return true;
    }
  }
  return false;
}

}  // namespace

TEST(SnapshotRoundTrip, NoTypePointerAndNoRawPayloadIsInTheImage) {
  // The take clears each payload's type pointer and raw bytes; the bytes are only what the type's hook wrote (the id
  // first). The balance and id are chosen to occur nowhere else.
  Compiled compiled(USE "a = s.acct(1234567890123, 987654321987); b = s.box(a); i = 0; while (true) { i += 1; }");
  ASSERT_TRUE(compiled.ok());
  Kit kit;
  Context context(compiled.program, paced(40));
  install(context, kit);
  context.execute();
  ASSERT_TRUE(context.paused());
  GLTANG_Snapshot * snapshot = nullptr;
  ASSERT_EQ(gltang_snapshot_take(context.execution, &snapshot), GLTANG_OK);
  const GRCORE_Snapshot * core = snapshot;  // the same type (execution.h)
  const Acct raw_payload = {1234567890123, 987654321987};
  const int64_t written[2] = {987654321987, 1234567890123};
  const uint64_t pointers[] = {reinterpret_cast<uint64_t>(kit.acct), reinterpret_cast<uint64_t>(kit.box),
                               reinterpret_cast<uint64_t>(kit.registry), reinterpret_cast<uint64_t>(&kit)};
  bool hook_bytes_seen = false;
  for (size_t b = 0; b < grcore_snapshot_blob_count(core); ++b) {
    const char * name = grcore_snapshot_blob_name(core, b);
    const void * bytes = nullptr;
    size_t size = 0;
    ASSERT_EQ(grcore_snapshot_blob(core, name, &bytes, &size), GRCORE_OK);
    for (uint64_t address : pointers) {
      EXPECT_FALSE(holds(bytes, size, &address, sizeof address)) << "a host address is in the " << name << " blob";
    }
    EXPECT_FALSE(holds(bytes, size, &raw_payload, sizeof raw_payload)) << "the raw bytes are in the " << name << " blob";
    hook_bytes_seen |= holds(bytes, size, written, sizeof written);
  }
  EXPECT_TRUE(hook_bytes_seen) << "what the hook wrote is in the image (the scan can see a pattern)";
  gltang_snapshot_release(snapshot);
  kit.context = nullptr;
}

// ---------------------------------------------------------------------------
// Refusals at the take
// ---------------------------------------------------------------------------

TEST(SnapshotRefusals, RawBytesWithNoHookRefuseTheTakeNamingTheType) {
  for (bool hold : {true, false}) {
    std::string source = std::string(USE "b = s.box(1); ") + (hold ? "r = s.raw();" : "r = 1;") + " i = 0; while (true) { i += 1; }";
    Compiled compiled(source);
    Kit kit;
    Context context(compiled.program, paced(40));
    install(context, kit);
    context.execute();
    ASSERT_TRUE(context.paused());
    GLTANG_Snapshot * snapshot = nullptr;
    GLTANG_Result taken = gltang_snapshot_take(context.execution, &snapshot);
    uint32_t version = 99;
    if (hold) {
      EXPECT_EQ(taken, GLTANG_ERR_UNSUPPORTED);
      EXPECT_EQ(snapshot, nullptr);
      EXPECT_EQ(gltang_snapshot_refused_type(context.execution), kit.raw);
      EXPECT_STREQ(gltang_snapshot_refused_type_name(context.execution, &version), "raw");
      EXPECT_EQ(version, 0u);
    }
    else {
      // The control: a box needs no hook.
      EXPECT_EQ(taken, GLTANG_OK);
      EXPECT_EQ(gltang_snapshot_refused_type(context.execution), nullptr);
      EXPECT_EQ(gltang_snapshot_refused_type_name(context.execution, &version), nullptr);
      EXPECT_EQ(version, 99u) << "nothing is written when nothing was refused";
      gltang_snapshot_release(snapshot);
    }
    kit.context = nullptr;
  }
}

TEST(SnapshotRefusals, AnEncodeThatRefusesRefusesTheTakeAndTheNextTakeForgetsIt) {
  Compiled compiled(USE "f = s.fussy(-1); i = 0; while (i < 30) { i += 1; } f = s.fussy(1); while (true) { i += 1; }");
  Kit kit;
  Context context(compiled.program, paced(20));
  install(context, kit);
  context.execute();
  ASSERT_TRUE(context.paused());
  GLTANG_Snapshot * snapshot = nullptr;
  EXPECT_EQ(gltang_snapshot_take(context.execution, &snapshot), GLTANG_ERR_UNSUPPORTED);
  EXPECT_EQ(gltang_snapshot_refused_type(context.execution), kit.fussy);
  EXPECT_STREQ(gltang_snapshot_refused_type_name(context.execution, nullptr), "fussy");
  ASSERT_FALSE(context.finished_after_raising(2000));
  ASSERT_TRUE(context.paused());
  // The negative one may still be in the heap, unreachable: an image carries only what is reachable.
  ASSERT_EQ(gltang_snapshot_take(context.execution, &snapshot), GLTANG_OK);
  EXPECT_EQ(gltang_snapshot_refused_type(context.execution), nullptr);
  EXPECT_EQ(gltang_snapshot_refused_type_name(context.execution, nullptr), nullptr);
  gltang_snapshot_release(snapshot);
  kit.context = nullptr;
}

// ---------------------------------------------------------------------------
// Refusals at the restore
// ---------------------------------------------------------------------------

namespace {

/// Takes an image of `source` at its first pause, then restores it into an execution with `dst_kit` (attached or not);
/// answers the restore's result and leaves the destination's refusal in `name`/`version`.
GLTANG_Result restore_into(const char * source, Kit & dst_kit, bool attach, std::string * name, uint32_t * version,
                           std::string * after = nullptr) {
  Compiled compiled(source);
  EXPECT_TRUE(compiled.ok());
  Kit src_kit;
  Context src(compiled.program, paced(40));
  install(src, src_kit);
  src.execute();
  EXPECT_TRUE(src.paused());
  GLTANG_Snapshot * snapshot = nullptr;
  EXPECT_EQ(gltang_snapshot_take(src.execution, &snapshot), GLTANG_OK);
  src_kit.context = nullptr;
  if (!snapshot) {
    return GLTANG_ERR_INVALID;
  }
  Context dst(compiled.program, paced(GRCORE_UNLIMITED));
  install(dst, dst_kit, attach);
  dst.attach();
  GLTANG_Result r = gltang_snapshot_restore(dst.execution, snapshot);
  gltang_snapshot_release(snapshot);
  const char * n = gltang_snapshot_refused_type_name(dst.execution, version);
  *name = n ? n : "";
  EXPECT_EQ(gltang_snapshot_refused_type(dst.execution), nullptr) << "a restore names by name only";
  if (after && r != GLTANG_OK) {
    // The destination is as it was: it runs the program from the start (with the types attached, if they were not).
    if (!attach) {
      EXPECT_EQ(gltang_execution_attach_types(dst.execution, dst_kit.registry), GLTANG_OK);
    }
    EXPECT_TRUE(dst.execute());
    *after = dst.raw() + "|" + dst.describe();
  }
  dst_kit.context = nullptr;
  return r;
}

const char * kOneAcct = USE "a = s.acct(5, 3); i = 0; while (i < 100) { i += 1; } s.bal(a);";
const char * kOneFussy = USE "f = s.fussy(6); i = 0; while (i < 100) { i += 1; } s.fval(f);";

}  // namespace

TEST(SnapshotRefusals, ARestoreWithoutTheTypeIsRefusedNamingItAndLeavesTheDestinationUsable) {
  Kit dst;
  std::string name, after;
  uint32_t version = 0;
  EXPECT_NE(restore_into(kOneAcct, dst, false, &name, &version, &after), GLTANG_OK);
  EXPECT_EQ(name, "acct");
  EXPECT_EQ(version, 1u);
  EXPECT_EQ(after, "|5");
  EXPECT_EQ(dst.restores, 0);
  EXPECT_EQ(dst.finalized, (std::vector<int64_t>{3})) << "only the fresh run's acct is finalized, never a refused one";
}

TEST(SnapshotRefusals, AFinalizableInstanceWhoseRestoreFailsIsNeverFinalized) {
  // The restore wrote acct's bytes and then answered false: the payload never got its type, so the destroy hook
  // runs no finalizer for it (and releases no registry it never retained).
  Kit dst;
  dst.acct_restore_fails = true;
  std::string name, after;
  uint32_t version = 0;
  EXPECT_NE(restore_into(kOneAcct, dst, true, &name, &version, &after), GLTANG_OK);
  EXPECT_EQ(name, "acct");
  EXPECT_EQ(dst.restores, 1);
  EXPECT_EQ(after, "|5");
  EXPECT_EQ(dst.finalized, (std::vector<int64_t>{3})) << "the fresh run's acct only";
}

TEST(SnapshotRefusals, AnotherVersionOrAnotherTableOfTheSameNameIsRefused) {
  {
    Kit::Options o;
    o.acct_version = 2;
    Kit dst(o);
    std::string name;
    uint32_t version = 0;
    EXPECT_NE(restore_into(kOneAcct, dst, true, &name, &version), GLTANG_OK);
    EXPECT_EQ(name, "acct");
    EXPECT_EQ(version, 1u) << "the version the image asked for";
    EXPECT_EQ(dst.restores, 0);
  }
  {
    Kit::Options o;
    o.acct_extra_operation = true;
    Kit dst(o);
    std::string name;
    uint32_t version = 0;
    EXPECT_NE(restore_into(kOneAcct, dst, true, &name, &version), GLTANG_OK);
    EXPECT_EQ(name, "acct");
    EXPECT_EQ(dst.restores, 0) << "a different table is never handed the bytes";
  }
  {
    // The control: the same declaration restores.
    Kit dst;
    std::string name;
    uint32_t version = 0;
    EXPECT_EQ(restore_into(kOneAcct, dst, true, &name, &version), GLTANG_OK);
    EXPECT_EQ(name, "");
    EXPECT_EQ(dst.restores, 1);
  }
}

TEST(SnapshotRefusals, ADecodeThatRefusesIsRefusedAndNothingIsFinalized) {
  for (int mode : {1, 2, 3, 0}) {
    Kit dst;
    dst.restore_mode = mode;
    std::string name, after;
    uint32_t version = 7;
    GLTANG_Result r = restore_into(kOneFussy, dst, true, &name, &version, &after);
    EXPECT_EQ(dst.restores, 1) << mode;
    if (mode == 0) {
      EXPECT_EQ(r, GLTANG_OK);
      EXPECT_EQ(name, "");
    }
    else {
      EXPECT_NE(r, GLTANG_OK) << mode;
      EXPECT_EQ(name, "fussy") << mode;
      EXPECT_EQ(version, 0u) << mode;
      EXPECT_EQ(after, "|6") << mode;
    }
  }
}

TEST(SnapshotRefusals, ASuccessfulRestoreForgetsTheRefusalOfAnEarlierOne) {
  Compiled compiled(kOneAcct);
  Kit src_kit;
  Context src(compiled.program, paced(40));
  install(src, src_kit);
  src.execute();
  ASSERT_TRUE(src.paused());
  GLTANG_Snapshot * snapshot = nullptr;
  ASSERT_EQ(gltang_snapshot_take(src.execution, &snapshot), GLTANG_OK);
  Kit::Options o;
  o.acct_version = 2;
  o.only_acct = true;
  Kit wrong(o);
  Kit right;
  {
    Context dst(compiled.program, paced(GRCORE_UNLIMITED));
    install(dst, wrong);
    // The second registry is attached after the refusal: the same execution then restores.
    dst.attach();
    EXPECT_NE(gltang_snapshot_restore(dst.execution, snapshot), GLTANG_OK);
    EXPECT_STREQ(gltang_snapshot_refused_type_name(dst.execution, nullptr), "acct");
    ASSERT_EQ(gltang_execution_attach_types(dst.execution, right.registry), GLTANG_OK);
    right.context = &dst;
    EXPECT_EQ(gltang_snapshot_restore(dst.execution, snapshot), GLTANG_OK);
    EXPECT_EQ(gltang_snapshot_refused_type_name(dst.execution, nullptr), nullptr);
    EXPECT_TRUE(dst.resume());
    EXPECT_EQ(dst.describe(), "5");
    wrong.context = right.context = nullptr;
  }
  gltang_snapshot_release(snapshot);
  src_kit.context = nullptr;
}

// ---------------------------------------------------------------------------
// The debugger
// ---------------------------------------------------------------------------

namespace {

/// What a debugger shows for each global of a paused run, by name.
std::vector<std::pair<std::string, std::string>> globals(Context & context) {
  std::vector<std::pair<std::string, std::string>> out;
  GRCORE_FrameWalk walk;
  EXPECT_EQ(grcore_frame_walk_begin(context.context, &walk), GRCORE_OK);
  GRCORE_AbstractFrame frame;
  EXPECT_TRUE(grcore_frame_walk_next(&walk, &frame));
  for (size_t s = 0; s < grcore_frame_scope_count(&frame); ++s) {
    GRCORE_ScopeInfo scope;
    EXPECT_EQ(grcore_frame_scope(&frame, s, &scope), GRCORE_OK);
    if (scope.kind != GRCORE_SCOPE_GLOBAL) {
      continue;
    }
    for (size_t i = 0; i < scope.variable_count; ++i) {
      GRCORE_Variable variable;
      EXPECT_EQ(grcore_frame_variable(&frame, s, i, &variable), GRCORE_OK);
      char text[256];
      size_t length = 0;
      EXPECT_EQ(grcore_engine_inspect(context.context, frame.engine, variable.kind, variable.value, text, sizeof text, &length), GRCORE_OK);
      out.emplace_back(variable.name, text);
    }
  }
  return out;
}

std::string shown(const std::vector<std::pair<std::string, std::string>> & g, const char * name) {
  for (const auto & [n, text] : g) {
    if (n == name) {
      return text;
    }
  }
  return "<absent>";
}

}  // namespace

TEST(SnapshotDebugger, AnInstanceShowsItsTypesViewOrItsSlotsAndRunsNoOtherHostCode) {
  Compiled compiled(USE "a = s.acct(12, 4); b = s.box(a); e = s.box(s.box([1, \"x\"])); r = s.raw(); i = 0; while (true) { i += 1; }");
  ASSERT_TRUE(compiled.ok());
  Kit kit;
  Context context(compiled.program, paced(60));
  install(context, kit);
  context.execute();
  ASSERT_TRUE(context.paused());
  auto g = globals(context);
  EXPECT_EQ(shown(g, "a"), "Custom: acct #4 balance 12");
  EXPECT_EQ(shown(g, "b"), "Custom: box [Custom: acct #4 balance 12]");
  EXPECT_EQ(shown(g, "e"), "Custom: box [Custom: box [[1, x]]]");
  EXPECT_EQ(shown(g, "r"), "Custom: raw []") << "raw bytes with no view are not shown";
  EXPECT_EQ(kit.inspects, 2) << "one view for a, one for b's slot";
  EXPECT_EQ(kit.other_calls + kit.snapshots + kit.restores, 0);
  kit.context = nullptr;
}

TEST(SnapshotDebugger, AWeakSlotShowsItsTargetAndNullOnceItIsCleared) {
  // With the heap's weak poison on, a weak slot's word in memory is masked, so only a view that reads it through the
  // heap shows the target (and the cleared mark as null).
  Compiled compiled(USE "k = s.box(3); l = s.link(k); i = 0; while (i < 30) { i += 1; } k = null; s.collect(); while (true) { i += 1; }");
  ASSERT_TRUE(compiled.ok());
  for (int poison : {0, 1}) {
    Kit kit;
    Config config = paced(20);
    config.weak_poison = poison;
    Context context(compiled.program, config);
    install(context, kit);
    context.execute();
    ASSERT_TRUE(context.paused());
    EXPECT_EQ(shown(globals(context), "l"), "Custom: link [Custom: box [3]]") << "poison " << poison;
    ASSERT_FALSE(context.finished_after_raising(5000));
    ASSERT_TRUE(context.paused());
    EXPECT_EQ(shown(globals(context), "l"), "Custom: link [null]") << "poison " << poison;
    kit.context = nullptr;
  }
}

int main(int argc, char ** argv) {
  ::testing::InitGoogleTest(&argc, argv);
  tt::install_watchdog(600);
  return RUN_ALL_TESTS();
}
