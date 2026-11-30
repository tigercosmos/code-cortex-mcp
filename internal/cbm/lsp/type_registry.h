#ifndef CBM_LSP_TYPE_REGISTRY_H
#define CBM_LSP_TYPE_REGISTRY_H

#include "type_rep.h"
#include "../arena.h"
#include "lsp_neg_memo.h"
#include <stdbool.h>

// Decorator-derived flags (Python). Added at struct tail so existing
// callers that memset to zero before populating other fields keep working.

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    CBM_FUNC_FLAG_NONE = 0,
    CBM_FUNC_FLAG_PROPERTY = 1 << 0,       // @property -> obj.attr returns getter return
    CBM_FUNC_FLAG_CLASSMETHOD = 1 << 1,    // @classmethod -> first arg is cls (the class)
    CBM_FUNC_FLAG_STATICMETHOD = 1 << 2,   // @staticmethod -> no implicit self/cls
    CBM_FUNC_FLAG_ABSTRACTMETHOD = 1 << 3, // @abstractmethod -> still callable for resolution
    CBM_FUNC_FLAG_OVERLOAD = 1 << 4,       // @overload entry — non-implementation stub
    CBM_FUNC_FLAG_ASYNC = 1 << 5,          // async def — return is Coroutine[..., T]
    CBM_FUNC_FLAG_GENERATOR = 1 << 6,      // contains yield — return is Generator[T, ...]
    CBM_FUNC_FLAG_FINAL = 1 << 7,          // @final — overrides not allowed
    /* Go only: a package-level value (`var`/`const`), registered so `pkg.V`
     * and a bare `V` of another file have its declared type: the signature's
     * single result. Never a call target. Upstream's bit (dc81846a); bits 8-10
     * are upstream flags this fork does not carry. */
    CBM_FUNC_FLAG_VALUE = 1 << 11,
} CBMFuncFlags;

// Registered function/method with full type signature.
typedef struct {
    const char *qualified_name;    // e.g., "proj.pkg.TypeName.MethodName"
    const char *receiver_type;     // e.g., "proj.pkg.TypeName" (NULL for functions)
    const char *short_name;        // e.g., "MethodName"
    const CBMType *signature;      // FUNC type with param/return types
    const char **type_param_names; // NULL-terminated, e.g., ["T", "R", NULL] for generics
    int min_params;                // Minimum required params (excluding defaulted). -1 = unknown.
    int flags;                     // CBM_FUNC_FLAG_* bitfield (Python decorator info; 0 elsewhere)
    const char **decorator_qns;    // NULL-terminated decorator QNs (Python only); used for
                                   // user-decorator return-type substitution.
    // Optional overload-family name for lookup; qualified_name remains the
    // distinct graph identity returned after overload selection.
    const char *lookup_qn;
} CBMRegisteredFunc;

// Registered type with fields and method names.
typedef struct {
    const char *qualified_name;    // e.g., "proj.pkg.TypeName"
    const char *short_name;        // e.g., "TypeName"
    const char **field_names;      // NULL-terminated
    const CBMType **field_types;   // NULL-terminated (parallel to field_names)
    const char **method_names;     // NULL-terminated (short names)
    const char **method_qns;       // NULL-terminated (qualified names, parallel)
    const char **embedded_types;   // NULL-terminated (embedded/anonymous field type QNs)
    const char *alias_of;          // QN of aliased type (type Foo = Bar), NULL if not alias
    const char **type_param_names; // NULL-terminated, e.g., ["T", "K", NULL] for template classes
    bool is_interface;
    bool is_object; // Kotlin `object`/`companion object` singleton (member calls are static)

    // --- TS-specific fields (NULL/empty for non-TS types — backward compatible) ---
    // TS interfaces / object types may be callable: `interface F { (x:number): string }`.
    const CBMType *call_signature; // FUNC type or NULL
    // TS objects can have an index signature: `{ [key:string]: V }` or `{ [i:number]: V }`.
    const CBMType *index_key_type;   // BUILTIN("string"|"number") or NULL
    const CBMType *index_value_type; // V or NULL
    // Generic constraints, parallel to type_param_names. NULL or shorter array means "any".
    const CBMType **type_param_constraints; // NULL-terminated, parallel to type_param_names
} CBMRegisteredType;

