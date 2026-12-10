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
 * The type registry a host builds (type.h): create, add descriptors, seal,
 * bind, share.
 *
 * A registry is context-free and lives in the process allocator, as a library
 * does: it outlives every execution that attaches it, and is freed by its last
 * reference from any thread.
 */

#include <ghoti.io/lang-tang/macros.h>

#include <string.h>
#include <ghoti.io/cutil/memory.h>
#include "continuations.h"
#include "types_internal.h"

/** The id of the next registry: process-wide, counted up, never reused. */
static atomic_uint_fast64_t next_registry_id = 1;

/** Registries freed so far in the process: read by the tests only (test_hooks.h), to see when a registry went. */
static atomic_uint_fast64_t registries_freed = 0;

/* For the tests only; declared in vm/test_hooks.h. */
uint64_t gltang_vm_test_registries_freed(void) {
  return (uint64_t)atomic_load_explicit(&registries_freed, memory_order_acquire);
}

GLTANG_Result gltang_type_registry_create(GLTANG_TypeRegistry ** out_registry) {
  if (!out_registry) {
    return GLTANG_ERR_INVALID;
  }
  GLTANG_TypeRegistry * registry = gcu_calloc(1, sizeof(GLTANG_TypeRegistry));
  if (!registry) {
    return GLTANG_ERR_OOM;
  }
  atomic_init(&registry->references, 1);
  atomic_init(&registry->sealed, false);
  atomic_init(&registry->bound, 0);
  registry->id = (uint64_t)atomic_fetch_add_explicit(&next_registry_id, 1, memory_order_relaxed);
  registry->generation = 1;
  *out_registry = registry;
  return GLTANG_OK;
}

GLTANG_Result gltang_type_registry_next_generation(const GLTANG_TypeRegistry * registry, GLTANG_TypeRegistry ** out_registry) {
  if (!registry || !out_registry || registry->generation == UINT64_MAX) {
    return GLTANG_ERR_INVALID;
  }
  GLTANG_TypeRegistry * next = gcu_calloc(1, sizeof(GLTANG_TypeRegistry));
  if (!next) {
    return GLTANG_ERR_OOM;
  }
  atomic_init(&next->references, 1);
  atomic_init(&next->sealed, false);
  atomic_init(&next->bound, 0);
  // The same id: what identifies the registry across its replacements. The generation tells them apart.
  next->id = registry->id;
  next->generation = registry->generation + 1u;
  *out_registry = next;
  return GLTANG_OK;
}

GLTANG_TypeRegistry * gltang_type_registry_retain(GLTANG_TypeRegistry * registry) {
  if (registry) {
    atomic_fetch_add_explicit(&registry->references, 1, memory_order_relaxed);
  }
  return registry;
}

void gltang_type_registry_release(GLTANG_TypeRegistry * registry) {
  if (!registry) {
    return;
  }
  // acq_rel, as for a library: every other thread's reads of the registry
  // happen before the free. The last reference can be an instance's, let go by
  // the heap's destroy hook after its finalizer (custom.c), so this is plain C
  // and frees with the process allocator the registry was made with, never a
  // context's.
  if (atomic_fetch_sub_explicit(&registry->references, 1, memory_order_acq_rel) == 1) {
    for (size_t i = 0; i < registry->count; ++i) {
      gcu_free(registry->types[i]->continuations);
      gcu_free(registry->types[i]->weak);
      gcu_free(registry->types[i]->weak_slots);
      gcu_free(registry->types[i]->place);
      gcu_free(registry->types[i]);
    }
    gcu_free(registry->types);
    gcu_free(registry->attributes);
    gcu_free(registry);
    atomic_fetch_add_explicit(&registries_freed, 1, memory_order_release);
  }
}

bool gltang_type_registry_sealed(const GLTANG_TypeRegistry * registry) {
  return registry && atomic_load_explicit(&((GLTANG_TypeRegistry *)(uintptr_t)registry)->sealed, memory_order_acquire);
}

uint64_t gltang_type_registry_id(const GLTANG_TypeRegistry * registry) {
  return registry ? registry->id : 0;
}

uint64_t gltang_type_registry_generation(const GLTANG_TypeRegistry * registry) {
  return registry ? registry->generation : 0;
}

