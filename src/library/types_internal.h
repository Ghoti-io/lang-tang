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
 * The inside of a type registry (type.h): what a type and a registry hold.
 *
 * A registry is built on one thread and sealed when it is first attached;
 * after that nothing in it is written except its reference count and, once,
 * the context a registry of thread-unsafe types is bound to. So the engine
 * reads a type through an instance's pointer with no lock.
 */

#ifndef GHOTI_IO_GLTANG_LIBRARY_TYPES_INTERNAL_H
#define GHOTI_IO_GLTANG_LIBRARY_TYPES_INTERNAL_H

#include <ghoti.io/lang-tang/macros.h>

#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <ghoti.io/lang-tang/type.h>
#include <ghoti.io/runtime-core/b/hosttype.h>
#include <ghoti.io/runtime-heap/type.h>

/** @brief The longest name of a type's heap type: the prefix, the table hash in hex, the version and the name. */
#define GLTANG_TYPE_HEAP_NAME_MAX (sizeof "lang-tang host " - 1u + 16u + 1u + 10u + 1u + GLTANG_TYPE_NAME_MAX)

/**
 * @brief A type: the registry's copy of a descriptor, and its identity.
 *
 * `heap_header` comes first, so an instance's type pointer (runtime-heap's
 * `GRHEAP_HostInstance::type`, which is `&heap_header`) is the type's address:
 * gltang_type_of_header. It is the header the heap is given (registered with
 * it, and the one every instance points to): the host's header as checked,
 * with the copied name and weak slots, and with the engine's own finalizer,
 * `encode` and `decode` in place of the host's, which call the host's (custom.c)
 * and do what the engine must around them (the registry reference a finalizer
 * lets go, the type a refusal names). `header` is the host's header as checked,
 * the one its hooks are given.
 */
struct GLTANG_Type {
  GRCORE_HostType heap_header;           ///< First: what instances and the heap hold.
  GRCORE_HostType header;                ///< The host's header as runtime-core reads it; `name` and `weak_slots` point at the copies below.
  GLTANG_TypeTable table;                ///< The host's table as this engine reads it; `continuations` points at the copy below.
  GRHEAP_Type heap_type;                 ///< The heap type of its instances (runtime-heap's GRHEAP_HOST_INSTANCE_TYPE), named `heap_name`.
  const GLTANG_TypeRegistry * registry;  ///< Not retained: the registry owns the type.
  uint64_t registry_id;                  ///< The registry's, copied so that identity needs no second load.
  uint64_t generation;                   ///< The registry's generation, likewise.
  char name[GLTANG_TYPE_NAME_MAX + 1u];
  size_t name_length;
  char heap_name[GLTANG_TYPE_HEAP_NAME_MAX + 1u];  ///< "lang-tang host <hash> <version> <name>": what an image records the heap type as, so that a restore resolves the type by name, version and table hash.
  uint64_t table_hash;
  uint32_t operations;                   ///< Bit GLTANG_TYPE_OP_* for each operation implemented.
  uint32_t resumable;                    ///< Bit GLTANG_TYPE_OP_* for each operation that may call guest code (table `resumable_ops`, checked).
  GLTANG_Continuation * continuations;   ///< The copy of the table's continuations (one block: entries, then names); NULL when it declares none. Owned.
  size_t continuation_count;
  uint32_t * weak_slots;                 ///< The copy of the header's weak slot indices; NULL when it declares none. Owned.
  uint32_t * place;                      ///< Where slot i is among the instance's words (runtime-core's grcore_host_type_slot_place); NULL when there is no weak slot, and slot i is word i. Owned.
  uint8_t * weak;                        ///< One bit per slot, set for a weak slot; NULL when it declares none. Owned.
  uint32_t weak_count;
  bool value_type;                       ///< The header's flag GRCORE_HOST_TYPE_VALUE: an instance is copied where a container is.
  bool finalizable;                      ///< It has a finalizer: an instance holds a reference to the registry.
};

/** @brief The type whose `heap_header` an instance points to; NULL for NULL (a finalized instance, or one a restore has not typed yet). */
static inline const GLTANG_Type * gltang_type_of_header(const GRCORE_HostType * header) {
  if (header == NULL) {
    return NULL;
  }
  return (const GLTANG_Type *)((uintptr_t)header - offsetof(GLTANG_Type, heap_header));
}