// Hash-table bucket entry. Chains collisions via next-index list for overload sets.
typedef struct {
    uint64_t hash;     // FNV-1a of key
    int payload_index; // index into reg->funcs[] or reg->types[]
    int next_index;    // -1 = end of chain; else index of next bucket entry in same chain
    int slot;          // bucket slot this entry sits in (for resize)
} CBMRegistryHashEntry;

/* A borrowed immutable QN and stable array index, never a movable pointer. */
typedef struct {
    const char *qualified_name;
    int func_index;
} CBMRegistryQNEntry;

/* Type identities use their own representation; func_index remains unchanged. */
typedef struct {
    const char *qualified_name;
    int type_index;
} CBMRegistryTypeQNEntry;

// The rows of funcs[] or types[] past their QN index, by name (see tail_arena).
typedef struct {
    CBMIdxMemo first; // a key's first row among [start, synced)
    int start;
    int synced;
} CBMRegistryTail;

// Cross-file type/function registry.
typedef struct CBMTypeRegistry {
    CBMRegisteredFunc *funcs;
    int func_count;
    int func_cap;

    CBMRegisteredType *types;
    int type_count;
    int type_cap;

    CBMArena *arena; // owns all string data

    /* Optional fallback registry (Tier 2 two-level lookup). When a
     * lookup misses in this registry, it chains to `fallback`. Used by
     * TS/PHP cross-LSP: a small per-file registry (the file's own
     * AST-refined types) chains to a shared, immutable base registry
     * (stdlib + all project defs) built once. NULL = no chaining. */
    const struct CBMTypeRegistry *fallback;

    // Hash indexes (built lazily by cbm_registry_finalize, NULL until then).
    // Lookups fall back to linear scan when these are NULL.
    int *func_qn_buckets; // bucket → first entry index in func_qn_entries; -1 = empty
    CBMRegistryHashEntry *func_qn_entries; // graph-identity and optional family-name entries
    int func_qn_bucket_count;
    int func_qn_entry_count; // Number of indexed function payloads, excluding extra alias entries.

    int *type_qn_buckets;
    CBMRegistryHashEntry *type_qn_entries;
    int type_qn_bucket_count;
    int type_qn_entry_count;

    // Set by a caller whose lookups run while the registry fills (upstream
    // 835c806d): the rows past the QN indexes are then found by name instead
    // of by a scan, with the same answers. The arena must outlive those
    // lookups. NULL keeps the scan. A row the memo could not take stays behind
    // `synced`, where lookups scan for it.
    CBMArena *tail_arena;
    CBMRegistryTail func_tail; // keys: qualified_name and lookup_qn
    CBMRegistryTail type_tail;

    // Methods indexed by (receiver_type, short_name) — chain holds overloads.
    int *method_buckets;
    CBMRegistryHashEntry *method_entries;
    int method_bucket_count;
    int method_entry_count;

    // Auxiliary short-name / embedded-type indexes (built by finalize alongside the
    // QN buckets). Turn the Rust trait- and free-function fallback scans from
    // O(type_count)/O(func_count) into O(chain). Read-only after finalize.
    // Embedded-type index: fnv1a(bare last-'.'-segment of each embedded_type) -> chain
    // of TYPE indices declaring it. payload_index = type index (a type may appear once
    // per embedded entry; consumers dedup adjacent same-type via the iterator).
    int *type_embed_buckets;
    CBMRegistryHashEntry *type_embed_entries;
    int type_embed_bucket_count;
    int type_embed_entry_count;
    // Type short-name index: fnv1a(short_name) -> chain of type indices.
    // payload_index = type index.
    int *type_short_buckets;
    CBMRegistryHashEntry *type_short_entries;
    int type_short_bucket_count;
    int type_short_entry_count;
    // Free-function short-name index: fnv1a(short_name) -> chain of FREE-function
    // (receiver_type==NULL) indices. payload_index = func index.
    int *ffunc_short_buckets;
    CBMRegistryHashEntry *ffunc_short_entries;
    int ffunc_short_bucket_count;
    int ffunc_short_entry_count;

    /* Sealed / read-only. Set true by the cbm_X_build_cross_registry builders
     * (c/cpp, python, c#, ts, go) right after finalize: a Tier-2 cross-registry
     * is built ONCE and shared READ-ONLY across the parallel resolve workers.
     * cbm_registry_add_func/_type no-op on a sealed registry, so a per-file
     * resolver can never mutate the shared, finalized registry. Without this,
     * post-finalize adds accumulate in a tail the hash index does not cover ->
     * every lookup linear-scans it -> O(files*defs) (the Linux-kernel full-index
     * hang) plus a heap data race across workers. */
    bool read_only;
    // Set before finalize by a caller whose lookups used to run unfinalized
    // (#1527): the exact-QN and method indexes then chain entries in
    // registration order, so a duplicated name resolves to its FIRST
    // registration -- the answer the linear scan gave. Without it the
    // hashed chains answer with the LAST registration (the Tier-2 behavior,
    // left unchanged).
    bool index_first_registered;

    /* Additional prefix index (upstream 23e29105 / 24eb2645); exact lookup
     * order is unchanged. Covers non-NULL QNs in funcs[0..func_qn_sorted_upto)
     * (types[0..type_qn_sorted_upto)), ordered by (QN, index). Appended
     * entries remain visible through a tail scan. */
    CBMRegistryQNEntry *func_qn_sorted;
    int func_qn_sorted_count;
    int func_qn_sorted_upto;
    CBMRegistryTypeQNEntry *type_qn_sorted;
    int type_qn_sorted_count;
    int type_qn_sorted_upto;
} CBMTypeRegistry;