size_t gltang_type_registry_count(const GLTANG_TypeRegistry * registry) {
  return registry ? registry->count : 0;
}

/** A name a type may have: 1 to 64 of `[A-Za-z0-9_]`, not starting with a digit. */
static bool valid_name(const char * name, size_t * out_length) {
  if (!name) {
    return false;
  }
  size_t n = 0;
  for (; name[n]; ++n) {
    char c = name[n];
    bool letter = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_';
    bool digit = c >= '0' && c <= '9';
    if (!letter && !(digit && n > 0)) {
      return false;
    }
    if (n >= GLTANG_TYPE_NAME_MAX) {
      return false;
    }
  }
  *out_length = n;
  return n > 0;
}

const GLTANG_Type * gltang_type_registry_find(const GLTANG_TypeRegistry * registry, const char * name, uint32_t version) {
  if (!registry || !name) {
    return NULL;
  }
  for (size_t i = 0; i < registry->count; ++i) {
    const GLTANG_Type * t = registry->types[i];
    if (t->header.version == version && !strcmp(t->name, name)) {
      return t;
    }
  }
  return NULL;
}

/** FNV-1a, 64 bits, over `length` bytes, continuing from `hash`. */
static uint64_t fnv(uint64_t hash, const void * bytes, size_t length) {
  const unsigned char * p = bytes;
  for (size_t i = 0; i < length; ++i) {
    hash ^= p[i];
    hash *= UINT64_C(0x100000001b3);
  }
  return hash;
}

/** Folds a number in byte by byte, low byte first, so the hash is the same on every host. */
static uint64_t fnv_u64(uint64_t hash, uint64_t value) {
  unsigned char bytes[8];
  for (size_t i = 0; i < 8; ++i) {
    bytes[i] = (unsigned char)(value >> (8u * i));
  }
  return fnv(hash, bytes, sizeof bytes);
}

/**
 * The table hash: what the type declares, never an address (AD-29). runtime-core's hash of the header and the
 * operations implemented, each by its GLTANG_TypeOp, covers the declared metadata every engine shares (name, version,
 * counts, thread safety, copy semantics, weak slots); this engine's own declarations are folded in after it, each run
 * only when declared, so a type that declares none of them hashes as runtime-core's hash does.
 */
static bool table_hash(const GLTANG_Type * t, uint64_t * out) {
  uint32_t ids[GLTANG_TYPE_OP_COUNT];
  size_t count = 0;
  for (uint32_t op = 0; op < (uint32_t)GLTANG_TYPE_OP_COUNT; ++op) {
    if ((t->operations >> op) & 1u) {
      ids[count++] = op;
    }
  }
  uint64_t h = 0;
  if (grcore_host_type_hash(&t->header, ids, count, &h) != GRCORE_OK) {
    return false;
  }
  if (t->resumable || t->continuation_count) {
    // Guest calls, only when declared.
    h = fnv_u64(h, UINT64_C(0x67756573));  // "gues"
    h = fnv_u64(h, t->resumable);
    h = gltang_continuations_hash(h, t->continuations, t->continuation_count);
  }
  if (t->finalizable || t->header.encode || t->table.inspect) {
    // What runtime-core's hash leaves out because it is a function, here as whether there is one: a finalizer, the
    // snapshot hooks, a debugger view.
    h = fnv_u64(h, UINT64_C(0x686f6f6b));  // "hook"
    h = fnv_u64(h, t->finalizable ? 1u : 0u);
    h = fnv_u64(h, t->header.encode ? 1u : 0u);
    h = fnv_u64(h, t->table.inspect ? 1u : 0u);
  }
  *out = h;
  return true;
}

