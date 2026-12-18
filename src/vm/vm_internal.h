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
 * The inside of the interpreter: the value encoding, the heap objects, the
 * execution, and the operations the dispatch loop calls.
 *
 * Nothing here is public. The encoding and the layouts are documented in
 * documentation/design.md, with the alternatives that were rejected.
 *
 * Rules every function in the vm directory follows:
 *
 *  - A value is one 64-bit word (::GLTANG_Value). Never keep a value, or a
 *    pointer into a heap object, in a C variable across a GC point (an
 *    allocation, a poll, or anything that calls one) unless it is read again
 *    from where the collector can reach it afterwards: a frame slot, an
 *    execution root or a temporary root. The collector keeps such an object
 *    alive, and a collector that moves objects (runtime-heap's relocation
 *    torture is one, AD-12, AD-28) rewrites the slot and not your variable. So
 *    an operation that allocates twice holds what it needs after the first
 *    allocation with gltang_vm_temp_push, and takes it from
 *    gltang_vm_temp_at after the second. A pointer into an object (a string's
 *    bytes, an array's storage) is derived again after every poll in a loop.
 *  - A pointer stored into a heap object goes through grheap_store*; so does
 *    every other write to a slot the object's trace function reports,
 *    integers included, because barrier-verify compares the slot with the last
 *    value written through the barrier.
 *  - An operation returns a ::GLTANG_Value. The sentinel ::GLTANG_V_UNWIND
 *    means a runtime poll decided the run must stop; everything else,
 *    including every error, is a value and the program goes on.
 */

#ifndef GHOTI_IO_GLTANG_VM_VM_INTERNAL_H
#define GHOTI_IO_GLTANG_VM_VM_INTERNAL_H

#include <ghoti.io/lang-tang/macros.h>

#include <assert.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <ghoti.io/lang-tang/ast/astNodeCast.h>
#include <ghoti.io/lang-tang/bytecode.h>
#include <ghoti.io/cutil/random.h>
#include <ghoti.io/lang-tang/execution.h>
#include <ghoti.io/lang-tang/handle.h>
#include <ghoti.io/lang-tang/library.h>
#include <ghoti.io/runtime-core/b/seeds.h>
#include <ghoti.io/lang-tang/value.h>
#include <ghoti.io/runtime-core/a/activation.h>
#include <ghoti.io/runtime-core/a/budget_scope.h>
#include <ghoti.io/runtime-core/a/engine.h>
#include <ghoti.io/runtime-core/a/frame.h>
#include <ghoti.io/runtime-core/a/stack.h>
#include <ghoti.io/runtime-core/a/unwind.h>
#include <ghoti.io/runtime-core/b/budget.h>
#include <ghoti.io/runtime-core/b/context.h>
#include <ghoti.io/runtime-core/b/poll.h>
#include <ghoti.io/runtime-core/a/call_request.h>
#include <ghoti.io/runtime-core/a/continuation.h>
#include <ghoti.io/runtime-core/b/request.h>
#include <ghoti.io/runtime-core/b/roots.h>
#include <ghoti.io/runtime-core/b/run.h>
#include <ghoti.io/runtime-core/b/snapshot.h>
#include <ghoti.io/runtime-heap/heap.h>
#include <ghoti.io/runtime-heap/host.h>
#include <ghoti.io/runtime-heap/weak.h>
#include <ghoti.io/runtime-heap/image.h>
#include <ghoti.io/runtime-heap/roots.h>
#include <ghoti.io/runtime-heap/store.h>
#include <ghoti.io/runtime-heap/type.h>
#include "../compile/program_internal.h"
#include "../library/library_internal.h"
#include "../library/types_internal.h"
#include "string_layout.h"

/** @brief One output segment: bytes from `offset` carry `type`. */
typedef struct GLTANG_OutputSegment {
  size_t offset;
  GLTANG_String_Type type;
} GLTANG_OutputSegment;


// ---------------------------------------------------------------------------
// The value encoding
// ---------------------------------------------------------------------------

/** @brief A value: one 64-bit word. */
typedef uint64_t GLTANG_Value;

/*
 * The low four bits are the tag. Heap objects are 16-byte aligned, so a
 * pointer has all four clear and is its own word, and zero is both the null
 * pointer and the null value: a frame slot, a heap payload and a map entry
 * start out as null.
 *
 *   ....0000  pointer to a heap payload, or null when the word is 0
 *   nnnn0001  integer, 60 bits signed; the rest are boxed
 *   ...b0010  boolean: 0x02 false, 0x12 true
 *   iiii0011  function value: the function index in the upper bits
 *   00000100  never a value: GLTANG_V_WEAK_CLEARED, kept in a weak slot the
 *             collector cleared (custom.c), and read as null
 *   ....1111  never a value: GLTANG_V_UNWIND (0x0F), and the word compiled
 *             code returns at a HALT (jit.h, the HALT's index above the tag)
 */
#define GLTANG_V_NULL ((GLTANG_Value)0)
#define GLTANG_V_FALSE ((GLTANG_Value)0x02)
#define GLTANG_V_TRUE ((GLTANG_Value)0x12)
#define GLTANG_V_UNWIND ((GLTANG_Value)0x0F)

#define GLTANG_TAG_MASK ((GLTANG_Value)0x0F)
#define GLTANG_TAG_INTEGER ((GLTANG_Value)0x01)
#define GLTANG_TAG_BOOL ((GLTANG_Value)0x02)
#define GLTANG_TAG_FUNCTION ((GLTANG_Value)0x03)

#define GLTANG_SMALL_INT_MAX ((int64_t)(((uint64_t)1 << 59) - 1))
#define GLTANG_SMALL_INT_MIN (-GLTANG_SMALL_INT_MAX - 1)

static inline bool gltang_v_is_object(GLTANG_Value v) {
  return v != 0 && (v & GLTANG_TAG_MASK) == 0;
}
static inline bool gltang_v_is_small_int(GLTANG_Value v) {
  return (v & GLTANG_TAG_MASK) == GLTANG_TAG_INTEGER;
}
static inline bool gltang_v_is_bool(GLTANG_Value v) {
  return (v & GLTANG_TAG_MASK) == GLTANG_TAG_BOOL;
}
static inline bool gltang_v_is_function(GLTANG_Value v) {
  return (v & GLTANG_TAG_MASK) == GLTANG_TAG_FUNCTION;
}
static inline GLTANG_Value gltang_v_from_bool(bool b) {
  return b ? GLTANG_V_TRUE : GLTANG_V_FALSE;
}
static inline GLTANG_Value gltang_v_from_small_int(int64_t n) {
  return ((GLTANG_Value)n << 4) | GLTANG_TAG_INTEGER;
}
static inline int64_t gltang_v_small_int(GLTANG_Value v) {
  return (int64_t)v >> 4;
}
static inline GLTANG_Value gltang_v_from_function(uint64_t index) {
  return (index << 4) | GLTANG_TAG_FUNCTION;
}
static inline uint64_t gltang_v_function_index(GLTANG_Value v) {
  return v >> 4;
}

// ---------------------------------------------------------------------------
// Heap objects. Every payload starts with its kind.
// ---------------------------------------------------------------------------

typedef enum {
  GLTANG_OBJ_INTEGER = 1,   ///< An integer that does not fit the inline form.
  GLTANG_OBJ_FLOAT,         ///< A double.
  GLTANG_OBJ_STRING,        ///< A GLTANG_StringBlock.
  GLTANG_OBJ_ARRAY,         ///< The header of an array.
  GLTANG_OBJ_ARRAY_STORE,   ///< An array's element storage.
  GLTANG_OBJ_MAP,           ///< The header of a map.
  GLTANG_OBJ_MAP_STORE,     ///< A map's entries and index.
  GLTANG_OBJ_ERROR,         ///< An error value.
  GLTANG_OBJ_LIBRARY,       ///< A library: a pointer to a sealed GLTANG_Library.
  GLTANG_OBJ_NATIVE,        ///< A native function, perhaps bound to a value.
  GLTANG_OBJ_TEMPLATE,      ///< A template: a pointer to its library member.
  GLTANG_OBJ_RNG,           ///< A random number generator, its state inline.
  GLTANG_OBJ_CUSTOM         ///< An instance of a host-defined type (custom.c).
} GLTANG_ObjectKind;

typedef struct GLTANG_IntegerObject {
  uint32_t kind;
  uint32_t reserved;
  int64_t value;
} GLTANG_IntegerObject;

typedef struct GLTANG_FloatObject {
  uint32_t kind;
  uint32_t reserved;
  double value;
} GLTANG_FloatObject;

typedef struct GLTANG_ArrayStore {
  uint32_t kind;
  uint32_t reserved;
  uint64_t capacity;
  GLTANG_Value slots[];
} GLTANG_ArrayStore;

typedef struct GLTANG_ArrayObject {
  uint32_t kind;
  uint32_t reserved;
  uint64_t length;
  // A union so that the collector's barrier can be handed the address of a
  // plain `void *` slot without a pointer-type cast.
  union {
    void * raw;
    GLTANG_ArrayStore * typed;
  } store;
} GLTANG_ArrayObject;

typedef struct GLTANG_MapStore {
  uint32_t kind;
  uint32_t reserved;
  uint64_t capacity;     ///< Entries.
  uint64_t index_size;   ///< Index cells; a power of two.
  GLTANG_Value slots[];  ///< key, value for each entry; then the index.
} GLTANG_MapStore;

typedef struct GLTANG_MapObject {
  uint32_t kind;
  uint32_t reserved;
  uint64_t count;
  union {
    void * raw;
    GLTANG_MapStore * typed;
  } store;
} GLTANG_MapObject;

/** @brief Set in GLTANG_ErrorObject::flags once the error is in the error list. */
#define GLTANG_ERROR_FLAG_LOGGED 1u

typedef struct GLTANG_ErrorObject {
  uint32_t kind;
  uint32_t error_kind;
  uint32_t function;
  uint32_t offset;
  uint32_t program;  ///< Index into the execution's programs: where `function` is.
  uint32_t flags;
} GLTANG_ErrorObject;

/** @brief A library as a value. The library is kept alive by the execution. */
typedef struct GLTANG_LibraryObject {
  uint32_t kind;
  uint32_t reserved;
  const GLTANG_Library * library;
} GLTANG_LibraryObject;

/**
 * @brief A native function as a value: a host function (`member`), or one of the
 *   engine's own (`builtin`), possibly bound to a value (a generator's method).
 */
/** @brief GLTANG_NativeObject::builtin: the native is marked resumable (its member says so): a call takes the resumable entry (libvalue.c). */
#define GLTANG_NATIVE_RESUMABLE_BIT 0x80000000u

typedef struct GLTANG_NativeObject {
  uint32_t kind;
  uint32_t builtin;                     ///< GLTANG_BuiltinId, or 0 for a host function; with GLTANG_NATIVE_RESUMABLE_BIT set for a resumable one.
  const GLTANG_LibraryMember * member;  ///< The host function's member.
  GLTANG_Value bound;                   ///< Traced; the receiver of a method.
} GLTANG_NativeObject;

/** @brief A template as a value. */
typedef struct GLTANG_TemplateObject {
  uint32_t kind;
  uint32_t reserved;
  const GLTANG_LibraryMember * member;
} GLTANG_TemplateObject;

/** @brief A generator: std::mt19937_64's state, inline. */
typedef struct GLTANG_RngObject {
  uint32_t kind;
  uint32_t is_global;
  uint64_t seed;
  GCU_Random_MT64_State state;
} GLTANG_RngObject;

/**
 * @brief An instance of a host-defined type (type.h): runtime-heap's host
 *   instance (`ghoti.io/runtime-heap/host.h`), the same object every engine's
 *   instances are.
 *
 * `engine_word` is the object kind (GLTANG_OBJ_CUSTOM), first as every object's
 * kind is, and `engine_flags` the GLTANG_CUSTOM_FLAG_* bits. `type` is the
 * GLTANG_Type's `heap_header` (gltang_custom_type), registered with the heap
 * when the registry was attached, and NULL once the instance is finalized or
 * while a restore has not typed it. Its value words follow the header, placed
 * by runtime-core's slot placement (strong slots first, then the weak ones as
 * the weak range), then the raw bytes. The heap's hooks trace the strong slots
 * from the counts in the header, so a module writes no trace function
 * (AD-11); the weak slots are the heap's weak range, and the raw bytes are
 * never traced. The payload is zero-filled when it is made: every slot null,
 * every byte zero.
 */
typedef GRHEAP_HostInstance GLTANG_CustomObject;

/*
 * A suspended host callback (AD-23) leaves runtime-core's continuation record
 * on the guest stack (a/continuation.h); pending.c is this engine's use of it.
 * The record's callback id is the GLTANG_TypeOp that asked
 * (GLTANG_TYPE_OP_COUNT for a native), with GLTANG_CALLBACK_CHAINED when its
 * value is the result of the call the record below it waits for (a native or a
 * callable instance in the middle of a chain) and not an instruction's.
 */
#define GLTANG_CALLBACK_OP_MASK 0xFFu
#define GLTANG_CALLBACK_CHAINED 0x100u
/** @brief A record's saved values, in order; a chained record's operands (the call it continues) follow. */
#define GLTANG_SAVED_STATE 0u    ///< The state the callback named.
#define GLTANG_SAVED_OWNER 1u    ///< What asked: the instance (the operation's `self`), or the native's value.
#define GLTANG_SAVED_DELIVER 2u  ///< GLTANG_Execution::deliver_frame as it was before this record's callee.
#define GLTANG_SAVED_FIXED 3u
/** @brief Most operands of a call a chained record continues: the callee and its arguments. */
#define GLTANG_CHAIN_OPERANDS_MAX (1u + GLTANG_GUEST_CALL_ARGS_MAX)

/**
 * @brief What the continuation in progress was read from: a record's values, copied
 *   before core popped it (grcore_continuation_resume), and roots while
 *   GLTANG_Execution::resume_active is set. Never present at a pause: the
 *   instruction run again consumes it before its next poll of the guest frame.
 */
typedef struct GLTANG_Resumption {
  uint8_t op;                  ///< The GLTANG_TypeOp that asked; GLTANG_TYPE_OP_COUNT for a native.
  uint32_t step;               ///< The callback's dispatch step.
  uint32_t continuation;       ///< Index into the owner's continuation table.
  uint32_t operand_count;      ///< Chained only: operands of the call to run again.
  GLTANG_Value owner;
  GLTANG_Value state;
  GLTANG_Value result;         ///< The callee's value.
  GLTANG_Value operands[GLTANG_CHAIN_OPERANDS_MAX];
} GLTANG_Resumption;

/** @brief The instance stands for an error (handle.h): falsy, and it contaminates as an engine error value does, but it is none. */
#define GLTANG_CUSTOM_FLAG_ERROR 0x1u
/** @brief The instance's type has value semantics (type.h): it is copied where a container is. Set when it is made, so the copy predicate reads no type. */
#define GLTANG_CUSTOM_FLAG_VALUE 0x2u

/**
 * @brief What the engine stores into a weak slot whose target the collector
 *   cleared (custom.c, the weak range's `cleared` hook): an immediate with a
 *   tag no language value has, so the heap neither traces nor clears it, and
 *   a cleared slot is told from one never set. Read as null.
 */
#define GLTANG_V_WEAK_CLEARED ((GLTANG_Value)0x4u)

/** @brief Where an instance's raw bytes start: after its value words. */
static inline unsigned char * gltang_custom_bytes(GLTANG_CustomObject * object) {
  return (unsigned char *)(void *)&grheap_host_instance_words(object)[object->slot_count];
}

/** @brief An instance's type; NULL once it is finalized, or while a restore has not typed it. */
static inline const GLTANG_Type * gltang_custom_type(const GLTANG_CustomObject * object) {
  return gltang_type_of_header(object->type);
}

/** @brief The word of slot `index` (below the slot count) of an instance of `type`: at its place. */
static inline GLTANG_Value * gltang_custom_slot(GLTANG_CustomObject * object, const GLTANG_Type * type, size_t index) {
  return (GLTANG_Value *)&grheap_host_instance_words(object)[gltang_type_slot_place(type, index)];
}

static inline uint32_t gltang_object_kind(GLTANG_Value v) {
  return *(const uint32_t *)(const void *)(uintptr_t)v;
}
static inline void * gltang_object(GLTANG_Value v) {
  return (void *)(uintptr_t)v;
}
static inline GLTANG_Value gltang_value_of(const void * object) {
  return (GLTANG_Value)(uintptr_t)object;
}
static inline bool gltang_v_is_kind(GLTANG_Value v, GLTANG_ObjectKind kind) {
  return gltang_v_is_object(v) && gltang_object_kind(v) == (uint32_t)kind;
}
/** @brief Whether `v` is a number (an inline or boxed integer, or a float): gltang_vm_is_number, inline. */
static inline bool gltang_v_is_number(GLTANG_Value v) {
  return gltang_v_is_small_int(v) || gltang_v_is_kind(v, GLTANG_OBJ_INTEGER) || gltang_v_is_kind(v, GLTANG_OBJ_FLOAT);
}
static inline uint32_t * gltang_map_index(const GLTANG_MapStore * store) {
  return (uint32_t *)(void *)((char *)store + sizeof(GLTANG_MapStore) + (size_t)store->capacity * 2u * sizeof(GLTANG_Value));
}

/** @brief A handle frame: a window onto the execution's temporary roots (handle.c). A callback's scope is its first frame; it can push more. */
typedef struct GLTANG_HostScope {
  uint32_t serial;              ///< 0: none open. Never reused within an execution.
  size_t base;                  ///< GLTANG_Execution::temp_count when it opened.
  size_t count;                 ///< Handles made in it.
} GLTANG_HostScope;

/** @brief What a host function is given; see library.h. */
struct GLTANG_NativeCall {
  // The first sixty-four bytes are what a call zeroes before it runs (GLTANG_CALL_ZEROED): everything that is read
  // whether or not it was set. The rest is set before it is read (each answer field by `set`, the handle frame
  // by `scope`), so the common calls (a native, an operation of a type) do not clear it.
  GLTANG_ValueDescription * built;   ///< The description the native built during the call (gltang_call_description); the call owns it and frees it when it ends.
  GLTANG_ValueDescription * answer;  ///< The description answered: `built`, or one the host keeps and the call has retained.
  char * text;                  ///< STRING: a copy, cutil's allocator.
  GLTANG_Value resume_state;    ///< The value a native is bound to (gltang_call_bound); 0 for an unbound one.
  const void * owner;           ///< The GLTANG_Type whose operation this is (custom.c), or, with `owner_kind` 2, the resumable GLTANG_LibraryMember (libvalue.c): what decides whether the callback may ask for a guest call.
  enum {
    GLTANG_CALL_NONE = 0, GLTANG_CALL_NULL, GLTANG_CALL_BOOL, GLTANG_CALL_INTEGER,
    GLTANG_CALL_FLOAT, GLTANG_CALL_STRING, GLTANG_CALL_ERROR,
    GLTANG_CALL_VALUE,  ///< Test natives only: `value`, a heap value or ::GLTANG_V_UNWIND, as it is.
    GLTANG_CALL_DESCRIPTION,  ///< `answer`: a description, made into a value when the call returns.
    GLTANG_CALL_HANDLE  ///< `answer_handle`: the value a handle names, read when the call returns.
  } set;
  uint32_t scope;               ///< The serial of the handle scope this call opened; 0 if it has used no handle.
  uint32_t test_status;         ///< Test natives only: what the native asks of compiled code (a GLTANG_NATIVE_STATUS_*); the interpreter ignores it.
  uint32_t resume_step;         ///< The dispatch step a continuation continues; 0 on a first entry.
  bool failed_to_copy;
  bool scope_oom;               ///< A handle or a value could not be made: the call's value is Out of memory.
  bool scope_unwind;            ///< A constructor's poll ordered the run to stop.
  bool requested;               ///< gltang_call_guest was called: it accepted a request (the callback has to return PENDING or true), or refused one (`guest_refused`).
  bool request_standing;        ///< gltang_call_guest made core's request (a/call_request.h) for this call.
  bool guest_refused;           ///< gltang_call_guest refused a request: the call is `Host function failed` whatever the callback does after it (no later answer or status clears it).
  uint8_t owner_kind;           ///< 0: `owner` is a type or NULL; 2: it is a resumable native's member.
  uint8_t op;                   ///< With a type: the GLTANG_TypeOp.
  // Set by the call, not zeroed:
  GLTANG_Execution * exec;
  const GLTANG_Value * args;    ///< Into the operand stack; valid for the call (a host function cannot reach a GC point).
  size_t argc;
  GLTANG_Value value;
  bool boolean;
  int64_t integer;
  double number;
  size_t length;
  GLTANG_String_Type encoding;
  GLTANG_ErrorKind error;
  size_t frame_floor;           ///< Index in GLTANG_Execution::frames of this call's first (outermost) frame.
  GLTANG_Handle answer_handle;  ///< GLTANG_CALL_HANDLE.
  GLTANG_Value self;            ///< Set for a callback that may ask for a guest call: the instance it is called on, or the native's value.
};

/** @brief How much of a GLTANG_NativeCall a call zeroes before it runs: its first fields (see the struct). */
#define GLTANG_CALL_ZEROED offsetof(GLTANG_NativeCall, exec)
_Static_assert(offsetof(GLTANG_NativeCall, exec) <= 64u, "the part of a call that is zeroed must stay small: it is cleared on every native call and every operation of a type");

/**
 * What a native asks of the compiled code that called it, once it has run:
 * nothing, to leave compiled code and let the interpreter go on after the call,
 * or that a guest unwind is in progress. The values are runtime-jit's
 * `GRJIT_NATIVE_OK`, `GRJIT_NATIVE_DEOPT` and `GRJIT_NATIVE_UNWIND` (a static
 * assertion in src/jit/ says so); the interpreter reads none of them.
 */
#define GLTANG_NATIVE_STATUS_OK 0u
#define GLTANG_NATIVE_STATUS_DEOPT 1u
#define GLTANG_NATIVE_STATUS_UNWIND 2u

/** @brief The deepest a container nests for the recursive operations. */
#define GLTANG_MAX_VALUE_DEPTH 2048

// ---------------------------------------------------------------------------
// The execution
// ---------------------------------------------------------------------------


/** @brief Where the roots live in GLTANG_Execution::roots. */
#define GLTANG_ROOT_OOM 0u
#define GLTANG_ROOT_RANDOM 1u
/// The container a compiled `ATTR` holds while it makes the attribute's name (natives.c, attribute()):
/// a root the execution already has, so holding it allocates nothing the interpreter's `ATTR`, whose
/// container stays on the operand stack, does not. Null outside that call.
#define GLTANG_ROOT_HELD 2u
#define GLTANG_ROOT_FIXED 3u

/** @brief An entry of the error list, and the chain of template calls above it. */
typedef struct GLTANG_ErrorRecord {
  GLTANG_ErrorEntry entry;
  GLTANG_ErrorLink * chain;     ///< Owned; entry.chain_count links, outermost first.
  char * text;                  ///< Owned, or NULL: the strings of a record a snapshot restored (the entry and the chain point into it).
} GLTANG_ErrorRecord;

/** @brief An output: bytes, and the typed segments that cover them. */
typedef struct GLTANG_OutBuf {
  char * bytes;
  size_t length;
  size_t capacity;
  GLTANG_OutputSegment * segments;
  size_t segment_count;
  size_t segment_capacity;
  size_t committed;             ///< `length` as of the last print that finished: a cut lands between prints.
} GLTANG_OutBuf;

/** @brief One program an execution has run frames of: the main one, or a template's. */
typedef struct GLTANG_ProgramEntry {
  GLTANG_Program * program;     ///< Retained.
  GLTANG_Value * constants;     ///< The program's constants made into heap values; roots.
} GLTANG_ProgramEntry;

/**
 * The engine's natives, from natives.def: who is polling the runtime. The id
 * is the name the native gate reads in the sources (see natives.def), and a
 * name that is not in the list does not compile. Each poll is counted under
 * its id, which is how the gate knows which native a poll was made for
 * (gltang_execution_native_polls).
 */
typedef enum GLTANG_NativeId {
#define GLTANG_NATIVE(id, unbounded, text) GLTANG_NATIVE_##id,
#include "natives.def"
#undef GLTANG_NATIVE
  GLTANG_NATIVE_COUNT
} GLTANG_NativeId;

/**
 * @brief One running program: the main one, or a template call.
 *
 * Everything per call that is not on the guest stack lives here, in the
 * execution, so a paused context migrates with it (AD-20) and the collector
 * finds the values in it (a root source).
 */
typedef struct GLTANG_Activation {
  struct GLTANG_Activation * parent;
  size_t depth;                 ///< 0 for the main program; a frame's flags word holds its activation's.
  uint32_t program_index;       ///< Into GLTANG_Execution::programs.
  GLTANG_Value result;          ///< The value of the last top-level statement; a root.
  bool result_lost;             ///< `result` is an error no variable holds: listed if replaced.
  GLTANG_Value * globals;       ///< The program-scope variables; roots.
  bool owns_globals;
  GLTANG_OutBuf out;
  uint32_t call_function;       ///< Where in the parent's program this call was made.
  uint32_t call_offset;
  const char * name;            ///< The template's name.
  uint64_t scope_id;            ///< The call's budget scope; 0 for the main program.
  GLTANG_ScopePolicy policy;
  size_t temp_base;             ///< GLTANG_Execution::temp_count when the call began.
  size_t call_frame;            ///< The offset of the frame the template's top level runs in (a continuation record's callee, pending.c).
} GLTANG_Activation;

/** @brief An instance gltang_handle_custom_bytes pinned, and the serial of the callback's scope it is pinned for (handle.c). */
typedef struct GLTANG_Pin {
  void * object;
  uint32_t scope;
} GLTANG_Pin;

/** @brief What the handle API keeps for an execution (handle.c); made when a callback first asks for a handle. */
typedef struct GLTANG_HandleState {
  GLTANG_HostScope * frames;    ///< Handle frames of the callbacks running, innermost last; a callback's own start at its `frame_floor`.
  size_t frame_count;
  size_t frame_capacity;
  uint32_t scope_serial;        ///< The last serial issued; never goes back.
  size_t scope_limit;           ///< Most handles in one scope (default 1,024).
  size_t persistent_limit;      ///< Most persistent handles (default 4,096).
  GLTANG_Value * persistent;    ///< Slot values, roots; 0 in a free slot.
  uint32_t * persistent_generation;
  uint32_t * persistent_next;   ///< Free list: the next free slot plus one, 0 at the end.
  size_t persistent_capacity;
  size_t persistent_used;       ///< Slots ever handed out.
  size_t persistent_live;
  uint32_t persistent_free;     ///< Head of the free list plus one.
  GLTANG_Library ** held_libraries;   ///< Libraries made into values; released at destroy.
  size_t held_library_count;
  size_t held_library_capacity;
  GLTANG_LibraryMember ** owned_members;  ///< Native records made at run time; freed at destroy.
  size_t owned_member_count;
  size_t owned_member_capacity;
  GLTANG_TypeRegistry ** registries;      ///< Attached type registries (custom.c), retained; released at destroy.
  size_t registry_count;
  size_t registry_capacity;
  const GLTANG_Type * snapshot_refused;   ///< The source type that made the last snapshot take refuse, or NULL (a restore names by name only: execution.snapshot_refused_name).
  uint64_t context_serial;                ///< What a registry of thread-unsafe types is bound by (custom.c); 0 until the first attach.
  GLTANG_Value render_failure;            ///< The error a render stopped with (GLTANG_ST_ERROR); read at once, never held across a collection.
  uint64_t nested_requests;               ///< Requests run as a nested activation (a site inside a C loop); zero at every instruction site.
  uint64_t suspensions;                   ///< Requests that suspended: a continuation record was asked for.
  uint64_t replayed_copies;               ///< A type's `copy` called while an instruction ran again to continue from a record: zero by design, counted for the tests.
  GLTANG_Pin * pins;                      ///< Instances gltang_handle_custom_bytes pinned (grheap_pin), innermost callback's last; unpinned when the scope that pinned closes.
  size_t pin_count;
  size_t pin_capacity;
} GLTANG_HandleState;

struct GLTANG_Execution {
  GRCORE_Context * context;
  GRHEAP_Heap * heap;
  const GRCORE_Allocator * allocator;
  GRCORE_EngineId engine;
  GRCORE_RequestKind halt_kind; ///< Beside `engine`, where it fills the padding: the halt option's request (errorlist.c).
  GLTANG_Program * program;     ///< The main program.
  GLTANG_ExecutionState state;
  bool destroyed;
  bool activations_reserved;  ///< The first run has made room for the context's activation records (see gltang_execution_entry).
  bool unwinding;               ///< A runtime poll ordered the run to stop.
  bool in_host;                 ///< Inside a native function or a factory.

  // Roots, reported to the collector as precise slots: the Out of memory
  // error, the execution's random generator, the main program's variables,
  // and the constants that have been made into heap values.
  GLTANG_Value * roots;
  size_t root_count;

  // The programs frames belong to, and the running programs.
  GLTANG_ProgramEntry * programs;
  size_t program_count;
  size_t program_capacity;
  GLTANG_Activation main_act;
  GLTANG_Activation * act;      ///< The innermost running program.
  GLTANG_Value * globals;       ///< act's.
  GLTANG_Value * constants;     ///< act's program's.
  GLTANG_OutBuf * out;          ///< act's.

  // Temporary roots for an operation that builds more than one object.
  GLTANG_Value * temps;
  size_t temp_count;
  size_t temp_capacity;

  // The error list (CAP-1), and the switches that shape it.
  GLTANG_ErrorRecord * errors;
  size_t error_count;
  size_t error_capacity;
  size_t error_limit;           ///< The most entries kept.
  uint64_t errors_dropped;
  bool log_all_errors;
  bool halt_on_error;
  bool statement_polls;         ///< `LINE` polls like `POLL` (the host asked for it; default off).
  bool halted;                  ///< The first error has ended the run.
  bool halt_registered;
  GRCORE_Port * port;

  // What the host attached.
  GLTANG_Library * libraries;
  GLTANG_Library * language;    ///< The process's language layer as it was when this execution was created; retained.
  void * host_context;          ///< The host's per-request pointer; never read, copied or freed.
  GLTANG_OutputSinkFn sink;     ///< Output delivered as prints finish, or NULL.
  void * sink_user;
  size_t sink_delivered;        ///< Bytes of the main output already given to the sink.
  char * snapshot_refused_name; ///< The type the last take or restore refused for, or NULL: what gltang_snapshot_refused_type_name answers. Allocated at the refusal (a pointer, not a buffer: the execution stays inside the allocator's per-thread cache size), freed at the next take or restore and at destroy.
  uint32_t snapshot_refused_version;
  uint64_t generators;          ///< Generators this execution has made: the next one takes draw `1 + generators` of the context's seed (draw 0 is the engine's hash seed). In a snapshot.
  const char * name;            ///< The main template's name, for the error list; NULL for the default.
  char * name_storage;          ///< Owns `name`.

  // Where the instruction being executed is, for errors and for natives.
  uint32_t current_function;
  uint32_t current_offset;
  /// An operation that may poll partway (a print, a concatenation, a slice, a retag, a cast to
  /// string, a copying `ADOPT`, ...) is running, on either tier: a runtime poll inside it first sets
  /// the top guest frame's poll identity to that frame's function and `current_offset`, which is
  /// the operation's (gltang_vm_native_poll). Set and cleared around the operation's call; nothing
  /// else is stored for an operation that does not poll. A nested run clears it for its own frames
  /// and puts it back (nested.c).
  bool standing;
  /// Whether a host callback is running (GLTANG_CALLBACK_*), and the dispatch step it was called
  /// at. The poll identity inside it (the frame's step and callback poll index) is runtime-core's
  /// and is kept there; these say only whether the frame has yet to be told, which is done at the
  /// callback's first runtime poll (gltang_vm_native_poll), so a callback that does not poll writes
  /// nothing. A nested run clears it for its own frames and puts it back (nested.c).
  uint8_t callback;
  uint32_t callback_step;
  uint64_t pending_fuel;        ///< Charged to the context at the next poll.
  uint32_t native_status;       ///< What the last native call asked of compiled code (GLTANG_NATIVE_STATUS_*); set by the shared wrapper, read by the compiled call's thunk.
  bool native_gc_seam;          ///< Test seam: the shared wrapper collects once its record is open (entering a nested activation is a GC point, AD-17).
  uint64_t natives_called;      ///< Native calls through the shared wrapper, either tier.

  // The run the interpreter loop is in: the program's own (frames from 0, the
  // main activation) or a nested one a native opened (AD-23), which ends where
  // it began.
  size_t run_base_frames;       ///< The guest frame count at which the loop returns; 0 for the program's own run.
  GLTANG_Activation * run_base_act;  ///< The activation the loop was started in; a nested run unwinds template calls down to it, not past it.
  size_t run_base_temps;
  GRCORE_ActivationRef run_base_record;  ///< A nested run's REENTRY record: what it unwinds to.
  GLTANG_Value nested_value;    ///< The value the nested run's entry frame returned.

  // Guest calls a host callback asked for (pending.c, AD-23). The record of a
  // suspension is runtime-core's, a frame of the guest stack, and the request
  // before it is core's too (a/call_request.h); what is here is this engine's
  // way through the protocol.
  size_t deliver_frame;         ///< The offset of the frame whose return is the innermost record's callee's value; 0 when none (the one word a return tests).
  GLTANG_Resumption resume;     ///< The continuation in progress (resume_active).
  uint32_t callee_count;        ///< Words of `callee` in use (the callee and its arguments, roots); 0 none.
  GLTANG_Value callee[GLTANG_CHAIN_OPERANDS_MAX];  ///< What core's take of a request handed back, held until the callee is started.
  uint8_t suspend_mode;         ///< 0: a request is run as a nested activation (a site inside a C loop, or compiled code); 1: made at an instruction; 2: made by the call a record in the chain waits for.
  bool request_made;            ///< A callback's request was taken (the record is on the guest stack) and GLTANG_V_UNWIND returned for it: the run loop starts the callee instead of unwinding.
  bool resume_active;           ///< A record was delivered to and popped, and the instruction (or call) is being run again to continue from it (`resume`).
  uint32_t test_fail_pending_at; ///< Tests only (gltang_vm_test_fail_pending_at): the record made at this count is refused; 0 never.
  uint32_t test_pending_made;   ///< Records made since the seam was set.
  uint64_t frames_unwound;
  uint64_t native_polls[GLTANG_NATIVE_COUNT]; ///< Polls made for each native.

#ifdef GLTANG_WITH_JIT
  // The baseline JIT (src/jit/, story 15). Per-execution, so feedback lives
  // with the context (AD-22). `jit_threshold` is 0 when tier-up is off, which
  // is also what a failed attach leaves: the JIT is an optimisation, never a
  // reason for an execution not to exist.
  struct GLTANG_Jit * jit;
  uint32_t jit_threshold;
  // The function whose last poll found it settled: it will never be compiled
  // (it was discarded, or refused). Its polls then cost one compare, because
  // there is nothing to count and nothing to enter. UINT64_MAX is none.
  uint64_t jit_settled_fword;
  GLTANG_JitStats jit_stats;
#endif

  // Handles (handle.c). The state is made when a callback first asks for one:
  // most executions never do, and the struct is kept under the size of the
  // allocator's cached blocks (an execution a little larger than that cost every
  // engine of a request several hundred instructions to make and free).
  struct GLTANG_HandleState * handles;
};

/**
 * @brief The function word of a frame header and of a poll identity: the
 *   function index in the low 32 bits and the program's index (into
 *   GLTANG_Execution::programs; 0 is the main program) in the high 32.
 */
#define GLTANG_FN_WORD(program, function) (((uint64_t)(program) << 32) | (uint64_t)(uint32_t)(function))
#define GLTANG_FN_PROGRAM(word) ((uint32_t)((word) >> 32))
#define GLTANG_FN_INDEX(word) ((uint32_t)(word))

/** @brief The program at an index, or NULL. */
static inline const GLTANG_Program * gltang_exec_program(const GLTANG_Execution * exec, uint32_t index) {
  return index < exec->program_count ? exec->programs[index].program : NULL;
}

/** @brief The program the innermost activation is running. */
static inline const GLTANG_Program * gltang_exec_current_program(const GLTANG_Execution * exec) {
  return exec->programs[exec->act->program_index].program;
}

/** @brief The cost of each opcode; see bytecode.c. */
extern const uint32_t gltang_opcode_cost_table[GLTANG_OP_COUNT];

/** @brief The frame's header words. */
#define GLTANG_F_FUNCTION 0u
#define GLTANG_F_PC 1u
#define GLTANG_F_SP 2u
#define GLTANG_F_FLAGS 3u

// Snapshots (snapshot.c): the per-object hooks of the three host-pointer types,
// and the execution key's hooks.
GRHEAP_Result gltang_vm_library_snapshot(GRCORE_Context * context, void * payload, GRHEAP_ImageWriter * writer);
GRHEAP_Result gltang_vm_library_restore(GRCORE_Context * context, void * payload, GRHEAP_ImageReader * reader, void * user);
GRHEAP_Result gltang_vm_native_snapshot(GRCORE_Context * context, void * payload, GRHEAP_ImageWriter * writer);
GRHEAP_Result gltang_vm_native_restore(GRCORE_Context * context, void * payload, GRHEAP_ImageReader * reader, void * user);
GRHEAP_Result gltang_vm_template_snapshot(GRCORE_Context * context, void * payload, GRHEAP_ImageWriter * writer);
GRHEAP_Result gltang_vm_template_restore(GRCORE_Context * context, void * payload, GRHEAP_ImageReader * reader, void * user);
GRCORE_Result gltang_vm_exec_snapshot(GRCORE_Context * context, void * value, GRCORE_SnapshotWriter * writer);
GRCORE_Result gltang_vm_exec_restore(GRCORE_Context * context, void * value, GRCORE_SnapshotReader * reader, void * env, GRCORE_RestoreMode mode);
GRCORE_Result gltang_vm_exec_settle(GRCORE_Context * context, void * value, void * env, GRCORE_SettleMode mode);

/** @brief The engine's key: the execution is the context's keyed state. */
extern const GRCORE_Key gltang_execution_key;
/** @brief The engine's descriptor. */
extern const GRCORE_EngineDescriptor gltang_engine_descriptor;

// ---------------------------------------------------------------------------
// Status of an allocation, and the natives' poll
// ---------------------------------------------------------------------------

typedef enum {
  GLTANG_ST_OK = 0,
  GLTANG_ST_OOM,     ///< An allocation failed: make an Out of memory value.
  GLTANG_ST_UNWIND,  ///< A poll ordered an unwind: return GLTANG_V_UNWIND.
  GLTANG_ST_ERROR    ///< A render stopped with an error value, in `exec->handles->render_failure` (a custom value's text); only gltang_vm_render makes it.
} GLTANG_Status;

/** @brief Charges the pending fuel to the context. */
void gltang_vm_flush_fuel(GLTANG_Execution * exec);

/** @brief The execution registered in a context, or NULL. */
GLTANG_Execution * gltang_vm_execution_of(const GRCORE_Context * context);

/**
 * @brief The runtime poll for a native (AD-21): flushes fuel, charges `work`,
 *   polls allowing only continue and unwind.
 *
 * @return ::GLTANG_ST_OK, or ::GLTANG_ST_UNWIND (the execution is then
 *   marked as unwinding).
 */
GLTANG_Status gltang_vm_native_poll(GLTANG_Execution * exec, uint64_t work);

/** GLTANG_Execution::callback: no host callback is running. */
#define GLTANG_CALLBACK_NONE 0u
/** A host callback is running and has not polled: the frame says nothing of it yet. */
#define GLTANG_CALLBACK_ENTERED 1u
/** It has polled: the top guest frame carries its dispatch step and poll index. */
#define GLTANG_CALLBACK_MARKED 2u

/**
 * A host callback is about to be called at dispatch step `step` (a continuation too, at its record's
 * step, which restarts the poll index). True if it is the operation's own callback, which must then
 * be given to gltang_vm_callback_leave. False for one called from inside another on the same frame
 * (a `copy` made by the handle API, say): its polls are the outer callback's, counted on.
 */
static inline bool gltang_vm_callback_enter(GLTANG_Execution * exec, uint32_t step) {
  if (exec->callback != GLTANG_CALLBACK_NONE) {
    return false;
  }
  exec->callback = GLTANG_CALLBACK_ENTERED;
  exec->callback_step = step;
  return true;
}

/**
 * A continuation is about to run: core's resume has already put the frame inside it
 * (the record's step, continuation c, poll index 0), so nothing is to be written at
 * a first poll. As gltang_vm_callback_enter for what it returns.
 */
static inline bool gltang_vm_callback_resumed(GLTANG_Execution * exec, uint32_t step) {
  if (exec->callback != GLTANG_CALLBACK_NONE) {
    return false;
  }
  exec->callback = GLTANG_CALLBACK_MARKED;
  exec->callback_step = step;
  return true;
}

/** Ends the mark of the top guest frame (grcore_stack_callback_end); nothing for a frame without one. */
void gltang_vm_callback_unmark(GLTANG_Execution * exec);

/** The callback returned (`own`: what gltang_vm_callback_enter answered). Polls after it are the engine's. */
static inline void gltang_vm_callback_leave(GLTANG_Execution * exec, bool own) {
  if (own) {
    if (exec->callback == GLTANG_CALLBACK_MARKED) {
      gltang_vm_callback_unmark(exec);
    }
    exec->callback = GLTANG_CALLBACK_NONE;
  }
}

/**
 * The operation's callback returned having asked for a guest call: the top guest frame waits inside
 * dispatch step `step` with poll index 0 (AD-23), so a walk or a snapshot made while the callee runs
 * says where the value goes. gltang_vm_callback_unmark ends the wait. False, and nothing written,
 * inside another callback or outside a run.
 */
bool gltang_vm_callback_wait(GLTANG_Execution * exec, uint32_t step);

/** Polls the runtime for `native`, charging `work` fuel (at least the poll). */
GLTANG_Status gltang_vm_native_poll_as(GLTANG_Execution * exec, GLTANG_NativeId native, uint64_t work);

/** A poll that names its native. */
#define GLTANG_NATIVE_POLL(exec, native, work) gltang_vm_native_poll_as((exec), GLTANG_NATIVE_##native, (work))

/** A pacer's initialiser, naming the native it paces. */
#define GLTANG_PACER(exec, native) {(exec), 0, GLTANG_NATIVE_##native}

/** @brief Allocates a heap object of `bytes`; maps the failure to a status. */
GLTANG_Status gltang_vm_alloc(GLTANG_Execution * exec, const GRHEAP_Type * type, size_t bytes, void ** out);

/** @brief The status of an allocation the heap answered `r` for (a host instance's, custom.c), as gltang_vm_alloc maps it: a refusal by the memory budget goes through its poll. */
GLTANG_Status gltang_vm_alloc_status(GLTANG_Execution * exec, GRHEAP_Result r);

/** @brief Keeps a value alive until the matching pop. */
bool gltang_vm_temp_push(GLTANG_Execution * exec, GLTANG_Value v);
void gltang_vm_temp_pop(GLTANG_Execution * exec);

/** @brief The index the next temporary will have: the mark for
 *   ::gltang_vm_temp_release, and the index of the first one pushed after it. */
static inline size_t gltang_vm_temp_mark(const GLTANG_Execution * exec) {
  return exec->temp_count;
}

/**
 * @brief The value held at temporary `index`, as the collector last left it.
 *
 * A collection rewrites a temporary when it moves its object, so this is how a
 * value held across a GC point is read again afterwards (see the rules above).
 */
static inline GLTANG_Value gltang_vm_temp_at(const GLTANG_Execution * exec, size_t index) {
  assert(index < exec->temp_count && "a temporary read after it was released, or never pushed");
  return exec->temps[index];
}

/** @brief Drops every temporary pushed since `mark`. */
void gltang_vm_temp_release(GLTANG_Execution * exec, size_t mark);

// ---------------------------------------------------------------------------
// Values (value.c)
// ---------------------------------------------------------------------------

/** @brief How this engine's value words are decoded (::gltang_value_codec). */
extern const GRHEAP_ValueCodec gltang_codec;

extern const GRHEAP_Type gltang_type_integer;
extern const GRHEAP_Type gltang_type_float;
extern const GRHEAP_Type gltang_type_string;
extern const GRHEAP_Type gltang_type_array;
extern const GRHEAP_Type gltang_type_array_store;
extern const GRHEAP_Type gltang_type_map;
extern const GRHEAP_Type gltang_type_map_store;
extern const GRHEAP_Type gltang_type_error;
extern const GRHEAP_Type gltang_type_library;
extern const GRHEAP_Type gltang_type_native;
extern const GRHEAP_Type gltang_type_template;
extern const GRHEAP_Type gltang_type_rng;

/**
 * @brief A static function the compiler is to inline wherever it is called: one body shared by an
 *   operation's interpreted form and the form compiled code calls with a raw float (story 4g's print,
 *   concatenation and string conversion), which must cost the interpreter nothing for being shared.
 */
#if defined(__GNUC__) || defined(__clang__)
#define GLTANG_VM_SHARED static inline __attribute__((always_inline))
#else
#define GLTANG_VM_SHARED static inline
#endif

GLTANG_ValueKind gltang_vm_kind(GLTANG_Value v);
bool gltang_vm_truthy(GLTANG_Value v);
bool gltang_vm_is_error(GLTANG_Value v);
bool gltang_vm_is_number(GLTANG_Value v);
/**
 * @brief Whether a binary operator on `a` and `b` may poll inside (its pacing, or a host type's
 *   operation): when an operand is not a number (a string, a container, a host-defined value, null,
 *   an error...). The interpreter stands its frame at the operator (pc, sp, poll identity) exactly
 *   then, and so does compiled code's `+` helper; on two numbers neither does, because compiled code
 *   computes them inline (or calls `+`'s helper, for a sum outside the range) and stands nowhere, so
 *   a later poll that reads the frame's identity without setting it (a memory refusal) reads the
 *   same on both tiers. The one predicate for both, so they cannot drift.
 */
static inline bool gltang_vm_binary_may_pace(GLTANG_Value a, GLTANG_Value b) {
  return !gltang_v_is_number(a) || !gltang_v_is_number(b);
}
bool gltang_vm_is_container(GLTANG_Value v);

/**
 * @brief Whether a stored copy of `v` is a new value: an array, a map, or an
 *   instance of a value type (type.h). Every site that copies a value it stores
 *   (`ADOPT`, the elements of a copy, the handle API's stores, a slice's and a
 *   concatenation's elements) asks this; gltang_vm_is_container is for the
 *   places that need an array's or a map's structure.
 */
static inline bool gltang_vm_is_copied(GLTANG_Value v) {
  if (v == 0 || (v & GLTANG_TAG_MASK) != 0) {
    return false;
  }
  const uint32_t kind = *(const uint32_t *)(const void *)(uintptr_t)v;
  return kind == GLTANG_OBJ_ARRAY || kind == GLTANG_OBJ_MAP ||
         (kind == GLTANG_OBJ_CUSTOM && (((const GLTANG_CustomObject *)(const void *)(uintptr_t)v)->engine_flags & GLTANG_CUSTOM_FLAG_VALUE) != 0);
}
int64_t gltang_vm_int(GLTANG_Value v);
double gltang_vm_float(GLTANG_Value v);
double gltang_vm_number(GLTANG_Value v);

/** @brief An integer value; boxes it if it does not fit inline. */
GLTANG_Value gltang_vm_make_int(GLTANG_Execution * exec, int64_t n);
GLTANG_Value gltang_vm_make_float(GLTANG_Execution * exec, double d);
/** @brief An error value with its origin. Never fails: falls back to the preallocated one. */
GLTANG_Value gltang_vm_make_error(GLTANG_Execution * exec, GLTANG_ErrorKind kind);
GLTANG_ErrorKind gltang_vm_error_kind(GLTANG_Value v);
/** @brief The value an allocation status stands for. */
GLTANG_Value gltang_vm_failure_value(GLTANG_Execution * exec, GLTANG_Status st);

// ---------------------------------------------------------------------------
// Strings (string.c)
// ---------------------------------------------------------------------------

static inline GLTANG_StringBlock * gltang_vm_string(GLTANG_Value v) {
  return (GLTANG_StringBlock *)gltang_object(v);
}
GLTANG_Status gltang_vm_string_alloc(GLTANG_Execution * exec, size_t segments, size_t bytes, size_t graphemes, GLTANG_StringBlock ** out);
/** @brief A string from UTF-8 bytes, breaking graphemes. Null on invalid text. */
GLTANG_Value gltang_vm_string_from_utf8(GLTANG_Execution * exec, const char * bytes, size_t length, GLTANG_String_Type type);

/**
 * @brief A string from bytes already known to be valid UTF-8 (a description's,
 *   checked when the host added them), neither validated nor charged here: the
 *   caller has paced the work (materialize.c).
 */
GLTANG_Value gltang_vm_string_from_trusted_utf8(GLTANG_Execution * exec, const char * bytes, size_t length, GLTANG_String_Type type);

/**
 * @brief The value a sealed description describes, made fresh in the
 *   execution's heap.
 *
 * Each call makes a new copy; nothing is cached. The result is an ordinary
 * value, or `Out of memory`, `Recursion Limit Exceeded`, or ::GLTANG_V_UNWIND
 * when the run is to stop. The caller stores the value before the next GC point.
 */
GLTANG_Value gltang_vm_materialize(GLTANG_Execution * exec, const GLTANG_ValueDescription * description);

// ---------------------------------------------------------------------------
// Handles (handle.c)
// ---------------------------------------------------------------------------

/** @brief The value a handle names in the call's open scope, or 0 with `*ok` false. */
GLTANG_Value gltang_vm_handle_value(const GLTANG_NativeCall * call, GLTANG_Handle handle, bool * ok);

/** @brief Gives a value a handle in the call's innermost frame (opening the scope if need be); the failure is the call's out-of-memory. */
GLTANG_Result gltang_vm_handle_push(GLTANG_NativeCall * call, GLTANG_Value v, GLTANG_Handle * out);

/** @brief Closes the scope a call opened: drops its handles, puts the outer scope back. */
void gltang_vm_scope_close(GLTANG_NativeCall * call);

/** @brief Releases the persistent table, the libraries and the native records the callbacks made. */
void gltang_vm_handles_destroy(GLTANG_Execution * exec);

/** @brief Reports the persistent values to the collector. */
void gltang_vm_handles_enumerate(GLTANG_Execution * exec, const GRCORE_RootVisitor * visitor);

/** @brief The library as a value (the execution keeps the library alive). */
GLTANG_Value gltang_vm_make_library_value(GLTANG_Execution * exec, const GLTANG_Library * library);

/** @brief A native function value for `member`, bound to `bound`. */
GLTANG_Value gltang_vm_make_native_value(GLTANG_Execution * exec, const GLTANG_LibraryMember * member, GLTANG_Value bound);

/** @brief Forgets the answer a call has so far (a new `gltang_call_return_*` replaces it). */
void gltang_vm_call_forget_answer(GLTANG_NativeCall * call);

/**
 * @brief The value a finished host call stands for (its answer, or the
 *   out-of-memory value, the unwind or the error it set), read while its scope
 *   is open; then closes the scope and frees what the call made. A GC point.
 */
GLTANG_Value gltang_vm_call_settle(GLTANG_Execution * exec, GLTANG_NativeCall * call, bool worked);

/** @brief Ends a call whose answer is not wanted (a declined operation): closes its scope, frees what it made. */
void gltang_vm_call_abandon(GLTANG_NativeCall * call);

/** @brief The defaults of the two handle limits. */
#define GLTANG_SCOPE_LIMIT_DEFAULT ((size_t)1024)
#define GLTANG_PERSISTENT_LIMIT_DEFAULT ((size_t)4096)
/** @brief A string from bytes that are ASCII without a carriage return. */
GLTANG_Value gltang_vm_string_from_ascii(GLTANG_Execution * exec, const char * bytes, size_t length, GLTANG_String_Type type);
/** @brief A heap string copied from a program's constant block. */
GLTANG_Value gltang_vm_string_from_block(GLTANG_Execution * exec, const GLTANG_StringBlock * block, size_t size);
GLTANG_Value gltang_vm_string_concat(GLTANG_Execution * exec, GLTANG_Value a, GLTANG_Value b);
GLTANG_Value gltang_vm_string_retag(GLTANG_Execution * exec, GLTANG_Value s, GLTANG_String_Type type);
GLTANG_Value gltang_vm_string_render(GLTANG_Execution * exec, GLTANG_Value s);
GLTANG_Value gltang_vm_string_grapheme(GLTANG_Execution * exec, GLTANG_Value s, size_t index);
GLTANG_Value gltang_vm_string_slice(GLTANG_Execution * exec, GLTANG_Value s, int64_t start, int64_t count, int64_t step);
bool gltang_vm_string_equal(GLTANG_Value a, GLTANG_Value b);
int gltang_vm_string_compare(GLTANG_Value a, GLTANG_Value b);
uint64_t gltang_vm_string_hash(const char * bytes, size_t length);

/**
 * @brief Writes a flat string's segments, each encoded per its tag, into a
 *   growing buffer; shared by the host's render and the string render.
 *
 * @param out Receives a gcu_malloc'd buffer (NUL-terminated) and its length.
 * @return true, or false when memory ran out.
 */
bool gltang_vm_render_block(const GLTANG_StringBlock * s, char ** out, size_t * out_length);

/**
 * @brief Encodes output segments the same way, into a gcu_malloc'd buffer.
 *
 * @return true, or false when memory ran out.
 */
bool gltang_vm_render_segments(const char * bytes, size_t length, const GLTANG_OutputSegment * segments, size_t segment_count, char ** out, size_t * out_length);

// ---------------------------------------------------------------------------
// Containers (container.c)
// ---------------------------------------------------------------------------

static inline GLTANG_ArrayObject * gltang_vm_array(GLTANG_Value v) {
  return (GLTANG_ArrayObject *)gltang_object(v);
}
static inline GLTANG_MapObject * gltang_vm_map(GLTANG_Value v) {
  return (GLTANG_MapObject *)gltang_object(v);
}

/** @brief An empty array with room for `capacity`. Fails as a value. */
GLTANG_Value gltang_vm_array_new(GLTANG_Execution * exec, size_t capacity);
/** @brief Fills a new array from `count` values; allocates nothing. */
void gltang_vm_array_fill(GLTANG_Execution * exec, GLTANG_Value array, const GLTANG_Value * elements, size_t count);
/** @brief Appends within capacity; allocates nothing. */
void gltang_vm_array_push(GLTANG_Execution * exec, GLTANG_Value array, GLTANG_Value v);
/** @brief Grows an array to `length` filling with null; returns the array or a failure value. */
GLTANG_Value gltang_vm_array_grow(GLTANG_Execution * exec, GLTANG_Value array, size_t length);
/** @brief Stores into an existing slot. */
void gltang_vm_array_set(GLTANG_Execution * exec, GLTANG_Value array, size_t index, GLTANG_Value v);
/** @brief An empty map with room for `capacity` entries. Fails as a value. */
GLTANG_Value gltang_vm_map_new(GLTANG_Execution * exec, size_t capacity);
/**
 * @brief Fills a new map from `count` key, value pairs; allocates nothing.
 * @return The map; or, when a key is not a string, the execution's out-of-memory root, with nothing
 *   filled: a literal's key is a string constant, and the only other thing it can be is the
 *   out-of-memory error, where the memory budget refused to make that constant (gltang_vm_constant).
 *   The literal's value is then that error, as for an allocation the budget refuses, on both tiers
 *   (the interpreter's `MAP` and compiled code's fill take this return as the literal's value).
 */
GLTANG_Value gltang_vm_map_fill(GLTANG_Execution * exec, GLTANG_Value map, const GLTANG_Value * pairs, size_t count);
/** @brief The value for a string key; `*found` says whether the key is there. */
GLTANG_Value gltang_vm_map_get(GLTANG_Value map, const char * key, size_t length, bool * found);
/** @brief gltang_vm_map_get with the key's gltang_vm_string_hash already known. */
GLTANG_Value gltang_vm_map_get_hashed(GLTANG_Value map, const char * key, size_t length, uint64_t hash, bool * found);
/** @brief Sets a key; returns the map, or a failure value. */
GLTANG_Value gltang_vm_map_set(GLTANG_Execution * exec, GLTANG_Value map, GLTANG_Value key, GLTANG_Value v);
GLTANG_Value gltang_vm_deep_copy(GLTANG_Execution * exec, GLTANG_Value v);
GLTANG_Value gltang_vm_equal(GLTANG_Execution * exec, GLTANG_Value a, GLTANG_Value b);

// ---------------------------------------------------------------------------
// Text: sinks, number formatting, printing (text.c)
// ---------------------------------------------------------------------------

typedef enum {
  GLTANG_SINK_OUTPUT,  ///< The execution's output.
  GLTANG_SINK_STRING,  ///< A string being built, with graphemes.
  GLTANG_SINK_BUFFER   ///< A fixed buffer, as snprintf fills one.
} GLTANG_SinkMode;

typedef struct GLTANG_Sink {
  GLTANG_SinkMode mode;
  GLTANG_Execution * exec;
  // STRING
  char * bytes;
  size_t length;
  size_t capacity;
  uint32_t * boundaries;
  size_t boundary_count;
  size_t boundary_capacity;
  uint64_t * segments;
  size_t segment_count;
  size_t segment_capacity;
  size_t pace_since;  ///< Bytes appended since the last runtime poll.
  size_t limit;       ///< Stop rendering containers past this many bytes; 0 for none.
  bool inspector;     ///< A debugger's read: an instance shows its slots or its type's `inspect` text, and no host callback runs.
  // BUFFER
  char * buffer;
  size_t buffer_size;
  size_t needed;
} GLTANG_Sink;

void gltang_sink_init(GLTANG_Sink * sink, GLTANG_SinkMode mode, GLTANG_Execution * exec);
void gltang_sink_init_buffer(GLTANG_Sink * sink, char * buffer, size_t size);
void gltang_sink_free(GLTANG_Sink * sink);
GLTANG_Status gltang_sink_text(GLTANG_Sink * sink, const char * text, size_t length, GLTANG_String_Type type);
GLTANG_Status gltang_sink_string(GLTANG_Sink * sink, GLTANG_Value s);
/** @brief Makes the built string a heap string. */
GLTANG_Value gltang_sink_finish(GLTANG_Sink * sink);

size_t gltang_vm_format_integer(int64_t n, char * buffer);
size_t gltang_vm_format_float(double d, char * buffer, size_t size);

typedef enum {
  GLTANG_RENDER_PRINT,    ///< What `print` appends: functions and ordinary errors append nothing.
  GLTANG_RENDER_ELEMENT   ///< What a container shows for an element, and `as string`.
} GLTANG_RenderMode;

/** @brief Renders a value. Returns the status; too deep nesting is OK with `*too_deep`. */
GLTANG_Status gltang_vm_render(GLTANG_Sink * sink, GLTANG_Value v, GLTANG_RenderMode mode, int depth, bool * too_deep);
GLTANG_Value gltang_vm_op_print(GLTANG_Execution * exec, GLTANG_Value v);
GLTANG_Value gltang_vm_print_constant(GLTANG_Execution * exec, const GLTANG_StringBlock * s);
/**
 * @brief The common case of gltang_vm_print_constant, for compiled code (spec-template-compiled
 *   story 4d): the copy of a text that cannot poll, allocate, deliver or fail. Must equal that
 *   function wherever it answers true; on false it has changed nothing and the caller makes the
 *   slow call. Charges no fuel. Not a GC point.
 */
bool gltang_vm_print_constant_fast(GLTANG_Execution * exec, const GLTANG_StringBlock * s);
/** @brief The same for gltang_vm_op_print of a string (whose value is then null). */
bool gltang_vm_print_string_fast(GLTANG_Execution * exec, GLTANG_Value v);
/** @brief The text a value becomes in a `+` with a string; null/function are `Not supported`. */
GLTANG_Value gltang_vm_to_string(GLTANG_Execution * exec, GLTANG_Value v);
/*
 * A float given as the double itself, for compiled code, which holds a float it computed raw and
 * never boxes one (AD-27; spec-template-compiled story 4g). Each is the function above it given a
 * float object of that value, through the same formatting (render_float, gltang_vm_format_float)
 * and the same output path or string builder, so a float has one text on both tiers.
 */
/** @brief gltang_vm_op_print of a float: its text appended, delivered and committed; null, or the failure's error. */
GLTANG_Value gltang_vm_print_float(GLTANG_Execution * exec, double d);
/** @brief The common case of gltang_vm_print_float, as gltang_vm_print_string_fast is of a string's print. Not a GC point. */
bool gltang_vm_print_float_fast(GLTANG_Execution * exec, double d);
/** @brief gltang_vm_to_string of a float: its text as a string, or the failure. */
GLTANG_Value gltang_vm_float_to_string(GLTANG_Execution * exec, double d);

// ---------------------------------------------------------------------------
// Operations (ops.c)
// ---------------------------------------------------------------------------

GLTANG_Value gltang_vm_op_binary(GLTANG_Execution * exec, GLTANG_Opcode op, GLTANG_Value a, GLTANG_Value b);
/**
 * @brief gltang_vm_op_binary's `+` of the string `s` and a float of value `d` (`d` on the left when
 *   `float_first`), for compiled code holding the float raw (spec-template-compiled story 4g): the
 *   same steps from the conversion on, with the float's text made by gltang_vm_float_to_string. `s`
 *   must be a string.
 */
GLTANG_Value gltang_vm_concat_float(GLTANG_Execution * exec, GLTANG_Value s, double d, bool float_first);
GLTANG_Value gltang_vm_op_neg(GLTANG_Execution * exec, GLTANG_Value v);
GLTANG_Value gltang_vm_op_cast(GLTANG_Execution * exec, GLTANG_Value v, GLTANG_Cast_Type type);
GLTANG_Value gltang_vm_op_index(GLTANG_Execution * exec, GLTANG_Value container, GLTANG_Value index);
GLTANG_Value gltang_vm_op_attr(GLTANG_Execution * exec, GLTANG_Value container, GLTANG_Value name);
/**
 * @brief The common case of `ATTR` by the constant `index` (whose bytes are `name`, `length`, and
 *   its gltang_vm_string_hash `hash`) for compiled code (spec-template-compiled story 4d): a map,
 *   once the constant has been made (the key's value, or null for a key it does not hold). Must
 *   equal gltang_vm_constant then gltang_vm_op_attr wherever it answers; it answers
 *   GLTANG_V_UNWIND, having done nothing, for anything else (not a map, the name not made yet).
 *   Not a GC point.
 */
GLTANG_Value gltang_vm_map_attr_fast(const GLTANG_Execution * exec, GLTANG_Value container, uint32_t index, const char * name, size_t length, uint64_t hash);
/** @brief The attribute rule on a name given as bytes. */
GLTANG_Value gltang_vm_op_attr_named(GLTANG_Execution * exec, GLTANG_Value container, const char * name, size_t length);
GLTANG_Value gltang_vm_op_slice(GLTANG_Execution * exec, GLTANG_Value container, unsigned flags, const GLTANG_Value * parts);

/** @brief A slice's three parts from the ones present (`flags` bit k: part k is in `parts`, in order); an absent one is null. Reads only. */
void gltang_vm_slice_parts(unsigned flags, const GLTANG_Value * parts, GLTANG_Value values[3]);
GLTANG_Value gltang_vm_op_set_index(GLTANG_Execution * exec, GLTANG_Value container, GLTANG_Value index, GLTANG_Value v, bool adopt);
GLTANG_Value gltang_vm_op_set_attr(GLTANG_Execution * exec, GLTANG_Value container, GLTANG_Value name, GLTANG_Value v, bool adopt);
GLTANG_Value gltang_vm_op_adopt(GLTANG_Execution * exec, GLTANG_Value v);

// ---------------------------------------------------------------------------
// Custom values: instances of host-defined types (custom.c)
// ---------------------------------------------------------------------------

static inline bool gltang_v_is_custom(GLTANG_Value v) {
  return gltang_v_is_kind(v, GLTANG_OBJ_CUSTOM);
}
static inline GLTANG_CustomObject * gltang_vm_custom(GLTANG_Value v) {
  return (GLTANG_CustomObject *)gltang_object(v);
}

/** @brief The handle state, made if there is none; NULL when memory is out (handle.c). */
GLTANG_HandleState * gltang_vm_handle_state(GLTANG_Execution * exec);

/** @brief Whether a type's registry is attached to the execution. */
bool gltang_vm_type_attached(const GLTANG_Execution * exec, const GLTANG_Type * type);

/**
 * @brief A new instance of `type`, zero-filled; a failure value when it cannot be made. A GC point.
 *   It is made as the type's own heap type; an instance of a type with a finalizer takes a reference
 *   to the type's registry, which the finalizer's trampoline lets go after the host's finalizer.
 */
GLTANG_Value gltang_vm_make_custom(GLTANG_Execution * exec, const GLTANG_Type * type);

/** @brief The heap type an image names `name` by, among the execution's attached types; NULL (and the refusal recorded) for none, or for another table. */
const GRHEAP_Type * gltang_vm_custom_resolve(GLTANG_Execution * exec, const char * name);

/** @brief Whether `name` is the name of a host instance heap type (the prefix every per-type heap type has). */
bool gltang_vm_custom_heap_name(const char * name);

/** @brief The execution a take or restore is running for, on this thread: what the snapshot trampolines name a refusal in. Set and cleared by snapshot.c. */
void gltang_vm_custom_snapshot_scope(GLTANG_Execution * exec);

/**
 * @brief The copy of an instance of a value type by its type's `copy` operation (type.h), through the
 *   operation bracket; `*declined` when the type has none or it declined (nothing is made then). Any
 *   other answer than a new instance of the same type is `Host function failed`. A GC point; `v` is
 *   held across it by the caller's temporaries as well as by the bracket.
 */
GLTANG_Value gltang_vm_custom_host_copy(GLTANG_Execution * exec, GLTANG_Value v, bool * declined);

/**
 * @brief A binary operator or comparison with a custom operand, by the
 *   reflection rule (type.h): the left operand's operation, then the right's,
 *   then `Not supported`. `==` and `!=` included. Whether it is a compound
 *   assignment is read from the instruction being executed (its operand), so
 *   nothing on a built-in path carries it. A GC point.
 */
GLTANG_Value gltang_vm_custom_binary(GLTANG_Execution * exec, GLTANG_Opcode op, GLTANG_Value a, GLTANG_Value b);

/**
 * @brief What gltang_vm_custom_binary reads of the instruction being executed
 *   before it calls anything: the type operation `op` maps to, and whether the
 *   instruction is a compound assignment. Both are constants of the site, so an
 *   inline cache keeps them (story 10, src/jit/natives.c).
 * @return false for an opcode that is no binary operator (the dispatch's
 *   `Not supported`); nothing is written then.
 */
bool gltang_vm_custom_binary_site(const GLTANG_Execution * exec, GLTANG_Opcode op, uint8_t * type_op, bool * is_assignment);

/**
 * @brief gltang_vm_custom_binary after it has read the site's constants
 *   (gltang_vm_custom_binary_site): the error rule, the reflection rule and the
 *   language's defaults, the one implementation of both. A GC point.
 */
GLTANG_Value gltang_vm_custom_binary_resolved(GLTANG_Execution * exec, uint8_t type_op, bool is_assignment, GLTANG_Value a, GLTANG_Value b);

/**
 * @brief `v as <type>` for a custom `v`: what gltang_vm_op_cast does for every
 *   instance (its kind is custom whatever its flags): the type's cast, then the
 *   language's default for a decline. A GC point.
 */
GLTANG_Value gltang_vm_op_custom_cast(GLTANG_Execution * exec, GLTANG_Value v, GLTANG_Cast_Type type);

/**
 * @brief Equality of an element pair inside a container comparison, where one
 *   of the two is custom: the `equal` operation with reflection, then identity.
 *
 * @return GLTANG_V_TRUE, GLTANG_V_FALSE, GLTANG_V_UNWIND, or the
 *   out-of-memory value.
 */
GLTANG_Value gltang_vm_custom_element_equal(GLTANG_Execution * exec, GLTANG_Value a, GLTANG_Value b);

/** @brief `-v` for a custom `v`. A GC point. */
GLTANG_Value gltang_vm_custom_neg(GLTANG_Execution * exec, GLTANG_Value v);
/** @brief `v.name` for a custom `v`; `name` is a string value. A GC point. */
GLTANG_Value gltang_vm_custom_attr(GLTANG_Execution * exec, GLTANG_Value v, GLTANG_Value name);
/** @brief `v.name = x` for a custom `v`. A GC point. */
GLTANG_Value gltang_vm_custom_set_attr(GLTANG_Execution * exec, GLTANG_Value v, GLTANG_Value name, GLTANG_Value x);
/** @brief `v[i]` for a custom `v`. A GC point. */
GLTANG_Value gltang_vm_custom_index(GLTANG_Execution * exec, GLTANG_Value v, GLTANG_Value index);
/** @brief `v[i] = x` for a custom `v`. A GC point. */
GLTANG_Value gltang_vm_custom_set_index(GLTANG_Execution * exec, GLTANG_Value v, GLTANG_Value index, GLTANG_Value x);
/** @brief `v[a:b:c]` for a custom `v`; each part a value, null when omitted. A GC point. */
GLTANG_Value gltang_vm_custom_slice(GLTANG_Execution * exec, GLTANG_Value v, GLTANG_Value start, GLTANG_Value stop, GLTANG_Value step);

/**
 * @brief Whether `v` stands for an error: an engine error value, or a custom
 *   instance marked so (handle.h). The test of every place an error value
 *   contaminates; the places that read an error's kind, message or origin keep
 *   gltang_vm_is_error (value.c has the audit).
 */
static inline bool gltang_vm_stands_for_error(GLTANG_Value v) {
  return gltang_v_is_kind(v, GLTANG_OBJ_ERROR) ||
         (gltang_v_is_custom(v) && (gltang_vm_custom(v)->engine_flags & GLTANG_CUSTOM_FLAG_ERROR) != 0);
}

/** @brief `iterator_begin` of custom `v`: the iterator it answers, or the language's `Not supported` (an error value), or an error it answered. A GC point. */
GLTANG_Value gltang_vm_custom_iterator_begin(GLTANG_Execution * exec, GLTANG_Value v);

/** @brief What one step of a custom iterator did. */
typedef enum {
  GLTANG_ITER_ITEM,   ///< An item, in `*out`.
  GLTANG_ITER_DONE,   ///< The loop ends normally.
  GLTANG_ITER_ERROR,  ///< The loop ends; `*out` is its value (an error; `Not supported` for a decline).
  GLTANG_ITER_UNWIND  ///< The run stops.
} GLTANG_IterStep;

/** @brief One step of the iterator `it` (a custom value whose type has `iterator_next`). A GC point. */
GLTANG_IterStep gltang_vm_custom_iterator_next(GLTANG_Execution * exec, GLTANG_Value it, GLTANG_Value * out);

/** @brief `callee(args...)` for a custom callee, the first of `callee_and_args` (the operand stack's layout): its answer, or `Invalid function call`. A GC point. */
GLTANG_Value gltang_vm_custom_call(GLTANG_Execution * exec, const GLTANG_Value * callee_and_args, size_t argc);

/**
 * @brief The truth of custom `v`: GLTANG_V_TRUE or GLTANG_V_FALSE, or an error
 *   value (its type's `truthy` answered an error: falsy), or GLTANG_V_UNWIND. The caller decides
 *   what an error is: the value of `!`, `&&` and `as bool`, and recorded as discarded (the
 *   GLTANG_ERROR_HOW_DISCARDED swallow) in JMP_FALSE, JMP_TRUE and the left side of `||`. A marked instance is false and its type is
 *   not asked; an instance with no entry, or a decline, is true. A GC point.
 */
GLTANG_Value gltang_vm_custom_truth(GLTANG_Execution * exec, GLTANG_Value v);

/**
 * @brief `v as target` for a custom `v`, by the type's `cast` first. `*declined`
 *   is set (and the value null) when the type has none or declines; the caller
 *   then applies the defaults. A GC point.
 */
GLTANG_Value gltang_vm_custom_cast(GLTANG_Execution * exec, GLTANG_Value v, GLTANG_CastTarget target, bool * declined);

/**
 * @brief The text of custom `v` from its type: `print` (when `for_print`; its
 *   decline falls to `to_string`) or `to_string`. The answer is a string value;
 *   `*declined` is set (value null) when the type has no entry, or declines;
 *   a failure is an error value, the out-of-memory value or GLTANG_V_UNWIND. A
 *   GC point.
 */
GLTANG_Value gltang_vm_custom_text(GLTANG_Execution * exec, GLTANG_Value v, bool for_print, bool * declined);

/**
 * @brief The attribute a host added to the built-in kind of `container`
 *   (type.h), for `name`. `*found` is false, and nothing is made, when no
 *   attached registry holds one. A GC point when found.
 */
GLTANG_Value gltang_vm_host_attribute(GLTANG_Execution * exec, GLTANG_Value container, const char * name, size_t length, bool * found);

// ---------------------------------------------------------------------------
// Guest calls from host callbacks, over runtime-core's records (pending.c)
// ---------------------------------------------------------------------------

/**
 * @brief Makes core's call request for the callback `call` is running: the callee
 *   and arguments, and the values the record will keep. Called by
 *   gltang_call_guest, which checked them. No GC point.
 * @return core's result.
 */
GRCORE_Result gltang_vm_request_make(GLTANG_NativeCall * call, GLTANG_Value callee, const GLTANG_Value * args, size_t argc, uint32_t continuation, GLTANG_Value state);
/** @brief Drops core's request, if there is one. */
void gltang_vm_request_drop(GLTANG_Execution * exec);
/**
 * @brief Takes core's request: pushes the record at dispatch step `step` and hands
 *   back the callee and its arguments.
 * @param callee_and_args Room for GLTANG_CHAIN_OPERANDS_MAX words; the callee, then its arguments.
 *   They are not rooted: hold them before the next GC point.
 * @param argc Set to the number of arguments.
 * @param failed Set when false is returned: the operation's value (the recursion limit,
 *   out of memory, or ::GLTANG_V_UNWIND). The request is gone either way.
 */
bool gltang_vm_request_take(GLTANG_Execution * exec, uint32_t step, GLTANG_Value * callee_and_args, size_t * argc, GLTANG_Value * failed);
/**
 * @brief The request of a site that cannot suspend: takes it (the record is pushed), runs the
 *   callee as a nested activation above the record, and delivers its value to it.
 * @return True with GLTANG_Execution::resume holding what the continuation is called with (and
 *   `resume_active` set); false with `*value` the operation's value (a failure, or
 *   ::GLTANG_V_UNWIND), and no record.
 */
bool gltang_vm_request_call_nested(GLTANG_Execution * exec, uint32_t step, GLTANG_Value * value);
/**
 * @brief The suspension: takes the request of the callback that ran at dispatch step `step` and
 *   holds what it asked for in GLTANG_Execution::callee for the interpreter. Called when the
 *   callback's activation record has been left (a record cannot be pushed under one).
 * @return True with `request_made` set (the operation's value is ::GLTANG_V_UNWIND); false with
 *   `*failed` the operation's value.
 */
bool gltang_vm_request_suspend(GLTANG_Execution * exec, uint32_t step, GLTANG_Value * failed);
/**
 * @brief The callee's value `result` goes to the record on top of the guest stack:
 *   delivers it, copies the record into GLTANG_Execution::resume, sets
 *   `resume_active` and pops the record (core's resume, which enters the record's
 *   continuation in the frame below).
 * @param chained Set when the value is the result of a call the record below waits for.
 */
void gltang_vm_continuation_deliver(GLTANG_Execution * exec, GLTANG_Value result, bool * chained);
/** @brief Ends a delivery whose instruction (or chained call) answered before it reached the record's step. */
void gltang_vm_continuation_unconsumed(GLTANG_Execution * exec);
/** @brief Ends any delivery or request in flight (an unwind, whose frames took the records). */
void gltang_vm_continuation_reset(GLTANG_Execution * exec);
/** @brief deliver_frame read off the stack: the frame above the innermost record, or 0. For an unwind that popped records. */
size_t gltang_vm_continuation_callee_frame(const GLTANG_Execution * exec);
/** @brief Whether the frame is a continuation record. */
static inline bool gltang_vm_frame_is_record(const GRCORE_Stack * stack, GRCORE_FrameRef frame) {
  GRCORE_FrameKind kind;
  return grcore_stack_frame_kind(stack, frame, &kind) == GRCORE_OK && kind == GRCORE_FRAME_BOUNDARY;
}

/** @brief The innermost guest frame: the top one, or the one under the continuation records on top of it. */
static inline GRCORE_FrameRef gltang_vm_guest_top(const GRCORE_Stack * stack) {
  return grcore_stack_guest_frame(stack);
}
/** @brief A host-defined type in an image, by name, version and table hash (custom.c); a refusal is recorded by name. */
GRHEAP_Result gltang_vm_image_put_type(GLTANG_Execution * exec, const GLTANG_Type * type, GRHEAP_ImageWriter * w);
GRHEAP_Result gltang_vm_image_get_type(GLTANG_Execution * exec, GRHEAP_ImageReader * r, const GLTANG_Type ** out);

// ---------------------------------------------------------------------------
// The execution (execution.c) and the resolver (resolve.c)
// ---------------------------------------------------------------------------

/** @brief The value of a program constant, made into a heap value on first use. */
GLTANG_Value gltang_vm_constant(GLTANG_Execution * exec, uint32_t index);
/** @brief Where the current instruction is, for a native's poll. */
GRCORE_Location gltang_vm_location(const GLTANG_Execution * exec);
// ---------------------------------------------------------------------------
// Libraries, native functions, generators (libvalue.c)
// ---------------------------------------------------------------------------

/** @brief Resolves the dotted path of a `use`: the execution's libraries, the program's, the built-ins. */
GLTANG_Value gltang_vm_resolve(GLTANG_Execution * exec, const GLTANG_StringBlock * path);
/** @brief The value of a library member (a factory is called here). */
GLTANG_Value gltang_vm_member_value(GLTANG_Execution * exec, const GLTANG_LibraryMember * member);
/** @brief `library.name`: the member, or `Not implemented`. */
GLTANG_Value gltang_vm_library_attr(GLTANG_Execution * exec, GLTANG_Value library, const char * name, size_t length);
/** @brief `rng.name`: `next_int`, `next_float`, `next_bool` draw; `set_seed` is a method. */
GLTANG_Value gltang_vm_rng_attr(GLTANG_Execution * exec, GLTANG_Value rng, const char * name, size_t length);
/**
 * @brief `rng.name` for one of the generator's own members; `*found` is false, and nothing is made,
 *   for any other name (the attribute rule then asks the host's attributes, and the error is its).
 */
GLTANG_Value gltang_vm_rng_try_attr(GLTANG_Execution * exec, GLTANG_Value rng, const char * name, size_t length, bool * found);
/**
 * @brief Calls a native function value (a host's, or one of the engine's): the
 *   one place a native is entered, from the interpreter's `CALL` and from
 *   compiled code's thunks alike (AD-28, AD-23).
 *
 * It opens the native's activation record (`GRCORE_ACTIVATION_NATIVE`, which
 * enters the native-depth budget and gives the wrapper's C frame as a
 * conservative segment), runs the native, and closes the record. A refused enter
 * is the call's value: the recursion-limit error for the native-depth budget, the
 * out-of-memory value for the memory budget. `compiled` is true from compiled
 * code: the wrapper then hands back the native-depth units the open JIT records
 * cost, for as long as the native runs, so the same budget refuses at the same
 * nesting as in the interpreter. It is a GC point.
 *
 * @param args `argc` values; read before the first GC point, and the native is
 *   given a copy that the record pins.
 * @return The call's value, or ::GLTANG_V_UNWIND.
 */
GLTANG_Value gltang_vm_call_native(GLTANG_Execution * exec, GLTANG_Value callee, size_t argc, const GLTANG_Value * args, bool compiled);
/** @brief The value of a call whose record was refused (the native-depth budget, or the memory budget). */
GLTANG_Value gltang_vm_native_refused_value(GLTANG_Execution * exec, GRCORE_Result refused);
/**
 * @brief Calls a guest function from a native as a nested activation (AD-23).
 *
 * Opens a `REENTRY` record, pushes the function's frame with `args`, and runs the
 * interpreter loop until that frame returns; the loop enters compiled code as it
 * does for any function. A pause inside is an unwind (the record is nested, AD-5)
 * that ends at the record: the frames above it are popped and the result is
 * ::GLTANG_V_UNWIND for the native to hand on. A refused record is the call's
 * value, as for any native. Only the engine's test natives do this: a host's
 * function is opaque and cannot reach it. A GC point.
 */
GLTANG_Value gltang_vm_call_guest(GLTANG_Execution * exec, GLTANG_Value function, size_t argc, const GLTANG_Value * args);
/** @brief The member of a template value. */
static inline const GLTANG_LibraryMember * gltang_vm_template_member(GLTANG_Value v) {
  return ((const GLTANG_TemplateObject *)gltang_object(v))->member;
}

// ---------------------------------------------------------------------------
// The error list (errorlist.c)
// ---------------------------------------------------------------------------

/** @brief The default cap on the error list. */
#define GLTANG_ERROR_LIMIT_DEFAULT 1024u

/** @brief The name of the main program for the error list. */
const char * gltang_vm_main_name(const GLTANG_Execution * exec);
/** @brief The name of the template an activation runs. */
const char * gltang_vm_activation_name(const GLTANG_Execution * exec, const GLTANG_Activation * act);
/**
 * @brief Enters a swallowed error value in the list, at most once per value.
 *
 * `source` is the activation the error belongs to: its template, and the chain
 * of calls above it. Nothing happens for a value that is not an error, a
 * marker, or one already entered. Never fails: an entry that cannot be made is
 * counted as dropped.
 */
void gltang_vm_error_swallowed(GLTANG_Execution * exec, GLTANG_ErrorHow how, GLTANG_Value error, const GLTANG_Activation * source);
/** @brief Enters the stop of a template call by its budget scope. */
void gltang_vm_error_scope_limit(GLTANG_Execution * exec, const GLTANG_Activation * callee);
/**
 * @brief Called by every error creation: logs it when the host asked, and
 *   halts the run when the host asked for that.
 *
 * @return ::GLTANG_V_UNWIND when the run is to end, else `error`.
 */
GLTANG_Value gltang_vm_error_created(GLTANG_Execution * exec, GLTANG_Value error);
/** @brief Frees the list. */
void gltang_vm_errors_free(GLTANG_Execution * exec);
/** @brief The error value a scope-limited template call stands for: logged already, never halts. */
GLTANG_Value gltang_vm_make_limit_error(GLTANG_Execution * exec);
/** @brief Replaces an activation's result; a lost error it held is entered first. */
void gltang_vm_set_result(GLTANG_Execution * exec, GLTANG_Value v, bool listed);

// ---------------------------------------------------------------------------
// Template calls (template.c)
// ---------------------------------------------------------------------------

/** @brief The index of a program in the execution's table; adds it (retained) on first use. False when memory runs out. */
bool gltang_vm_program_index(GLTANG_Execution * exec, GLTANG_Program * program, uint32_t * out_index);
/**
 * @brief Makes the record of a template call: fresh variables, an empty output.
 *
 * Not yet the innermost activation: ::gltang_vm_activation_enter does that once
 * the callee's frame is pushed. NULL when memory runs out.
 */
GLTANG_Activation * gltang_vm_activation_new(GLTANG_Execution * exec, uint32_t program_index, const char * name);
/** @brief Makes `act` the innermost activation, a child of the current one. */
void gltang_vm_activation_enter(GLTANG_Execution * exec, GLTANG_Activation * act, uint32_t call_function, uint32_t call_offset);
/** @brief Makes the parent of `act` (the innermost) the innermost again; `act` is not freed. */
void gltang_vm_activation_leave(GLTANG_Execution * exec, GLTANG_Activation * act);
/** @brief Frees a record that has left (or never entered). */
void gltang_vm_activation_free(GLTANG_Execution * exec, GLTANG_Activation * act);
/**
 * @brief An output's segments, up to `length` bytes, as a string with every
 *   segment's encoding tag kept.
 */
GLTANG_Value gltang_vm_output_string(GLTANG_Execution * exec, const GLTANG_OutBuf * out, size_t length);

/** @brief Makes `act` the innermost activation: points the execution's variables, constants and output at it. */
void gltang_vm_set_activation(GLTANG_Execution * exec, GLTANG_Activation * act);
/** @brief Frees an output's buffers. */
void gltang_vm_outbuf_free(GLTANG_Execution * exec, GLTANG_OutBuf * out);
/** @brief The interpreter. */
GRCORE_Step gltang_vm_run(GLTANG_Execution * exec, GRCORE_Context * context);

#endif /* GHOTI_IO_GLTANG_VM_VM_INTERNAL_H */