// Initialize a registry.
void cbm_registry_init(CBMTypeRegistry *reg, CBMArena *arena);

// Build the hash indexes after all funcs/types have been added. Subsequent lookups
// use O(1) hashed dispatch instead of linear scans. Calling this is OPTIONAL — the
// linear-scan path remains correct. Single-file resolvers (small registries) skip
// finalize and stay linear; project-wide registries (many thousands of entries) call
// it once after pass-1.5 def-collection.
void cbm_registry_finalize(CBMTypeRegistry *reg);

// Like cbm_registry_finalize, but the hash-index allocations (buckets/entries)
// come from idx_arena instead of reg->arena. Per-file cross resolvers MUST use
// this with a scratch arena destroyed after the walk: their reg->arena is the
// pipeline-lifetime result arena, and per-file index allocations accumulated
// there add GBs across a large repo (FastAPI incremental test: +1.1 GB RSS).
void cbm_registry_finalize_into(CBMTypeRegistry *reg, CBMArena *idx_arena);
// Indexes only the types (QN and short name), for a registry that is still
// filling. A scan finds the first registration, so these answer with that one;
// a later finalize replaces them. Upstream 835c806d.
void cbm_registry_index_types_into(CBMTypeRegistry *reg, CBMArena *idx_arena);
// The first type registered under this QN in reg itself, whichever order its
// index answers lookups in; a fallback registry is not consulted.
CBMRegisteredType *cbm_registry_first_own_type(CBMTypeRegistry *reg, const char *qualified_name);
// The same for a function, matched on its qualified_name only.
CBMRegisteredFunc *cbm_registry_first_own_func(CBMTypeRegistry *reg, const char *qualified_name);
// The lowest row of reg itself (no fallback) whose receiver and short name
// match, through its method index when built; reg->func_count when none.
int cbm_registry_first_method_row(const CBMTypeRegistry *reg, const char *receiver_qn,
                                  const char *method_name);

// Rebuild the type short-name index keyed on each qualified name's final
// '.'-segment (finalize keys it on short_name). Call immediately after
// finalization; the C/C++ registries opt in. Allocation failure clears the
// index, so the iterator degrades to its full linear scan.
void cbm_registry_build_type_short_index(CBMTypeRegistry *reg);

// Register a function/method.
void cbm_registry_add_func(CBMTypeRegistry *reg, CBMRegisteredFunc func);