static uint32_t operations_of(const GLTANG_TypeTable * d) {
  uint32_t bits = 0;
#define HAS(member, op) bits |= d->member ? 1u << (unsigned)(op) : 0u
  HAS(add, GLTANG_TYPE_OP_ADD);
  HAS(subtract, GLTANG_TYPE_OP_SUBTRACT);
  HAS(multiply, GLTANG_TYPE_OP_MULTIPLY);
  HAS(divide, GLTANG_TYPE_OP_DIVIDE);
  HAS(modulo, GLTANG_TYPE_OP_MODULO);
  HAS(negate, GLTANG_TYPE_OP_NEGATE);
  HAS(less, GLTANG_TYPE_OP_LESS);
  HAS(less_equal, GLTANG_TYPE_OP_LESS_EQUAL);
  HAS(greater, GLTANG_TYPE_OP_GREATER);
  HAS(greater_equal, GLTANG_TYPE_OP_GREATER_EQUAL);
  HAS(equal, GLTANG_TYPE_OP_EQUAL);
  HAS(not_equal, GLTANG_TYPE_OP_NOT_EQUAL);
  HAS(attribute_get, GLTANG_TYPE_OP_ATTRIBUTE_GET);
  HAS(attribute_set, GLTANG_TYPE_OP_ATTRIBUTE_SET);
  HAS(index_get, GLTANG_TYPE_OP_INDEX_GET);
  HAS(index_set, GLTANG_TYPE_OP_INDEX_SET);
  HAS(slice, GLTANG_TYPE_OP_SLICE);
  HAS(iterator_begin, GLTANG_TYPE_OP_ITERATOR_BEGIN);
  HAS(iterator_next, GLTANG_TYPE_OP_ITERATOR_NEXT);
  HAS(call, GLTANG_TYPE_OP_CALL);
  HAS(cast, GLTANG_TYPE_OP_CAST);
  HAS(truthy, GLTANG_TYPE_OP_TRUTHY);
  HAS(print, GLTANG_TYPE_OP_PRINT);
  HAS(to_string, GLTANG_TYPE_OP_TO_STRING);
  HAS(copy, GLTANG_TYPE_OP_COPY);
#undef HAS
  return bits;
}