/** @brief An attribute a registry adds to a built-in kind (type.h): get only. */
typedef struct GLTANG_HostAttribute {
  GLTANG_ValueKind kind;
  size_t name_length;
  char name[GLTANG_TYPE_NAME_MAX + 1u];
  GLTANG_HostAttributeFn fn;
  void * user;
} GLTANG_HostAttribute;

struct GLTANG_TypeRegistry {
  atomic_size_t references;
  atomic_bool sealed;
  uint64_t id;                           ///< Unique in the process, never reused, never 0; kept by the next generation.
  uint64_t generation;                   ///< 1, and one more for each next generation.
  bool bindable;                         ///< Holds a type that is not thread_safe: bound to one context.
  atomic_uint_fast64_t bound;            ///< The serial of the context it is bound to, or 0.
  GLTANG_Type ** types;                  ///< Each its own block, so a type's address never changes.
  size_t count;
  size_t capacity;
  GLTANG_HostAttribute * attributes;     ///< Written while the registry is unsealed; read with no lock after.
  size_t attribute_count;
  size_t attribute_capacity;
};

/** @brief The attribute of `kind` and `name` the registry holds, or NULL. */
const GLTANG_HostAttribute * gltang_type_registry_find_attribute(
    const GLTANG_TypeRegistry * registry, GLTANG_ValueKind kind, const char * name, size_t length);

/** @brief Seals a registry and takes a reference (an execution attaches it). */
GLTANG_TypeRegistry * gltang_type_registry_attach(GLTANG_TypeRegistry * registry);

/**
 * @brief Binds a registry of thread-unsafe types to the context whose serial
 *   is `context_serial`, or checks it is bound to it already.
 *
 * A context is named by a serial the engine gives it (never 0, never reused in
 * the process), not by its address, which a later context can be given.
 *
 * @return Whether the registry may be attached to an execution of that
 *   context: true for a registry whose types are all thread-safe, or one bound
 *   to it now or before.
 */
bool gltang_type_registry_bind(GLTANG_TypeRegistry * registry, uint64_t context_serial);

/** @brief Whether an implemented operation of a type may ask for a guest call (type.h). */
static inline bool gltang_type_resumable(const GLTANG_Type * type, GLTANG_TypeOp op) {
  return (type->resumable >> (unsigned)op) & 1u;
}

/** @brief Whether a type implements an operation. */
static inline bool gltang_type_has(const GLTANG_Type * type, GLTANG_TypeOp op) {
  return (type->operations >> (unsigned)op) & 1u;
}

/** @brief Whether slot `index` (below the slot count) of a type's instances is weak. */
static inline bool gltang_type_weak_slot(const GLTANG_Type * type, size_t index) {
  return type->weak && ((type->weak[index >> 3] >> (index & 7u)) & 1u);
}

/** @brief Where slot `index` (below the slot count) is among an instance's words. */
static inline uint32_t gltang_type_slot_place(const GLTANG_Type * type, size_t index) {
  return type->place ? type->place[index] : (uint32_t)index;
}

/** @brief The heap type of a type's instances, by the name an image records (types.c, custom.c). */
static inline const GRHEAP_Type * gltang_type_heap_type(const GLTANG_Type * type) {
  return &type->heap_type;
}

/** @brief The weak spec of every instance heap type with weak slots (custom.c): a range, encoded, with the engine's cleared hook. */
extern const GRHEAP_WeakSpec gltang_custom_weak_spec;

/** @brief Fills a new type's `heap_header`, `heap_type` and `heap_name` (custom.c): called once its header, table and hash are in place. */
void gltang_vm_type_init_heap(GLTANG_Type * type);

/** @brief The engine's hooks around the host's (custom.c): what `heap_header` holds in place of the host's. */
void gltang_type_finalize_trampoline(const GRCORE_HostType * type, void * bytes, size_t byte_count);
GRCORE_Result gltang_type_encode_trampoline(const GRCORE_HostType * type, const void * bytes, uint8_t * out, size_t capacity, size_t * out_length);
GRCORE_Result gltang_type_decode_trampoline(const GRCORE_HostType * type, const uint8_t * in, size_t length, void * bytes);

#endif /* GHOTI_IO_GLTANG_LIBRARY_TYPES_INTERNAL_H */