// Register a type.
void cbm_registry_add_type(CBMTypeRegistry *reg, CBMRegisteredType type);

// Look up a method by receiver type QN + method name.
const CBMRegisteredFunc *cbm_registry_lookup_method(const CBMTypeRegistry *reg,
                                                    const char *receiver_qn,
                                                    const char *method_name);

// Look up a type by qualified name.
const CBMRegisteredType *cbm_registry_lookup_type(const CBMTypeRegistry *reg,
                                                  const char *qualified_name);

// Look up a function by qualified name.
const CBMRegisteredFunc *cbm_registry_lookup_func(const CBMTypeRegistry *reg,
                                                  const char *qualified_name);

// Look up a symbol (type or function) in a package by short name.
// package_qn is the package prefix (e.g., "proj.pkg").
/* Build in an arena that outlives every use (owner arena for shared registries,
 * walk scratch for per-file registries). QN strings and registered identities
 * must remain immutable while a snapshot is used. Appends do not invalidate
 * it. Sealed registries are unchanged. A failed rebuild discards the old order
 * and queries scan the complete registry instead. */
void cbm_registry_build_func_qn_order(CBMTypeRegistry *reg, CBMArena *arena);
void cbm_registry_build_type_qn_order(CBMTypeRegistry *reg, CBMArena *arena);

/* Boolean starts-with over all function/method QNs in the fallback chain.
 * Does not allocate or mutate. NULL prefix is false. Optional visits
 * accumulates compared entries, including tail scans; fully indexed links use
 * a lower bound plus at most one candidate. */
bool cbm_registry_has_func_qn_prefix(const CBMTypeRegistry *reg, const char *prefix,
                                     uint64_t *visits);

/* Single-registry literal-prefix query over TYPE QNs. Results keep the
 * original array order (duplicate QNs included), followed by the captured
 * unindexed tail. With a missing scratch arena, an invalid snapshot or
 * optimization OOM the iterator falls back to the full linear scan. visits
 * counts inspected QNs (search, count, fill and tail passes). */
typedef struct {
    const CBMTypeRegistry *reg;
    const char *prefix;
    size_t prefix_len;
    int *indices;
    int count;
    int pos;
    int tail_i;
    int tail_end;
    uint64_t visits;
} CBMQNPrefixIter;

void cbm_registry_types_with_qn_prefix(const CBMTypeRegistry *reg, const char *prefix,
                                       CBMArena *scratch, CBMQNPrefixIter *out);
int cbm_qn_prefix_iter_next(CBMQNPrefixIter *it);

const CBMRegisteredFunc *cbm_registry_lookup_symbol(const CBMTypeRegistry *reg,
                                                    const char *package_qn, const char *name);

// Resolve type alias chain: follow alias_of until concrete type found (max 16 levels).
const CBMRegisteredType *cbm_registry_resolve_alias(const CBMTypeRegistry *reg,
                                                    const char *type_qn);

// Look up a method by receiver type QN + method name, following alias chains.
const CBMRegisteredFunc *cbm_registry_lookup_method_aliased(const CBMTypeRegistry *reg,
                                                            const char *receiver_qn,
                                                            const char *method_name);

// Look up a method by receiver type + name, preferring the overload with matching arg count.
// Falls back to any match if no exact arg count match found.
const CBMRegisteredFunc *cbm_registry_lookup_method_by_args(const CBMTypeRegistry *reg,
                                                            const char *receiver_qn,
                                                            const char *method_name, int arg_count);

// Look up a free function by package + name, preferring matching arg count.
const CBMRegisteredFunc *cbm_registry_lookup_symbol_by_args(const CBMTypeRegistry *reg,
                                                            const char *package_qn,
                                                            const char *name, int arg_count);

// Look up a method by receiver type + name, scoring overloads by parameter type match.
// arg_types may contain NULL entries for unknown types. Falls back to arg-count matching.
const CBMRegisteredFunc *cbm_registry_lookup_method_by_types(const CBMTypeRegistry *reg,
                                                             const char *receiver_qn,
                                                             const char *method_name,
                                                             const CBMType **arg_types,
                                                             int arg_count);