GLTANG_Result gltang_type_registry_add(GLTANG_TypeRegistry * registry, const GLTANG_TypeDescriptor * descriptor, const GLTANG_Type ** out_type) {
  if (!registry || !descriptor || gltang_type_registry_sealed(registry)) {
    return GLTANG_ERR_INVALID;
  }
  // The header as runtime-core reads it: its size, name, counts, flags, hooks and weak slots checked, and every member
  // the host's `size` does not cover empty.
  GRCORE_HostType header;
  if (grcore_host_type_check(&descriptor->header, &header) != GRCORE_OK) {
    return GLTANG_ERR_INVALID;
  }
  // The table, `size` bytes past the header as the host compiled it, never at this header's offset: the members this
  // engine knows, as far as the table's own `size` covers them; the rest stay empty. A larger `size` (a later table)
  // is read only as far as this one goes.
  const GLTANG_TypeTable * host_table = grcore_host_type_table(&descriptor->header);
  if (host_table->size < GLTANG_TYPE_TABLE_MIN_SIZE) {
    return GLTANG_ERR_INVALID;
  }
  GLTANG_TypeTable table;
  memset(&table, 0, sizeof table);
  memcpy(&table, host_table, host_table->size < sizeof table ? host_table->size : sizeof table);
  table.size = sizeof table;
  size_t name_length = 0;
  if (!valid_name(header.name, &name_length)) {
    return GLTANG_ERR_INVALID;   // checked by runtime-core too; this gives the length
  }
  if (gltang_type_registry_find(registry, header.name, header.version)) {
    return GLTANG_ERR_INVALID;
  }
  const uint32_t operations = operations_of(&table);
  // Guest calls: the mask names implemented operations other than `truthy`, and a table to ask them with.
  if (table.resumable_ops >> (unsigned)GLTANG_TYPE_OP_COUNT) {
    return GLTANG_ERR_INVALID;
  }
  if ((table.resumable_ops & ~operations) || (table.resumable_ops & (1u << (unsigned)GLTANG_TYPE_OP_TRUTHY)) || (table.resumable_ops & (1u << (unsigned)GLTANG_TYPE_OP_COPY))) {
    return GLTANG_ERR_INVALID;
  }
  // The collector's members. A `copy` is a value type's only; a value type with a finalizer must have one, since the
  // default copy would duplicate what the bytes name and the finalizer would release it twice. A finalizer releases
  // what an instance's raw bytes name, so a type with one has raw bytes: it is also what lets a restored instance
  // take the registry reference the finalizer lets go (its `decode` runs once per instance, custom.c), which a type
  // with no bytes has no hook to do.
  const bool value_type = (header.flags & GRCORE_HOST_TYPE_VALUE) != 0;
  if ((table.copy && !value_type) || (value_type && header.finalizer && !table.copy)) {
    return GLTANG_ERR_INVALID;
  }
  if (header.finalizer && !header.byte_count) {
    return GLTANG_ERR_INVALID;
  }
  const size_t weak_count = header.weak_slots ? header.weak_slot_count : 0u;
  const bool has_table = table.continuations != NULL || table.continuation_count != 0;
  if ((table.resumable_ops || has_table) && !gltang_continuations_valid(table.continuations, table.continuation_count)) {
    return GLTANG_ERR_INVALID;
  }
  if (registry->count == registry->capacity) {
    size_t grown = registry->capacity ? registry->capacity * 2u : 8u;
    GLTANG_Type ** bigger = gcu_realloc(registry->types, grown * sizeof(*bigger));
    if (!bigger) {
      return GLTANG_ERR_OOM;
    }
    registry->types = bigger;
    registry->capacity = grown;
  }
  GLTANG_Type * type = gcu_calloc(1, sizeof(GLTANG_Type));
  if (!type) {
    return GLTANG_ERR_OOM;
  }
  // The weak slots: the list copied (runtime-core checked it is strictly increasing and below the slot count), one
  // bit per slot for the slot calls and the copy, and where each slot is among an instance's words: the strong slots
  // first, then the weak ones as one run, which is the instance's weak range (runtime-core's
  // grcore_host_type_slot_place, computed once here).
  if (weak_count) {
    type->weak_slots = gcu_malloc(weak_count * sizeof(uint32_t));
    type->weak = gcu_calloc(((size_t)header.slot_count + 7u) / 8u, 1);
    type->place = gcu_malloc((size_t)header.slot_count * sizeof(uint32_t));
    if (!type->weak_slots || !type->weak || !type->place) {
      gcu_free(type->weak_slots);
      gcu_free(type->weak);
      gcu_free(type->place);
      gcu_free(type);
      return GLTANG_ERR_OOM;
    }
    memcpy(type->weak_slots, header.weak_slots, weak_count * sizeof(uint32_t));
    for (size_t i = 0; i < weak_count; ++i) {
      uint32_t index = header.weak_slots[i];
      type->weak[index >> 3] = (uint8_t)(type->weak[index >> 3] | (1u << (index & 7u)));
    }
    for (uint32_t i = 0; i < header.slot_count; ++i) {
      (void)grcore_host_type_slot_place(&header, i, &type->place[i]);
    }
  }
  type->registry = registry;
  type->registry_id = registry->id;
  type->generation = registry->generation;
  memcpy(type->name, header.name, name_length);
  type->name[name_length] = '\0';
  type->name_length = name_length;
  type->header = header;
  type->header.name = type->name;
  type->header.weak_slots = type->weak_slots;
  type->header.weak_slot_count = weak_count;
  type->table = table;
  type->operations = operations;
  type->resumable = table.resumable_ops;
  type->weak_count = (uint32_t)weak_count;
  type->value_type = value_type;
  type->finalizable = header.finalizer != NULL;
  if (has_table) {
    void * block = gcu_calloc(1, gltang_continuations_bytes(table.continuations, table.continuation_count));
    if (!block) {
      gcu_free(type->weak_slots);
      gcu_free(type->weak);
      gcu_free(type->place);
      gcu_free(type);
      return GLTANG_ERR_OOM;
    }
    gltang_continuations_copy(block, table.continuations, table.continuation_count);
    type->continuations = block;
    type->continuation_count = table.continuation_count;
    type->table.continuations = type->continuations;
  }
  if (!table_hash(type, &type->table_hash)) {
    gcu_free(type->continuations);
    gcu_free(type->weak_slots);
    gcu_free(type->weak);
    gcu_free(type->place);
    gcu_free(type);
    return GLTANG_ERR_INVALID;
  }
  gltang_vm_type_init_heap(type);
  registry->types[registry->count++] = type;
  registry->bindable = registry->bindable || !(header.flags & GRCORE_HOST_TYPE_THREAD_SAFE);
  if (out_type) {
    *out_type = type;
  }
  return GLTANG_OK;
}

