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
 * @file type.h
 * @stability stable
 *
 * Host-defined value types: a `money`, an `account`, whose values answer `+`,
 * `<`, `==`, `a.b`, `a[i]` and `a[i:j]` the way the host says.
 *
 * **One kind, many types.** Every host-defined value is of the one kind
 * ::GLTANG_KIND_CUSTOM. An *instance* is one object in the execution's heap,
 * laid out as runtime-heap's host instance (`ghoti.io/runtime-heap/host.h`):
 * a pointer to its type, a fixed number of **value slots** and a fixed number
 * of **raw bytes**, both fixed by the type and zero-filled when it is made. A
 * slot holds any value of the program (an array, a map, another instance),
 * and the collector sees it: an instance keeps what its slots hold alive, and
 * a cycle through slots is collected like any other. The raw bytes are plain
 * data the collector never looks at. Nothing else of an instance holds a
 * reference, so a type has no trace function to get wrong. An instance is
 * made, and its slots and bytes read and written, through the handle API
 * (handle.h: ::gltang_handle_make_custom and the `gltang_handle_custom_*`
 * calls). By default it is passed by reference, as a function is: storing it
 * in an array stores the same object. A type with value semantics is copied
 * where a container is (below).
 *
 * **The collector model.** What a type may keep, and how the collector sees it:
 *  - *Strong slots*: every slot not listed in `weak_slots`. It keeps what it
 *    holds alive, and the collector updates it when the object moves.
 *  - *Weak slots*: the slot indices listed in the header's `weak_slots`, in
 *    increasing order. A weak slot does not keep its target alive: once
 *    nothing else holds the target, a collection clears it, and
 *    ::gltang_handle_custom_slot_get then answers null and
 *    ::gltang_handle_custom_slot_cleared true. No host code runs when a slot
 *    clears; the host learns of it by reading. A weak slot is read and written
 *    with the same slot calls as a strong one. It holds null, a boolean, a
 *    function, or a value that is stored by reference: a string, a library, a
 *    native or template, a random generator, or an instance of a type with
 *    reference semantics. A number, an array, a map, an error and an instance
 *    of a value type are refused (each is copied, or boxed, when it is stored,
 *    so what the slot held would be a copy that nothing else holds). A weak
 *    slot is a word of the instance itself, in the instance's weak range
 *    (runtime-core's `grcore_host_type_slot_place` places the weak slots after
 *    the strong ones), so storing into one allocates nothing. A snapshot
 *    carries a weak slot's target only when something else in it reaches the
 *    target, as a collection would; one it leaves out reads null after the
 *    restore, and is not reported cleared.
 *  - *Raw bytes*: plain data the collector never reads. They are copied in and
 *    out (::gltang_handle_custom_read_bytes, ::gltang_handle_custom_write_bytes)
 *    or reached in place (::gltang_handle_custom_bytes), through a pointer that
 *    is stable until the callback returns. Under GC torture the heap puts a
 *    canary after them and scans them for a word that names a live object of
 *    the heap (runtime-heap's `host.h`): a reference kept only in raw bytes is
 *    no reference, and its target is collected.
 *  - *A finalizer*: the header's `finalizer(type, bytes, byte_count)` runs
 *    exactly once per instance, when a collection finds it unreachable or when
 *    its context is destroyed, whichever comes first. It is given the type
 *    (the registry's copy of the header, whose `user` is the descriptor's) and
 *    the instance's raw bytes, never the instance: by the time it runs the
 *    instance has no type and its slots are cleared, so nothing of it can be
 *    reached. It is plain C: it may free host memory the bytes name, and must
 *    not allocate in the engine's heap, touch another value, call the engine
 *    or run guest code. It sees whatever the bytes hold, all zeros included
 *    (an instance that was made and never written). A type with a finalizer
 *    has raw bytes: what a finalizer releases is what an instance's bytes
 *    name. The registry, its descriptors and `user` are valid while it runs,
 *    even after the host has released its own reference to the registry and
 *    the execution has been destroyed: an instance of a type with a finalizer
 *    holds a reference to its registry, which it lets go after the finalizer
 *    returns. An instance of a type with no finalizer costs nothing for it.
 *  - *Identity*: an instance's identity is its stable ID
 *    (::gltang_handle_custom_id), never its address, which a collector may
 *    change. An ID is never reused within the execution (each execution has
 *    its heap and its own IDs, so an ID names nothing in another), and holds
 *    its instance weakly: once the instance dies,
 *    ::gltang_handle_custom_from_id refuses it. A collection
 *    forgets an instance's ID before its finalizer runs, so a host that keys a
 *    table of its own by ID writes the ID into the raw bytes when it asks for it.
 *
 * **Copy semantics.** A type is a reference type (the default) or, with the
 * header's flag `GRCORE_HOST_TYPE_VALUE`, a value type. An instance of a value
 * type is copied wherever the
 * language copies an array or a map: when it is stored into a container
 * (`[m]`, `a[i] = m`, `{"k": m}`), into a slot or a container through the
 * handle API, and as an element of a container that is copied. Assigning it to a
 * variable or passing it to a function does not copy it, as for an array. The
 * copy is the type's `copy` operation when it has one and it answers (an
 * instance of the same type other than `self`, which the type is responsible
 * for making a copy and not another live value; `self`, or anything else, is
 * `Host function failed`), and otherwise the default copy: a new instance of the
 * type, each strong slot copied as a stored value is (a container deeply, an
 * instance of a value type recursively, anything else by reference), each weak
 * slot given the same target (or left cleared, as the original's is), and the
 * raw bytes and the error mark copied exactly. A copy shares the depth limit of a container's
 * (`Recursion Limit Exceeded`) and is paced as one. A value type's `==` is still
 * identity unless it implements `equal`, so a stored copy is not `==` its
 * original. An operation's answer is stored as it is (the language takes an
 * operator's value to be new), so a value type's operations answer new
 * instances, not an operand. A copy that fails (its `copy` answers an error or
 * no copy, or the depth limit) is the value of the store in Tang, as a failed
 * container copy is; through the handle API nothing is stored and the call's
 * answer becomes that error (handle.h). A value type with a finalizer must implement `copy`
 * (the default copy would duplicate a host resource its bytes name, and the
 * finalizer would release it twice), and a decline from that `copy` is
 * `Host function failed` for the same reason. On a value type with no
 * finalizer a decline makes the default copy.
 *
 * **The descriptor** (::GLTANG_TypeDescriptor) is runtime-core's engine-neutral
 * header (`GRCORE_HostType`, `ghoti.io/runtime-core/b/hosttype.h`) followed by
 * this engine's operation table (::GLTANG_TypeTable). The header says what a
 * type is, the same for every engine that runs it: its name and version, its
 * slot and byte counts, its flags (thread-safe, value semantics), a `user`
 * pointer shared by every instance, which slots are weak, its finalizer and
 * the `encode` and `decode` hooks of its raw bytes in a snapshot. The table
 * says what its instances do here. Every operation is optional. Both are
 * size-prefixed: the header by its `size`, the table by its own `size`, and
 * the table is found `header.size` bytes past the header, so a host compiled
 * against a shorter header of either still works. The registry copies the
 * descriptor when it is added, so the host's struct need not outlive the
 * call.
 *
 * **The registry** (::GLTANG_TypeRegistry) holds descriptors. The host
 * creates it, adds each descriptor with ::gltang_type_registry_add (which
 * gives the ::GLTANG_Type, the handle a host makes instances with), and
 * attaches it to an execution with ::gltang_execution_attach_types. Attaching **seals** it: a sealed registry refuses `add`, and
 * is read by every execution and thread with no lock. The execution retains it
 * for its whole life. A registry holding a type that is not thread-safe is
 * **bound** to the first context it is attached to, and attaching it to an
 * execution of any other context is refused. A registry is **replaced** by its
 * next generation (::gltang_type_registry_next_generation): the same id, the
 * next generation, filled and sealed afresh. Its types are new types, so
 * anything keyed by a type of the old generation misses.
 *
 * **Identity.** A type is the same type as another only if its registry id,
 * its registry generation, its name and its version are all the same: two
 * registries that each hold a `money` version 1 hold two types, and so do two
 * generations of one registry. A registry's id is unique in the process and
 * never reused. A type's *table hash* covers what it declares (runtime-core's
 * `grcore_host_type_hash` of the header and the operations it implements:
 * name, version, slot and byte counts, thread safety, copy semantics and weak
 * slots; and its guest calls, finalizer, snapshot hooks and debugger view when
 * it declares them), never an address. One execution holds one type of a name
 * and version: its instances live in a heap that knows a type by its name and
 * version, which is also how a snapshot names it.
 *
 * **Operations.** An operation is a host callback, called as a native is
 * (handle.h): it is given the call object and handles, it reads and makes
 * values through the handle API, it is charged fuel as a native call plus the
 * bytes it answers, it takes a unit of native depth, it may poll the runtime
 * with ::gltang_call_poll, and it runs as host code, so it cannot destroy or
 * reconfigure the execution. It answers with one of the ::GLTANG_OpStatus
 * values:
 *  - ::GLTANG_OP_OK: the answer is the value set with a
 *    `gltang_call_return_*` call (::gltang_call_return_handle for any value),
 *    null when none was set;
 *  - ::GLTANG_OP_DECLINE: this type has no answer for these operands. A
 *    decline is a status and nothing else: no value is made, nothing is
 *    allocated, no error is logged;
 *  - ::GLTANG_OP_ERROR: the answer is the error value of the kind set with
 *    ::gltang_call_return_error (`Host function failed` when none was set).
 *
 * A handle or an allocation that cannot be made, or a poll that stops the
 * run, makes the operation's value `Out of memory` or stops the run, exactly
 * as for a native, whatever it returns.
 *
 * **Binary operators and comparisons, with reflection.** When either operand
 * of `+ - * / %`, `< <= > >=` or `== !=` is a custom value:
 *  0. except for `==` and `!=`, if the other operand is an error, that error
 *     is the value and no operation is called (as a string's `+` gives its
 *     error operand), so `money + (1 / 0)` is `Divide by zero`;
 *  1. if the left operand is custom, its operation is called with `self` the
 *     left, `other` the right and `self_is_lhs` true;
 *  2. if that declines (or the left is not custom) and the right operand is
 *     custom, the *same* operation of the right operand is called with `self`
 *     the right, `other` the left and `self_is_lhs` false, and it computes
 *     `other OP self`;
 *  3. if that declines too, the value is the language's `Not supported`
 *     error, made then and only then.
 *
 * So `3 + money` and `money + 3` both reach `money`'s add, with `self_is_lhs`
 * false and true. A built-in left operand has no rule for a custom right
 * operand in this version: `"x" + money` is `money`'s reflected add, never an
 * empty string. `is_assignment` is true for `+=` and the other compound
 * assignments, which assign the answer back to the variable on the left: the
 * assignment's target is the left operand, so it is `self` only when
 * `self_is_lhs` is true (a reflected call of `n += money` gets `is_assignment`
 * true with `self` the right operand, which is not assigned to). An instance
 * is shared by every variable and container that holds it, so an operation
 * that updates its operand in place changes what all of them see; one that
 * must not makes a new instance. Pairs of built-in kinds behave as they
 * always have.
 *
 * **Equality.** `==` calls `equal` and `!=` calls `not_equal`, each with
 * reflection, before any rule of the language. A `!=` that both declined asks
 * `equal` the same way and is false only when `equal` answers exactly `true`. When
 * every operation declines, two custom values are equal only if they are the
 * same object, and a custom value is never equal to a value of another kind.
 * Inside an array comparison an element pair with a custom side asks `equal`
 * the same way: only `true` makes the elements equal, and an error it answers
 * is the value of the whole comparison, as it is at the top level.
 * Map keys stay strings: a type needs no hash (a host that needs one for its
 * own tables has ::gltang_handle_custom_identity_hash).
 *
 * **The other operations** (negate, attribute get and set, index get and set,
 * slice) are called on their custom operand; an empty entry, or a decline,
 * gives the error the language gives for a value with no such operation:
 * `Not implemented` for an attribute read, `Not supported` for the others.
 *
 * **Iteration.** `for (x : v)` over a custom `v` calls `iterator_begin(v)`.
 * Its answer drives the loop: a custom value whose type has `iterator_next`
 * (typically a new instance; `v` itself is allowed), or an array, which is
 * iterated as an array is. Anything else, a missing `iterator_begin` and a
 * decline are `Not supported`, the loop's value. Each step calls
 * `iterator_next(iterator)`: ::GLTANG_OP_OK with the item set yields it (null
 * when none was set), ::GLTANG_OP_DONE ends the loop, an error answer ends it
 * and is the loop's value, and a decline ends it with `Not supported`. The
 * iterator is held by the loop, so the collector sees it.
 *
 * **Calls.** `v(a, b)` calls `call(v, args, argc)` with the arguments as
 * handles; its answer is the value. A missing entry or a decline is
 * `Invalid function call`. A callable instance is a value, not a function: it
 * cannot be given where only a function is accepted.
 *
 * **Casts.** `v as int|float|bool|string` calls `cast(v, target)` first when
 * the type has one. A decline falls to the defaults: `bool` is the
 * truthiness below, `string` is `to_string`, and `int` and `float` are
 * `Not supported`. A cast to `string` of an instance with neither `cast` nor
 * `to_string` is `Not supported`.
 *
 * **Truthiness.** `truthy` sets `*out_truthy`; a decline, or no entry, is
 * true. An instance marked as standing for an error
 * (::gltang_handle_custom_set_error) is falsy and its type is not asked, in
 * `as bool` too. When `truthy` answers an error (::GLTANG_OP_ERROR, or an error
 * set through the call object), the error is falsy, and each site does one of
 * two things with it. It is the *value* of `!v`, of `v && x` (in place of `v`)
 * and of `v as bool`. It is *treated as false and recorded as discarded* (as
 * an expression statement's error value is, ::GLTANG_ERROR_HOW_DISCARDED) in
 * `if`, `while`, `do ... while`, `?:` and as the left side of `v || x`, where
 * it is the value of nothing.
 *
 * **Printing.** `print` answers a string that is appended to the output with
 * each segment's own tag, so it is escaped per segment exactly as a string's
 * is. `to_string` answers the string used for `as string`, for the element
 * rendering of an instance inside an array or map, and (when there is no
 * `print`) for `print`. With neither, `print` appends nothing and an element
 * shows `Custom: name`. An answer that is not a string is
 * `Host function failed`, and nothing partial is appended.
 *
 * **Standing for an error.** ::gltang_handle_custom_set_error marks one
 * instance. It is falsy, and where an engine error value contaminates (an
 * operand of an operator, a function's result, a statement's value) it
 * does too. It is *not* an engine error: it is never in the error list, never
 * fires the error-created hook, and has no error kind.
 *
 * **Attributes on built-in kinds.** ::gltang_type_registry_add_attribute adds
 * `s.slug` to strings (and to integers, floats, booleans, arrays, functions
 * and random generators). A built-in name always wins; maps and libraries
 * take none, since their names are the user's keys and members.
 *
 * **Lifetimes.** Every operand of an operation (`self`, the other operands, a
 * call's `args`) is pinned for the call: the collector neither frees nor moves
 * it while the callback runs, so ::gltang_handle_custom_bytes of an operand
 * costs no pin. The handles an operation is given are valid until the callback
 * returns and no longer; to keep a
 * value, store it in a slot (::gltang_handle_custom_slot_set) or promote it
 * (::gltang_handle_promote). An answer set with ::gltang_call_return_handle is
 * read when the callback returns, and an iterator's item is copied into the
 * loop's variable then: the handle need not outlive the call.
 * `iterator_begin` runs once each time the loop is *entered*, so a loop nested
 * in another calls it once per iteration of the outer one; each entry is a new
 * iterator. A callback gets its operands in a copy held by the call; up to
 * sixteen operands beside `self` (a call's arguments) the copy is in the
 * engine's frame, and past that it is a transient block of host memory (cutil's
 * allocator, not the execution's heap), made even when the callback declines,
 * so that the decline path of such a call makes allocations but no heap object.
 *
 * **A marked instance as the operand of an operation.** An instance marked as
 * standing for an error is an error value only where the rules above say so:
 * falsy, and contaminating as an operand of an operator, in assignment, as a
 * function's result and as a statement's value. It is an ordinary instance
 * everywhere else: as the source of a `for` it is asked for its
 * `iterator_begin`, as a callee for its `call`, and as an operand of
 * `as int|float|string` for its `cast` (and `to_string`); only `as bool` is
 * false without asking.
 *
 * **Calling guest code (the resumable protocol, AD-23).** An operation a type
 * lists in `resumable_ops` (a bit `1u << GLTANG_TYPE_OP_*` for each) may ask the
 * engine to call a function, a template, a native or a callable instance and
 * to be called again with the result. It makes the request with
 * ::gltang_call_guest, naming an entry of the type's `continuations` table, and
 * returns ::GLTANG_OP_PENDING at once and touching nothing but its return. The
 * engine closes the callback (no scope, handle, text pointer, native-depth unit
 * or activation record of it is live from then on), runs the callee as a `CALL`
 * would, and calls the continuation, in a new callback with the same arguments,
 * with the callee's value. The continuation's status continues the operation
 * exactly as the original callback's would have: `OK` is the answer, `DECLINE`
 * falls to the reflected operand (or the next rule), `ERROR` is the error,
 * `DONE` ends an iterator, and `PENDING` with a new request chains. An error the
 * callee produced is an ordinary value to the continuation (Tang has no
 * catchable exception); a callee the run cannot enter (argument count, depth) is
 * the same error value; a limit that unwinds the run stops it and no continuation
 * is called. Any operation except `truthy` and `copy` may be resumable; an operation not
 * listed is opaque and its request is refused. A callee that is itself a
 * resumable native or a callable instance whose `call` is pending chains.
 * A pause inside the callee, and a resume on another thread, need nothing of the
 * type: nothing of it is on the C stack. Operations the engine reaches from
 * inside a C loop (the element comparison of an array `==`, the element text of
 * a container) cannot suspend, and run a request as a nested activation: the
 * callee must be a Tang function there, and a pause inside it is an unwind.
 *
 * **Snapshots and the debugger.** A snapshot writes an instance's type by its
 * name, version and table hash (::gltang_type_table_hash), its slots as the
 * values they hold (a weak slot as its target when the image holds it, and
 * cleared otherwise), its flags, and its raw bytes through the header's
 * `encode`; a restore finds the type of that name and version among the
 * destination execution's attached registries, requires the same table hash,
 * and rebuilds the bytes through `decode`. The bytes may name host memory, so
 * nothing writes them but the type: a type with raw bytes and no `encode`
 * makes a take refuse, and a type the destination does not have (or has with
 * another table) makes a restore refuse; each names the type
 * (::gltang_snapshot_refused_type, ::gltang_snapshot_refused_type_name). An
 * `encode` or `decode` that answers anything but `GRCORE_OK` refuses too. A
 * type with no raw bytes needs no hook. A restored instance of a type with a
 * finalizer is finalized like any other, once its `decode` has run; one whose
 * restore was refused never is.
 * The debugger's view of an instance is the type's name and its slots, or the
 * text of the type's `inspect` member, which is plain C over the raw bytes: no
 * host callback runs while a debugger reads a paused execution.
 *
 * **Threads.** A registry is built on one thread. Once sealed, it and its
 * descriptors may be read from any thread. ::gltang_type_registry_retain and
 * ::gltang_type_registry_release are safe from any thread. An instance
 * belongs to one execution.
 */

#ifndef GHOTI_IO_GLTANG_TYPE_H
#define GHOTI_IO_GLTANG_TYPE_H

#include <ghoti.io/lang-tang/macros.h>

#include <ghoti.io/lang-tang/core.h>
#include <ghoti.io/lang-tang/handle.h>
#include <ghoti.io/runtime-core/b/hosttype.h>

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/** @brief The longest a type's name is, in bytes: runtime-core's `GRCORE_HOST_TYPE_NAME_MAX`. */
#define GLTANG_TYPE_NAME_MAX GRCORE_HOST_TYPE_NAME_MAX

/** @brief The most value slots an instance has: runtime-core's `GRCORE_HOST_TYPE_SLOTS_MAX`. */
#define GLTANG_TYPE_SLOTS_MAX GRCORE_HOST_TYPE_SLOTS_MAX

/** @brief The most raw bytes an instance has (1 MiB): runtime-core's `GRCORE_HOST_TYPE_BYTES_MAX`. */
#define GLTANG_TYPE_BYTES_MAX GRCORE_HOST_TYPE_BYTES_MAX

/** @brief A set of descriptors, sealed when it is attached. Opaque; reference counted. */
typedef struct GLTANG_TypeRegistry GLTANG_TypeRegistry;

/** @brief What an operation answers. */
typedef enum GLTANG_OpStatus {
  GLTANG_OP_OK = 0,   ///< Answered: the value set through the call object.
  GLTANG_OP_DECLINE,  ///< No answer for these operands: the next rule is tried.
  GLTANG_OP_ERROR,    ///< Failed: the error kind set through the call object.
  GLTANG_OP_DONE,     ///< No more items: valid only from an iterator's `iterator_next`; from any other operation it is `Host function failed`.
  GLTANG_OP_PENDING   ///< A guest call was requested with ::gltang_call_guest: return at once. From a callback that made no request, or after one it did not return it from, it is `Host function failed`.
} GLTANG_OpStatus;

/**
 * @brief The operations of a type, in the order a table hash lists them: each
 *   is the identifier `grcore_host_type_hash` is given for it. A bit of
 *   ::GLTANG_TypeTable::resumable_ops is `1u << GLTANG_TYPE_OP_*`.
 */
typedef enum GLTANG_TypeOp {
  GLTANG_TYPE_OP_ADD = 0,
  GLTANG_TYPE_OP_SUBTRACT,
  GLTANG_TYPE_OP_MULTIPLY,
  GLTANG_TYPE_OP_DIVIDE,
  GLTANG_TYPE_OP_MODULO,
  GLTANG_TYPE_OP_NEGATE,
  GLTANG_TYPE_OP_LESS,
  GLTANG_TYPE_OP_LESS_EQUAL,
  GLTANG_TYPE_OP_GREATER,
  GLTANG_TYPE_OP_GREATER_EQUAL,
  GLTANG_TYPE_OP_EQUAL,
  GLTANG_TYPE_OP_NOT_EQUAL,
  GLTANG_TYPE_OP_ATTRIBUTE_GET,
  GLTANG_TYPE_OP_ATTRIBUTE_SET,
  GLTANG_TYPE_OP_INDEX_GET,
  GLTANG_TYPE_OP_INDEX_SET,
  GLTANG_TYPE_OP_SLICE,
  GLTANG_TYPE_OP_ITERATOR_BEGIN,
  GLTANG_TYPE_OP_ITERATOR_NEXT,
  GLTANG_TYPE_OP_CALL,
  GLTANG_TYPE_OP_CAST,
  GLTANG_TYPE_OP_TRUTHY,  ///< Never resumable: its answer is needed at once by a jump.
  GLTANG_TYPE_OP_PRINT,
  GLTANG_TYPE_OP_TO_STRING,
  GLTANG_TYPE_OP_COPY,    ///< Never resumable: the copy is made inside the language's container copy, which cannot suspend.
  GLTANG_TYPE_OP_COUNT
} GLTANG_TypeOp;

/**
 * @brief The continuation of a guest call (::gltang_call_guest): called with
 *   the callee's value, in a new callback whose call object has the same
 *   arguments as the callback that asked.
 *
 * @param call The call: answer through it, and make handles in it. Its
 *   arguments (::gltang_call_arg, ::gltang_call_bound) are those of the entry;
 *   ::gltang_call_resume_step says which step of the operation asked.
 * @param user The descriptor's `user` (a type), or the member's (a native).
 * @param state The handle the request named, or a null handle; in this scope.
 * @param result The callee's value, in this scope: an error value if the callee
 *   could not be entered or answered one.
 * @return What the original callback may return, including ::GLTANG_OP_PENDING
 *   with a new request. For a native: ::GLTANG_OP_OK answers,
 *   ::GLTANG_OP_ERROR fails with the kind set, and ::GLTANG_OP_PENDING after a
 *   new ::gltang_call_guest chains; ::GLTANG_OP_DECLINE, ::GLTANG_OP_DONE and a
 *   ::GLTANG_OP_PENDING that asked for nothing are `Host function failed`.
 */
typedef GLTANG_OpStatus (*GLTANG_ContinuationFn)(GLTANG_NativeCall * call,
    void * user, GLTANG_Handle state, GLTANG_Handle result);

/** @brief One entry of a continuation table: its name (a stable identity) and its function. Its index in the table is what ::gltang_call_guest names. */
typedef struct GLTANG_Continuation {
  const char * name;             ///< 1 to ::GLTANG_TYPE_NAME_MAX of `[A-Za-z0-9_]`, not starting with a digit, unique in the table. Copied.
  GLTANG_ContinuationFn function;
} GLTANG_Continuation;

/** @brief The most continuations one table holds. */
#define GLTANG_CONTINUATIONS_MAX 256u

/** @brief What a cast converts to (the target of a type's `cast`). */
typedef enum GLTANG_CastTarget {
  GLTANG_CAST_TARGET_INT = 0,  ///< `v as int`
  GLTANG_CAST_TARGET_FLOAT,    ///< `v as float`
  GLTANG_CAST_TARGET_BOOL,     ///< `v as bool`
  GLTANG_CAST_TARGET_STRING    ///< `v as string`
} GLTANG_CastTarget;

/**
 * @brief A binary operator: `+ - * / %`.
 *
 * @param call The call: answer through it, and make handles in it.
 * @param user The descriptor's `user`.
 * @param self The operand whose type this is.
 * @param other The other operand, of any kind.
 * @param self_is_lhs Whether `self` is the left operand: false for the
 *   reflected call, which computes `other OP self`.
 * @param is_assignment Whether the expression is a compound assignment (`+=`),
 *   whose target is the left operand (`self` only when `self_is_lhs`).
 */
typedef GLTANG_OpStatus (*GLTANG_TypeBinaryFn)(GLTANG_NativeCall * call,
    void * user, GLTANG_Handle self, GLTANG_Handle other, bool self_is_lhs,
    bool is_assignment);

/** @brief A comparison: `< <= > >= == !=`; as ::GLTANG_TypeBinaryFn. */
typedef GLTANG_OpStatus (*GLTANG_TypeCompareFn)(GLTANG_NativeCall * call,
    void * user, GLTANG_Handle self, GLTANG_Handle other, bool self_is_lhs);

/** @brief A unary operator: `-self`. */
typedef GLTANG_OpStatus (*GLTANG_TypeUnaryFn)(GLTANG_NativeCall * call,
    void * user, GLTANG_Handle self);

/** @brief `self.name`; `name` is a string. */
typedef GLTANG_OpStatus (*GLTANG_TypeAttrGetFn)(GLTANG_NativeCall * call,
    void * user, GLTANG_Handle self, GLTANG_Handle name);

/**
 * @brief `self.name = value`. With no answer set, the expression's value is
 *   `value`, as for any assignment.
 */
typedef GLTANG_OpStatus (*GLTANG_TypeAttrSetFn)(GLTANG_NativeCall * call,
    void * user, GLTANG_Handle self, GLTANG_Handle name, GLTANG_Handle value);

/** @brief `self[index]`; the index is any value. */
typedef GLTANG_OpStatus (*GLTANG_TypeIndexGetFn)(GLTANG_NativeCall * call,
    void * user, GLTANG_Handle self, GLTANG_Handle index);

/**
 * @brief `self[index] = value`. With no answer set, the expression's value is
 *   `value`.
 */
typedef GLTANG_OpStatus (*GLTANG_TypeIndexSetFn)(GLTANG_NativeCall * call,
    void * user, GLTANG_Handle self, GLTANG_Handle index, GLTANG_Handle value);

/**
 * @brief `self[start:stop:step]`. A part the source leaves out is null, as a
 *   part that is null is.
 */
typedef GLTANG_OpStatus (*GLTANG_TypeSliceFn)(GLTANG_NativeCall * call,
    void * user, GLTANG_Handle self, GLTANG_Handle start, GLTANG_Handle stop,
    GLTANG_Handle step);

/**
 * @brief `for (x : self)`: starts an iteration. The answer is the iterator: a
 *   custom value whose type has `iterator_next` (often a new instance; `self`
 *   itself is allowed) or an array. Any other answer is `Not supported`.
 */
typedef GLTANG_OpStatus (*GLTANG_TypeIteratorBeginFn)(GLTANG_NativeCall * call,
    void * user, GLTANG_Handle self);

/**
 * @brief One step of an iteration; `self` is the iterator ::GLTANG_TypeIteratorBeginFn
 *   answered. ::GLTANG_OP_OK with the item set yields it (null when none was
 *   set), ::GLTANG_OP_DONE ends the loop, ::GLTANG_OP_ERROR ends it with the
 *   error as the loop's value, and ::GLTANG_OP_DECLINE ends it with
 *   `Not supported`.
 */
typedef GLTANG_OpStatus (*GLTANG_TypeIteratorNextFn)(GLTANG_NativeCall * call,
    void * user, GLTANG_Handle self);

/**
 * @brief `self(args...)`. `args` are handles in the callback's scope.
 */
typedef GLTANG_OpStatus (*GLTANG_TypeCallFn)(GLTANG_NativeCall * call,
    void * user, GLTANG_Handle self, const GLTANG_Handle * args, size_t argc);

/** @brief `self as int|float|bool|string`; a decline falls to the defaults. */
typedef GLTANG_OpStatus (*GLTANG_TypeCastFn)(GLTANG_NativeCall * call,
    void * user, GLTANG_Handle self, GLTANG_CastTarget target);

/**
 * @brief Truthiness: set `*out_truthy` and answer ::GLTANG_OP_OK. A decline is
 *   true. `*out_truthy` starts true.
 */
typedef GLTANG_OpStatus (*GLTANG_TypeTruthyFn)(GLTANG_NativeCall * call,
    void * user, GLTANG_Handle self, bool * out_truthy);

/**
 * @brief `print self`: the answer is a string (any encoding, any segments)
 *   appended to the output with each segment's own tag.
 */
typedef GLTANG_OpStatus (*GLTANG_TypePrintFn)(GLTANG_NativeCall * call,
    void * user, GLTANG_Handle self);

/**
 * @brief The type's text: the answer is a string. Used for `as string`, for
 *   the element rendering inside an array or map, and by `print` when the
 *   type has no `print`.
 */
typedef GLTANG_OpStatus (*GLTANG_TypeToStringFn)(GLTANG_NativeCall * call,
    void * user, GLTANG_Handle self);

/**
 * @brief An attribute a host adds to a built-in kind (`s.slug`): the answer
 *   is the attribute's value. A decline is `Not implemented`.
 */
typedef GLTANG_OpStatus (*GLTANG_HostAttributeFn)(GLTANG_NativeCall * call,
    void * user, GLTANG_Handle self);

/**
 * @brief The copy of an instance of a value type: the answer is an instance of
 *   the same type other than `self` (normally one the callback made, the type
 *   being responsible for its being a copy), which is stored in place of
 *   `self`. A decline makes the default copy, except on a type with a
 *   finalizer, where it is `Host function failed`. An answer that is not an
 *   instance of the type, or that is `self`, is `Host function failed`. It
 *   cannot ask for a guest call.
 */
typedef GLTANG_OpStatus (*GLTANG_TypeCopyFn)(GLTANG_NativeCall * call,
    void * user, GLTANG_Handle self);

/**
 * @brief The debugger's text for an instance, in place of its slots.
 *
 * Plain C, as `snprintf` is: it writes at most `size` bytes (the last a NUL)
 * and answers the length the whole text has. It is called while the execution
 * is paused, from the thread the debugger reads on, and must not call any other
 * lang-tang function. The engine shows at most the first kilobyte.
 *
 * @param user The descriptor's `user`.
 * @param bytes The instance's raw bytes. Read only; valid for the call only.
 * @param byte_count The type's byte count.
 * @param buffer Where to write; NULL when `size` is 0.
 * @param size The buffer's size.
 * @return The text's length, not counting the NUL.
 */
typedef size_t (*GLTANG_TypeInspectFn)(void * user, const void * bytes, size_t byte_count, char * buffer, size_t size);

/**
 * @brief The operation table of a type: what its instances do in this engine.
 *   Size-prefixed: `size` is `sizeof(GLTANG_TypeTable)` as the host compiled
 *   it (::GLTANG_TYPE_DESCRIPTOR_INIT sets it), and zero what you do not use.
 *
 * It is found `header.size` bytes past the descriptor's header
 * (`grcore_host_type_table`), never at a member offset, so a host compiled
 * against a shorter runtime-core header still has its table read. Members are
 * added only at the end. A registry reads a member only when `size` covers it,
 * so a module compiled against this header keeps working with a later engine,
 * the members it does not know being empty.
 */
typedef struct GLTANG_TypeTable {
  size_t size;                   ///< `sizeof(GLTANG_TypeTable)` as the host compiled it.
  GLTANG_TypeBinaryFn add;       ///< `+`
  GLTANG_TypeBinaryFn subtract;  ///< `-`
  GLTANG_TypeBinaryFn multiply;  ///< `*`
  GLTANG_TypeBinaryFn divide;    ///< `/`
  GLTANG_TypeBinaryFn modulo;    ///< `%`
  GLTANG_TypeUnaryFn negate;     ///< unary `-`
  GLTANG_TypeCompareFn less;           ///< `<`
  GLTANG_TypeCompareFn less_equal;     ///< `<=`
  GLTANG_TypeCompareFn greater;        ///< `>`
  GLTANG_TypeCompareFn greater_equal;  ///< `>=`
  GLTANG_TypeCompareFn equal;          ///< `==`
  GLTANG_TypeCompareFn not_equal;      ///< `!=`
  GLTANG_TypeAttrGetFn attribute_get;  ///< `self.name`
  GLTANG_TypeAttrSetFn attribute_set;  ///< `self.name = value`
  GLTANG_TypeIndexGetFn index_get;     ///< `self[index]`
  GLTANG_TypeIndexSetFn index_set;     ///< `self[index] = value`
  GLTANG_TypeSliceFn slice;            ///< `self[start:stop:step]`
  GLTANG_TypeIteratorBeginFn iterator_begin;  ///< `for (x : self)`
  GLTANG_TypeIteratorNextFn iterator_next;    ///< one step of an iterator of this type
  GLTANG_TypeCallFn call;                     ///< `self(args...)`
  GLTANG_TypeCastFn cast;                     ///< `self as int|float|bool|string`
  GLTANG_TypeTruthyFn truthy;                 ///< `if (self)`, `!self`, `self && x`, `self as bool`
  GLTANG_TypePrintFn print;                   ///< `print self`
  GLTANG_TypeToStringFn to_string;            ///< `self as string`, an element's text
  uint32_t resumable_ops;                     ///< A bit `1u << GLTANG_TYPE_OP_*` for each operation that may call guest code; not `truthy` or `copy`, and only an operation the type implements.
  const GLTANG_Continuation * continuations;  ///< The table ::gltang_call_guest names an index of; copied. Needed when `resumable_ops` is not 0.
  size_t continuation_count;                  ///< Entries of `continuations`, at most ::GLTANG_CONTINUATIONS_MAX.
  GLTANG_TypeCopyFn copy;                     ///< A value type's copy; NULL for the default copy. Refused on a reference type.
  GLTANG_TypeInspectFn inspect;               ///< The debugger's text for an instance; NULL to show its slots.
} GLTANG_TypeTable;

/** @brief The smallest `size` a table may state: every operator through `slice`. */
#define GLTANG_TYPE_TABLE_MIN_SIZE \
  (offsetof(GLTANG_TypeTable, slice) + sizeof(GLTANG_TypeSliceFn))

/**
 * @brief What a type is: runtime-core's engine-neutral header, then this
 *   engine's operation table (type.h, "The descriptor").
 *
 * The header's members are runtime-core's (`GRCORE_HostType`): `size`, `name`
 * (1 to ::GLTANG_TYPE_NAME_MAX of `[A-Za-z0-9_]`, not starting with a digit),
 * `version`, `slot_count` (at most ::GLTANG_TYPE_SLOTS_MAX), `byte_count` (at
 * most ::GLTANG_TYPE_BYTES_MAX), `flags` (`GRCORE_HOST_TYPE_THREAD_SAFE`:
 * its operations and `user` may be used from several threads at once;
 * `GRCORE_HOST_TYPE_VALUE`: value semantics), `user` (given to every
 * operation; immutable once attached, or synchronised by the host),
 * `finalizer`, `encode` and `decode` (with each other or neither), and
 * `weak_slots` with `weak_slot_count` (the weak slot indices, strictly
 * increasing, each below `slot_count`). The registry copies all of it, the
 * name and the list of weak slots included.
 */
typedef struct GLTANG_TypeDescriptor {
  GRCORE_HostType header;        ///< What the type is, for every engine.
  GLTANG_TypeTable table;        ///< What it does here: `header.size` bytes past the header.
} GLTANG_TypeDescriptor;

/**
 * @brief An initialiser of a table that sets `size` and zeroes the rest.
 *
 * Every member is listed, by position, because the shorter forms are refused by
 * a host built with `-Wextra -Werror`: `{sizeof(...)}` and C++20's
 * `{.size = ...}` both draw `-Wmissing-field-initializers` from g++ (C accepts
 * the designated form, C++17 has none). A member added later is added here too.
 */
#define GLTANG_TYPE_TABLE_INIT {sizeof(GLTANG_TypeTable), NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, 0u, NULL, 0u, NULL, NULL}

/**
 * @brief An initialiser that sets both sizes and zeroes the rest:
 *   `GLTANG_TypeDescriptor d = GLTANG_TYPE_DESCRIPTOR_INIT;`, then set
 *   `d.header.name`, `d.header.version` and what else the type uses.
 */
#define GLTANG_TYPE_DESCRIPTOR_INIT {GRCORE_HOST_TYPE_INIT(NULL, 0u), GLTANG_TYPE_TABLE_INIT}

/**
 * @brief Creates an empty registry, generation 1, with a reference count of one.
 *
 * @param out_registry Receives it. Written only on success.
 * @return ::GLTANG_OK; ::GLTANG_ERR_INVALID for NULL; ::GLTANG_ERR_OOM.
 */
GLTANG_API GLTANG_Result gltang_type_registry_create(
    GLTANG_TypeRegistry ** out_registry);

/**
 * @brief Creates the registry that replaces `registry`: the same id, the next
 *   generation, empty and unsealed, with a reference count of one.
 *
 * `registry` is unchanged and stays valid for whoever holds it. The new one's
 * types are new types (::gltang_type_same tells them from the old ones'), and
 * it is bound to no context.
 *
 * @param registry The registry it replaces, sealed or not.
 * @param out_registry Receives the replacement. Written only on success.
 * @return ::GLTANG_OK; ::GLTANG_ERR_INVALID for NULL or a generation at its
 *   maximum; ::GLTANG_ERR_OOM.
 */
GLTANG_API GLTANG_Result gltang_type_registry_next_generation(
    const GLTANG_TypeRegistry * registry, GLTANG_TypeRegistry ** out_registry);

/** @brief Adds a reference. Safe from any thread. NULL is a no-op. */
GLTANG_API GLTANG_TypeRegistry * gltang_type_registry_retain(
    GLTANG_TypeRegistry * registry);

/**
 * @brief Drops a reference; the last one frees the registry and its types.
 *   Safe from any thread. NULL is a no-op.
 */
GLTANG_API void gltang_type_registry_release(GLTANG_TypeRegistry * registry);

/**
 * @brief Adds a type: copies the descriptor, and gives the type.
 *
 * @param registry An unsealed registry.
 * @param descriptor The descriptor; read during the call only.
 * @param out_type Receives the type, valid while the registry lives; may be
 *   NULL. Written only on success.
 * @return ::GLTANG_OK; ::GLTANG_ERR_INVALID for a NULL argument, a sealed
 *   registry, a header runtime-core's `grcore_host_type_check` refuses (its
 *   size, a name that is not 1 to ::GLTANG_TYPE_NAME_MAX identifier characters,
 *   a slot or byte count past its maximum, a flag it does not know, one of
 *   `encode` and `decode` without the other, a weak slot list that is not
 *   strictly increasing or names an index past `slot_count`), a table `size`
 *   below ::GLTANG_TYPE_TABLE_MIN_SIZE, a name and version the registry already
 *   holds, a `resumable_ops` that names `truthy` or `copy`, a `copy` on a
 *   reference type, a value type with a `finalizer` and no `copy`, or a
 *   `finalizer` on a type with no raw bytes; ::GLTANG_ERR_OOM.
 */
GLTANG_API GLTANG_Result gltang_type_registry_add(
    GLTANG_TypeRegistry * registry, const GLTANG_TypeDescriptor * descriptor,
    const GLTANG_Type ** out_type);

/**
 * @brief Adds an attribute to a built-in kind: `value.name` reads as `fn`
 *   answers (`s.slug`). Get only.
 *
 * A built-in name always wins (`s.html`, `s.length`, `a.size`, the members of a
 * random generator), so a module cannot change what a built-in means; the
 * function is reached only for a name the kind does not have. The functions
 * are called as a type's operations are, and a decline is `Not implemented`.
 * A sealed registry is read by every execution that attached it, on any
 * thread, with no lock, so `fn` and `user` must be usable from several threads
 * at once (an attribute has no `thread_safe` flag of its own: the registry is
 * not bound to a context by it).
 *
 * @param registry An unsealed registry.
 * @param kind ::GLTANG_KIND_INTEGER, ::GLTANG_KIND_FLOAT, ::GLTANG_KIND_BOOL,
 *   ::GLTANG_KIND_STRING, ::GLTANG_KIND_ARRAY, ::GLTANG_KIND_FUNCTION or
 *   ::GLTANG_KIND_RNG.
 * @param name 1 to ::GLTANG_TYPE_NAME_MAX identifier characters; copied.
 * @param fn The attribute.
 * @param user Given to `fn`.
 * @return ::GLTANG_OK; ::GLTANG_ERR_INVALID for a NULL argument, a sealed
 *   registry, a kind other than the above (a map's names are its keys, a
 *   library's are its members, and a custom value's type has its own
 *   `attribute_get`), a bad name, or a kind and name the registry holds
 *   already; ::GLTANG_ERR_OOM. Attaching a registry whose kind and name an
 *   attached registry holds is refused by ::gltang_execution_attach_types.
 */
GLTANG_API GLTANG_Result gltang_type_registry_add_attribute(
    GLTANG_TypeRegistry * registry, GLTANG_ValueKind kind, const char * name,
    GLTANG_HostAttributeFn fn, void * user);

/** @brief Whether the registry is sealed (it has been attached). */
GLTANG_API bool gltang_type_registry_sealed(const GLTANG_TypeRegistry * registry);

/** @brief The registry's id: unique in the process, never reused, never 0; kept by its next generation. 0 for NULL. */
GLTANG_API uint64_t gltang_type_registry_id(const GLTANG_TypeRegistry * registry);

/** @brief The registry's generation: 1 for a new registry, one more for each ::gltang_type_registry_next_generation. 0 for NULL. */
GLTANG_API uint64_t gltang_type_registry_generation(const GLTANG_TypeRegistry * registry);

/** @brief How many types the registry holds. */
GLTANG_API size_t gltang_type_registry_count(const GLTANG_TypeRegistry * registry);

/**
 * @brief The type of a name and version in the registry, or NULL.
 */
GLTANG_API const GLTANG_Type * gltang_type_registry_find(
    const GLTANG_TypeRegistry * registry, const char * name, uint32_t version);

/** @brief The type's name (the registry's copy); NULL for NULL. */
GLTANG_API const char * gltang_type_name(const GLTANG_Type * type);

/** @brief The type's version; 0 for NULL. */
GLTANG_API uint32_t gltang_type_version(const GLTANG_Type * type);

/** @brief The registry the type is in; NULL for NULL. */
GLTANG_API const GLTANG_TypeRegistry * gltang_type_registry(const GLTANG_Type * type);

/** @brief The descriptor's `user`; NULL for NULL. */
GLTANG_API void * gltang_type_user(const GLTANG_Type * type);

/** @brief The type's slot count; 0 for NULL. */
GLTANG_API uint32_t gltang_type_slot_count(const GLTANG_Type * type);

/** @brief The type's raw-byte count; 0 for NULL. */
GLTANG_API uint32_t gltang_type_byte_count(const GLTANG_Type * type);

/**
 * @brief The type's table hash: runtime-core's `grcore_host_type_hash` of its
 *   header and the operations it implements (each by its ::GLTANG_TypeOp),
 *   which covers its name, version, slot and byte counts, thread safety, copy
 *   semantics and weak slots; and, when it declares any, its resumable mask
 *   and the count, index and name of each continuation; and, when it declares
 *   any, whether it has a finalizer, snapshot hooks and a debugger view. Never
 *   of an address, so the same descriptor gives the same hash in every
 *   process; a descriptor that declares none of the engine's own members
 *   hashes as runtime-core's hash of its header does.
 */
GLTANG_API uint64_t gltang_type_table_hash(const GLTANG_Type * type);

/**
 * @brief Whether two types are the same type: the same registry id, registry
 *   generation, name and version. Two NULLs are the same; NULL and a type are
 *   not.
 */
GLTANG_API bool gltang_type_same(const GLTANG_Type * a, const GLTANG_Type * b);

/** @brief A program running on a context (execution.h). Opaque. */
typedef struct GLTANG_Execution GLTANG_Execution;

/**
 * @brief Attaches a registry to an execution: the program's
 *   values may then be instances of its types.
 *
 * The registry is sealed (it refuses ::gltang_type_registry_add from now on)
 * and retained until the execution is destroyed. An execution may attach
 * several; attaching one twice is a no-op. A registry that holds a type that
 * is not thread-safe is bound to the context of the first execution it is
 * attached to, and attaching it to an execution of another context is
 * refused. Two registries that hold the same name and version cannot both be
 * attached to one execution, whatever their table hashes: the execution's
 * heap knows a type by its name and version (runtime-heap's
 * `grheap_host_type_register`), and so does a snapshot. Attaching registers
 * the registry's types with the heap, which keeps them while it lives.
 *
 * @param execution The execution.
 * @param registry The registry.
 * @return ::GLTANG_OK; ::GLTANG_ERR_INVALID for a NULL argument, an execution
 *   that has started, a call from inside a host function, a registry bound to another context, a name and
 *   version a registry already attached holds, or a built-in kind's
 *   attribute an attached registry already holds; ::GLTANG_ERR_OOM.
 */
GLTANG_API GLTANG_Result gltang_execution_attach_types(
    GLTANG_Execution * execution, GLTANG_TypeRegistry * registry);

/**
 * @brief The type of a name and version among the registries attached to the
 *   execution that is running this call, or NULL.
 *
 * A callback that makes an instance of a type it did not register itself (a
 * module that supplies types by name, for example) finds the type here rather
 * than through state of its own. Attaching refuses two types of one name and
 * version, so the answer does not depend on the order registries were
 * attached in. The answer stays valid while the execution lives, since an
 * attached registry is retained until then.
 *
 * @no_gc
 * @param call The call object.
 * @param name The type's name, NUL-terminated.
 * @param version The type's version.
 * @return The type; NULL for a NULL argument or a name and version no attached
 *   registry holds.
 */
GLTANG_API const GLTANG_Type * gltang_call_find_type(
    const GLTANG_NativeCall * call, const char * name, uint32_t version);

/**
 * @brief The type that made the last ::gltang_snapshot_take of this
 *   execution refuse, or NULL.
 *
 * A take is refused with ::GLTANG_ERR_UNSUPPORTED by an instance whose type has
 * raw bytes and no `encode`, or whose `encode` answered anything but
 * `GRCORE_OK`, and this
 * names the type of the first such instance the take met. A later take or
 * restore that is not refused for a type clears it. A restore cannot name a
 * type of the destination it did not find: ::gltang_snapshot_refused_type_name
 * names it for both.
 */
GLTANG_API const GLTANG_Type * gltang_snapshot_refused_type(
    const GLTANG_Execution * execution);

/**
 * @brief The name and version of the type that made the last
 *   ::gltang_snapshot_take or ::gltang_snapshot_restore of this execution
 *   refuse, or NULL.
 *
 * A restore is refused with ::GLTANG_ERR_INVALID by an instance of a type that
 * no attached registry of the destination has by that name and version, that
 * one has with another table hash, or whose `decode` answered anything but
 * `GRCORE_OK`. The text is the engine's, valid until the next take
 * or restore of the execution, or its destruction.
 *
 * @param execution The execution.
 * @param out_version Receives the version when a name is answered; may be NULL.
 * @return The name, or NULL when the last take or restore was not refused for a
 *   type.
 */
GLTANG_API const char * gltang_snapshot_refused_type_name(
    const GLTANG_Execution * execution, uint32_t * out_version);

#ifdef __cplusplus
}
#endif

#endif // GHOTI_IO_GLTANG_TYPE_H