// Look up a free function by package + name, scoring overloads by parameter type match.
const CBMRegisteredFunc *cbm_registry_lookup_symbol_by_types(const CBMTypeRegistry *reg,
                                                             const char *package_qn,
                                                             const char *name,
                                                             const CBMType **arg_types,
                                                             int arg_count);

// --- Auxiliary index iterators (Rust trait / free-function fallback fast paths) ---
//
// Iterate registry TYPE indices whose embedded_types contain an entry whose BARE
// name (last '.'-segment) equals `bare`. On a finalized registry this walks the
// embedded-type index plus any post-finalize tail; on an unfinalized registry it
// degrades to a full linear scan over all types (identical candidate set). Each
// matching type index is yielded at most once, in ascending registry order. The
// index is a bare-name PREFILTER — the caller MUST still apply its own exact
// predicate on each yielded type. Read-only, allocation-free. Usage:
//   CBMTypeEmbedIter it; cbm_registry_types_by_embedded_bare(reg, bare, &it);
//   int ti; while ((ti = cbm_type_embed_iter_next(&it)) >= 0) { ... reg->types[ti] ... }
typedef struct {
    const CBMTypeRegistry *reg;
    uint64_t hash;
    int chain_idx; // next entry in the embed chain, or -1
    int tail_i;    // next tail/linear type index
    int tail_end;  // reg->type_count snapshot
    int prev_type; // last yielded type index (adjacent-dedup); -1 = none
} CBMTypeEmbedIter;
void cbm_registry_types_by_embedded_bare(const CBMTypeRegistry *reg, const char *bare,
                                         CBMTypeEmbedIter *out);
int cbm_type_embed_iter_next(CBMTypeEmbedIter *it);

// Iterate FREE-function (receiver_type==NULL) indices whose short_name equals
// `short_name`. Same finalized/unfinalized behavior as above; caller re-checks its
// own predicate. Read-only, allocation-free.
typedef struct {
    const CBMTypeRegistry *reg;
    uint64_t hash;
    int chain_idx;
    int tail_i;
    int tail_end;
} CBMFreeFuncIter;
/* Iterate TYPE indices sharing a short name — the type-side twin of the free-
 * function iterator. Built by finalize into type_short_buckets; degrades to a
 * full types[] scan on an UNFINALIZED registry (same answers, old cost). Added
 * for cs_resolve_type_name's last-resort fallback, which scanned type_count per
 * unresolved name — quadratic against the shared Tier-2 registry. */
typedef struct {
    const CBMTypeRegistry *reg;
    uint64_t hash;
    int chain_idx;
    int tail_i;
    int tail_end;
} CBMTypeShortIter;
void cbm_registry_types_by_short_name(const CBMTypeRegistry *reg, const char *short_name,
                                      CBMTypeShortIter *out);
int cbm_type_short_iter_next(CBMTypeShortIter *it);

void cbm_registry_free_funcs_by_short_name(const CBMTypeRegistry *reg, const char *short_name,
                                           CBMFreeFuncIter *out);
int cbm_free_func_iter_next(CBMFreeFuncIter *it);

// --- TS-specific helpers (return NULL for types without these signatures) ---

// If the type has a call signature (e.g., `interface F { (x:number): string }`), return
// a synthesised CBMRegisteredFunc whose qualified_name is "<type_qn>.__call" and
// short_name is "__call". Returns NULL if no call signature is present, the type is
// missing, or the receiver type was not registered. Caller must NOT free.
const CBMRegisteredFunc *cbm_registry_lookup_callable(const CBMTypeRegistry *reg, CBMArena *arena,
                                                      const char *type_qn);

// If the type has an index signature, return the value type produced by indexing with
// the given key type (string vs number). Returns NULL if no matching index signature.
const CBMType *cbm_registry_lookup_index_signature(const CBMTypeRegistry *reg, const char *type_qn,
                                                   const CBMType *key_type);

#ifdef __cplusplus
}
#endif

#endif // CBM_LSP_TYPE_REGISTRY_H