const GLTANG_HostAttribute * gltang_type_registry_find_attribute(const GLTANG_TypeRegistry * registry, GLTANG_ValueKind kind, const char * name, size_t length) {
  for (size_t i = 0; i < registry->attribute_count; ++i) {
    const GLTANG_HostAttribute * a = &registry->attributes[i];
    if (a->kind == kind && a->name_length == length && !memcmp(a->name, name, length)) {
      return a;
    }
  }
  return NULL;
}

GLTANG_Result gltang_type_registry_add_attribute(GLTANG_TypeRegistry * registry, GLTANG_ValueKind kind, const char * name, GLTANG_HostAttributeFn fn, void * user) {
  if (!registry || !fn || gltang_type_registry_sealed(registry)) {
    return GLTANG_ERR_INVALID;
  }
  // Maps and libraries are refused: a map's names are its keys and a library's
  // are its members, so a host attribute would shadow the program's own data.
  // A custom value's type has its own attribute_get.
  switch (kind) {
    case GLTANG_KIND_INTEGER:
    case GLTANG_KIND_FLOAT:
    case GLTANG_KIND_BOOL:
    case GLTANG_KIND_STRING:
    case GLTANG_KIND_ARRAY:
    case GLTANG_KIND_FUNCTION:
    case GLTANG_KIND_RNG:
      break;
    default:
      return GLTANG_ERR_INVALID;
  }
  size_t length = 0;
  if (!valid_name(name, &length)) {
    return GLTANG_ERR_INVALID;
  }
  if (gltang_type_registry_find_attribute(registry, kind, name, length)) {
    return GLTANG_ERR_INVALID;
  }
  if (registry->attribute_count == registry->attribute_capacity) {
    size_t grown = registry->attribute_capacity ? registry->attribute_capacity * 2u : 4u;
    GLTANG_HostAttribute * bigger = gcu_realloc(registry->attributes, grown * sizeof(*bigger));
    if (!bigger) {
      return GLTANG_ERR_OOM;
    }
    registry->attributes = bigger;
    registry->attribute_capacity = grown;
  }
  GLTANG_HostAttribute * a = &registry->attributes[registry->attribute_count++];
  memset(a, 0, sizeof *a);
  a->kind = kind;
  a->name_length = length;
  memcpy(a->name, name, length);
  a->fn = fn;
  a->user = user;
  return GLTANG_OK;
}

GLTANG_TypeRegistry * gltang_type_registry_attach(GLTANG_TypeRegistry * registry) {
  if (!registry) {
    return NULL;
  }
  atomic_store_explicit(&registry->sealed, true, memory_order_release);
  return gltang_type_registry_retain(registry);
}

bool gltang_type_registry_bind(GLTANG_TypeRegistry * registry, uint64_t context_serial) {
  if (!registry->bindable) {
    return true;
  }
  uint_fast64_t expected = 0;
  if (atomic_compare_exchange_strong_explicit(&registry->bound, &expected, context_serial, memory_order_acq_rel, memory_order_acquire)) {
    return true;
  }
  return expected == context_serial;
}

const char * gltang_type_name(const GLTANG_Type * type) {
  return type ? type->name : NULL;
}

uint32_t gltang_type_version(const GLTANG_Type * type) {
  return type ? type->header.version : 0;
}

const GLTANG_TypeRegistry * gltang_type_registry(const GLTANG_Type * type) {
  return type ? type->registry : NULL;
}

void * gltang_type_user(const GLTANG_Type * type) {
  return type ? type->header.user : NULL;
}

uint32_t gltang_type_slot_count(const GLTANG_Type * type) {
  return type ? type->header.slot_count : 0;
}

uint32_t gltang_type_byte_count(const GLTANG_Type * type) {
  return type ? type->header.byte_count : 0;
}

uint64_t gltang_type_table_hash(const GLTANG_Type * type) {
  return type ? type->table_hash : 0;
}

bool gltang_type_same(const GLTANG_Type * a, const GLTANG_Type * b) {
  if (!a || !b) {
    return a == b;
  }
  // The whole tuple, never the address: two registries holding one name and
  // version hold two types, and so do two generations of one registry (AD-29).
  return a->registry_id == b->registry_id && a->generation == b->generation && a->header.version == b->header.version &&
         a->name_length == b->name_length && !memcmp(a->name, b->name, a->name_length);
}
