#include "type_registry.h"
#include "lsp_work.h"
#include <string.h>
#include <stdlib.h>

// FNV-1a 64-bit hash. Public domain. Inline so no extra dep.
static uint64_t fnv1a(const char* s) {
    uint64_t h = 0xcbf29ce484222325ULL;
    if (!s) return h;
    while (*s) {
        h ^= (unsigned char)*s++;
        h *= 0x100000001b3ULL;
    }
    return h;
}

static uint64_t fnv1a_pair(const char* a, const char* b) {
    uint64_t h = 0xcbf29ce484222325ULL;
    if (a) {
        while (*a) {
            h ^= (unsigned char)*a++;
            h *= 0x100000001b3ULL;
        }
    }
    h ^= 0xff;  // separator
    h *= 0x100000001b3ULL;
    if (b) {
        while (*b) {
            h ^= (unsigned char)*b++;
            h *= 0x100000001b3ULL;
        }
    }
    return h;
}

static int next_pow2(int n) {
    int p = 1;
    while (p < n) p <<= 1;
    return p;
}

static bool func_matches_qn(const CBMRegisteredFunc* f, const char* qn) {
    return (f->qualified_name && strcmp(f->qualified_name, qn) == 0) ||
           (f->lookup_qn && strcmp(f->lookup_qn, qn) == 0);
}

static void build_qn_index(CBMTypeRegistry* reg, CBMArena* idx_arena, bool for_funcs) {
    int count = for_funcs ? reg->func_count : reg->type_count;
    if (count == 0) return;
    int capacity = count;
    if (for_funcs) {
        for (int i = 0; i < count; i++) {
            const auto& f = reg->funcs[i];
            if (f.lookup_qn && (!f.qualified_name || strcmp(f.lookup_qn, f.qualified_name) != 0))
                capacity++;
        }
    }
    int bucket_count = next_pow2(capacity * 2);
    if (bucket_count < 16) bucket_count = 16;

    int* buckets = (int*)cbm_arena_alloc(idx_arena, (size_t)bucket_count * sizeof(int));
    CBMRegistryHashEntry* entries = (CBMRegistryHashEntry*)cbm_arena_alloc(
        idx_arena, (size_t)capacity * sizeof(CBMRegistryHashEntry));
    if (!buckets || !entries) return;
    for (int i = 0; i < bucket_count; i++) buckets[i] = -1;

    int entry_count = 0;
    auto insert = [&](const char* qn, int payload) {
        if (!qn) return;
        uint64_t h = fnv1a(qn);
        int slot = (int)(h & (uint64_t)(bucket_count - 1));
        entries[entry_count] = {h, payload, buckets[slot], slot};
        buckets[slot] = entry_count++;
    };
    /* Chains are built by prepending, so the entry inserted LAST is found
     * first. Insert descending when the registry asked for first-registered
     * answers (see index_first_registered). */
    const bool first = reg->index_first_registered;
    for (int k = 0; k < count; k++) {
        int i = first ? count - 1 - k : k;
        const char* qn = for_funcs ? reg->funcs[i].qualified_name
                                   : reg->types[i].qualified_name;
        insert(qn, i);
        if (for_funcs && reg->funcs[i].lookup_qn &&
            (!qn || strcmp(reg->funcs[i].lookup_qn, qn) != 0)) {
            insert(reg->funcs[i].lookup_qn, i);
        }
    }
    if (for_funcs) {
        reg->func_qn_buckets = buckets;
        reg->func_qn_entries = entries;
        reg->func_qn_bucket_count = bucket_count;
        reg->func_qn_entry_count = count; // Indexed payloads, used as the tail-scan boundary.
    } else {
        reg->type_qn_buckets = buckets;
        reg->type_qn_entries = entries;
        reg->type_qn_bucket_count = bucket_count;
        reg->type_qn_entry_count = count;
    }
}

static void build_method_index(CBMTypeRegistry* reg, CBMArena* idx_arena) {
    if (reg->func_count == 0) return;
    int bucket_count = next_pow2(reg->func_count * 2);
    if (bucket_count < 16) bucket_count = 16;
    int* buckets = (int*)cbm_arena_alloc(idx_arena, (size_t)bucket_count * sizeof(int));
    /* Entries live beside their buckets in the index arena: a caller that
     * finalizes into a scratch arena (cbm_registry_finalize_into) must not
     * leave per-file index memory in the longer-lived registry arena. */
    CBMRegistryHashEntry* entries = (CBMRegistryHashEntry*)cbm_arena_alloc(
        idx_arena, (size_t)reg->func_count * sizeof(CBMRegistryHashEntry));
    if (!buckets || !entries) return;
    for (int i = 0; i < bucket_count; i++) buckets[i] = -1;

    int idx = 0;
    const bool first = reg->index_first_registered; /* see build_qn_index */
    for (int k = 0; k < reg->func_count; k++) {
        int i = first ? reg->func_count - 1 - k : k;
        const CBMRegisteredFunc* f = &reg->funcs[i];
        if (!f->receiver_type || !f->short_name) continue;
        uint64_t h = fnv1a_pair(f->receiver_type, f->short_name);
        int slot = (int)(h & (uint64_t)(bucket_count - 1));
        entries[idx].hash = h;
        entries[idx].payload_index = i;
        entries[idx].next_index = buckets[slot];
        entries[idx].slot = slot;
        buckets[slot] = idx;
        idx++;
    }
    reg->method_buckets = buckets;
    reg->method_entries = entries;
    reg->method_bucket_count = bucket_count;
    reg->method_entry_count = idx;
}

/* Index: bare(embedded_type) -> chain of TYPE indices declaring it. One entry per
 * (type, embedded_type). Types are iterated DESCENDING and prepended so each bucket
 * chain ends up in ASCENDING type-index order (preserves the Rust loops' first-match
 * tie-break); a type's multiple entries land adjacent so the iterator can dedup them. */
static void build_type_embed_index(CBMTypeRegistry* reg, CBMArena* idx_arena) {
    int ecount = 0;
    for (int i = 0; i < reg->type_count; i++) {
        const char** e = reg->types[i].embedded_types;
        if (!e) continue;
        for (int j = 0; e[j]; j++) ecount++;
    }
    if (ecount == 0) return;
    int bucket_count = next_pow2(ecount * 2);
    if (bucket_count < 16) bucket_count = 16;
    int* buckets = (int*)cbm_arena_alloc(idx_arena, (size_t)bucket_count * sizeof(int));
    CBMRegistryHashEntry* entries = (CBMRegistryHashEntry*)cbm_arena_alloc(
        idx_arena, (size_t)ecount * sizeof(CBMRegistryHashEntry));
    if (!buckets || !entries) return;
    for (int i = 0; i < bucket_count; i++) buckets[i] = -1;
    int idx = 0;
    for (int i = reg->type_count - 1; i >= 0; i--) {
        const char** e = reg->types[i].embedded_types;
        if (!e) continue;
        for (int j = 0; e[j]; j++) {
            const char* s = e[j];
            if (!s) continue;
            const char* dot = strrchr(s, '.');
            const char* bare = dot ? dot + 1 : s;
            uint64_t h = fnv1a(bare);
            int slot = (int)(h & (uint64_t)(bucket_count - 1));
            entries[idx].hash = h;
            entries[idx].payload_index = i;
            entries[idx].next_index = buckets[slot];
            entries[idx].slot = slot;
            buckets[slot] = idx;
            idx++;
        }
    }
    reg->type_embed_buckets = buckets;
    reg->type_embed_entries = entries;
    reg->type_embed_bucket_count = bucket_count;
    reg->type_embed_entry_count = idx;
}

/* Index: short_name -> chain of FREE-function (receiver_type==NULL) indices.
 * Descending-iterate + prepend for ascending chain order (as above). */
/* Index: key -> chain of TYPE indices. The type-side twin of the free-function
 * short-name index below; added because cs_resolve_type_name's last-resort
 * fallback scanned type_count for every unresolved name, which is quadratic
 * against a SHARED registry holding the whole corpus. `key` returns the
 * spelling a type is indexed under, or NULL to leave it out. On allocation
 * failure the index stays absent, so lookups degrade to the full scan. */
using TypeShortKeyFn = const char* (*)(const CBMRegisteredType* t);

static const char* type_key_short_name(const CBMRegisteredType* t) {
    return t->short_name;
}

static const char* type_key_qn_last_segment(const CBMRegisteredType* t) {
    const char* qn = t->qualified_name;
    if (!qn) return NULL;
    const char* dot = strrchr(qn, '.');
    return dot ? dot + 1 : qn;
}

static void build_type_short_index(CBMTypeRegistry* reg, CBMArena* idx_arena, TypeShortKeyFn key) {
    int tcount = 0;
    for (int i = 0; i < reg->type_count; i++) {
        if (key(&reg->types[i])) tcount++;
    }
    if (tcount == 0) return;
    int bucket_count = next_pow2(tcount * 2);
    if (bucket_count < 16) bucket_count = 16;
    int* buckets = (int*)cbm_arena_alloc(idx_arena, (size_t)bucket_count * sizeof(int));
    CBMRegistryHashEntry* entries = (CBMRegistryHashEntry*)cbm_arena_alloc(
        idx_arena, (size_t)tcount * sizeof(CBMRegistryHashEntry));
    if (!buckets || !entries) return;
    for (int i = 0; i < bucket_count; i++) buckets[i] = -1;
    int idx = 0;
    /* Reverse insertion so each chain yields ASCENDING types[] order — callers
     * that relied on first-match-in-registration-order keep their tie-breaks. */
    for (int i = reg->type_count - 1; i >= 0; i--) {
        const char* k = key(&reg->types[i]);
        if (!k) continue;
        uint64_t h = fnv1a(k);
        int slot = (int)(h & (uint64_t)(bucket_count - 1));
        entries[idx].hash = h;
        entries[idx].payload_index = i;
        entries[idx].next_index = buckets[slot];
        entries[idx].slot = slot;
        buckets[slot] = idx;
        idx++;
    }
    reg->type_short_buckets = buckets;
    reg->type_short_entries = entries;
    reg->type_short_bucket_count = bucket_count;
    reg->type_short_entry_count = idx;
}

/* Rebuild the type short-name index keyed on the LAST '.'-SEGMENT OF THE
 * QUALIFIED NAME instead of the registered short_name. The C/C++ namespaced-type
 * fallback matches on that segment, which is not guaranteed to equal short_name,
 * so its registries opt in after finalize (#1677). Any previous index is dropped
 * first: a failed rebuild must fall back to the full scan, never keep a stale
 * index keyed on the other spelling or on a pre-tail boundary. */
void cbm_registry_build_type_short_index(CBMTypeRegistry* reg) {
    if (!reg) return;
    reg->type_short_buckets = NULL;
    reg->type_short_entries = NULL;
    reg->type_short_bucket_count = 0;
    reg->type_short_entry_count = 0;
    if (!reg->arena || !reg->type_qn_buckets || reg->type_qn_bucket_count <= 0) return;
    build_type_short_index(reg, reg->arena, type_key_qn_last_segment);
}

static void build_ffunc_short_index(CBMTypeRegistry* reg, CBMArena* idx_arena) {
    int fcount = 0;
    for (int i = 0; i < reg->func_count; i++) {
        const CBMRegisteredFunc* f = &reg->funcs[i];
        if (!f->receiver_type && f->short_name) fcount++;
    }
    if (fcount == 0) return;
    int bucket_count = next_pow2(fcount * 2);
    if (bucket_count < 16) bucket_count = 16;
    int* buckets = (int*)cbm_arena_alloc(idx_arena, (size_t)bucket_count * sizeof(int));
    CBMRegistryHashEntry* entries = (CBMRegistryHashEntry*)cbm_arena_alloc(
        idx_arena, (size_t)fcount * sizeof(CBMRegistryHashEntry));
    if (!buckets || !entries) return;
    for (int i = 0; i < bucket_count; i++) buckets[i] = -1;
    int idx = 0;
    for (int i = reg->func_count - 1; i >= 0; i--) {
        const CBMRegisteredFunc* f = &reg->funcs[i];
        if (f->receiver_type || !f->short_name) continue;
        uint64_t h = fnv1a(f->short_name);
        int slot = (int)(h & (uint64_t)(bucket_count - 1));
        entries[idx].hash = h;
        entries[idx].payload_index = i;
        entries[idx].next_index = buckets[slot];
        entries[idx].slot = slot;
        buckets[slot] = idx;
        idx++;
    }
    reg->ffunc_short_buckets = buckets;
    reg->ffunc_short_entries = entries;
    reg->ffunc_short_bucket_count = bucket_count;
    reg->ffunc_short_entry_count = idx;
}

void cbm_registry_types_by_embedded_bare(const CBMTypeRegistry* reg, const char* bare,
                                         CBMTypeEmbedIter* out) {
    out->reg = reg;
    out->hash = fnv1a(bare);
    out->prev_type = -1;
    if (reg->type_qn_buckets && reg->type_qn_bucket_count > 0) {
        /* finalized: walk the embed chain (if built) then the post-finalize tail */
        if (reg->type_embed_buckets && reg->type_embed_bucket_count > 0) {
            int slot = (int)(out->hash & (uint64_t)(reg->type_embed_bucket_count - 1));
            out->chain_idx = reg->type_embed_buckets[slot];
        } else {
            out->chain_idx = -1;
        }
        out->tail_i = reg->type_qn_entry_count;
        out->tail_end = reg->type_count;
    } else {
        /* unfinalized: full linear scan over all types (identical candidate set) */
        out->chain_idx = -1;
        out->tail_i = 0;
        out->tail_end = reg->type_count;
    }
}

int cbm_type_embed_iter_next(CBMTypeEmbedIter* it) {
    const CBMTypeRegistry* reg = it->reg;
    while (it->chain_idx >= 0) {
        const CBMRegistryHashEntry* e = &reg->type_embed_entries[it->chain_idx];
        int p = e->payload_index;
        uint64_t h = e->hash;
        it->chain_idx = e->next_index;
        if (h != it->hash) continue; /* hash collision */
        if (p == it->prev_type) continue; /* same type, multiple matching embeds — yield once */
        it->prev_type = p;
        return p;
    }
    if (it->tail_i < it->tail_end) return it->tail_i++;
    return -1;
}

void cbm_registry_types_by_short_name(const CBMTypeRegistry* reg, const char* short_name,
                                      CBMTypeShortIter* out) {
    out->reg = reg;
    out->hash = fnv1a(short_name);
    if (reg->type_qn_buckets && reg->type_qn_bucket_count > 0) {
        if (reg->type_short_buckets && reg->type_short_bucket_count > 0) {
            int slot = (int)(out->hash & (uint64_t)(reg->type_short_bucket_count - 1));
            out->chain_idx = reg->type_short_buckets[slot];
            out->tail_i = reg->type_qn_entry_count;
        } else {
            /* Finalized, but the auxiliary index is absent (its allocation
             * failed, or a rebuild cleared it). Starting at type_qn_entry_count
             * here would SKIP every finalized type and silently shrink the
             * candidate set; scan them all instead (upstream da61c81a). */
            out->chain_idx = -1;
            out->tail_i = 0;
        }
        out->tail_end = reg->type_count;
    } else {
        /* Unfinalized registry: fall back to a full types[] scan. Same answers,
         * old cost — never a wrong result, only a slow one. */
        out->chain_idx = -1;
        out->tail_i = 0;
        out->tail_end = reg->type_count;
    }
}
int cbm_type_short_iter_next(CBMTypeShortIter* it) {
    const CBMTypeRegistry* reg = it->reg;
    while (it->chain_idx >= 0) {
        const CBMRegistryHashEntry* e = &reg->type_short_entries[it->chain_idx];
        int p = e->payload_index;
        uint64_t h = e->hash;
        it->chain_idx = e->next_index;
        if (h != it->hash) continue;
        return p; /* each type has one short_name → no dedup needed */
    }
    if (it->tail_i < it->tail_end) return it->tail_i++;
    return -1;
}
void cbm_registry_free_funcs_by_short_name(const CBMTypeRegistry* reg, const char* short_name,
                                           CBMFreeFuncIter* out) {
    out->reg = reg;
    out->hash = fnv1a(short_name);
    if (reg->func_qn_buckets && reg->func_qn_bucket_count > 0) {
        if (reg->ffunc_short_buckets && reg->ffunc_short_bucket_count > 0) {
            int slot = (int)(out->hash & (uint64_t)(reg->ffunc_short_bucket_count - 1));
            out->chain_idx = reg->ffunc_short_buckets[slot];
        } else {
            out->chain_idx = -1;
        }
        out->tail_i = reg->func_qn_entry_count;
        out->tail_end = reg->func_count;
    } else {
        out->chain_idx = -1;
        out->tail_i = 0;
        out->tail_end = reg->func_count;
    }
}

int cbm_free_func_iter_next(CBMFreeFuncIter* it) {
    const CBMTypeRegistry* reg = it->reg;
    while (it->chain_idx >= 0) {
        const CBMRegistryHashEntry* e = &reg->ffunc_short_entries[it->chain_idx];
        int p = e->payload_index;
        uint64_t h = e->hash;
        it->chain_idx = e->next_index;
        if (h != it->hash) continue;
        return p; /* each free func has one short_name → no dedup needed */
    }
    if (it->tail_i < it->tail_end) return it->tail_i++;
    return -1;
}

/* ── Registry tail memo (upstream 835c806d) ─────────────────────────────
 * A tail this short is scanned; it is not worth a memo. */
enum { CBM_REGISTRY_TAIL_SCAN = 64 };

/* The first row from `from` on that registered the name, or -1. The memo
 * answers for the rows it holds, and the rows behind it are scanned. A func
 * row matches on its qualified_name or its lookup_qn, as lookup_func_self. */
static int tail_first_func(const CBMTypeRegistry *reg, int from, const char *qualified_name) {
    const CBMRegistryTail *tail = &reg->func_tail;
    if (tail->start == from && tail->synced > from) {
        CBM_LSP_WORK(1);
        int row = cbm_idxmemo_get(&tail->first, qualified_name);
        if (row >= 0)
            return row;
        from = tail->synced;
    }
    for (int i = from; i < reg->func_count; i++) {
        CBM_LSP_WORK(1);
        if (func_matches_qn(&reg->funcs[i], qualified_name))
            return i;
    }
    return -1;
}

static int tail_first_type(const CBMTypeRegistry *reg, int from, const char *qualified_name) {
    const CBMRegistryTail *tail = &reg->type_tail;
    if (tail->start == from && tail->synced > from) {
        CBM_LSP_WORK(1);
        int row = cbm_idxmemo_get(&tail->first, qualified_name);
        if (row >= 0)
            return row;
        from = tail->synced;
    }
    for (int i = from; i < reg->type_count; i++) {
        CBM_LSP_WORK(1);
        if (reg->types[i].qualified_name &&
            strcmp(reg->types[i].qualified_name, qualified_name) == 0)
            return i;
    }
    return -1;
}

/* Remember `key` for `row` unless an earlier row holds it. False when the memo
 * could not take it (no memory): the row then stays behind `synced`. */
static bool tail_put(CBMRegistryTail *tail, CBMArena *arena, const char *key, int row) {
    if (!key)
        return true;
    CBM_LSP_WORK(1);
    cbm_idxmemo_put_if_absent(&tail->first, arena, key, row);
    return cbm_idxmemo_get(&tail->first, key) >= 0;
}

/* Brings a long tail's memo up to date. An index built since starts it over. */
static void tail_sync_funcs(CBMTypeRegistry *reg) {
    CBMRegistryTail *tail = &reg->func_tail;
    int from = reg->func_qn_buckets && reg->func_qn_bucket_count > 0 ? reg->func_qn_entry_count : 0;
    if (!reg->tail_arena || reg->func_count - from < CBM_REGISTRY_TAIL_SCAN)
        return;
    if (tail->start != from) {
        memset(&tail->first, 0, sizeof(tail->first));
        tail->start = from;
        tail->synced = from;
    }
    for (; tail->synced < reg->func_count; tail->synced++) {
        const CBMRegisteredFunc *f = &reg->funcs[tail->synced];
        if (!tail_put(tail, reg->tail_arena, f->qualified_name, tail->synced) ||
            !tail_put(tail, reg->tail_arena, f->lookup_qn, tail->synced))
            return;
    }
}

static void tail_sync_types(CBMTypeRegistry *reg) {
    CBMRegistryTail *tail = &reg->type_tail;
    int from = reg->type_qn_buckets && reg->type_qn_bucket_count > 0 ? reg->type_qn_entry_count : 0;
    if (!reg->tail_arena || reg->type_count - from < CBM_REGISTRY_TAIL_SCAN)
        return;
    if (tail->start != from) {
        memset(&tail->first, 0, sizeof(tail->first));
        tail->start = from;
        tail->synced = from;
    }
    for (; tail->synced < reg->type_count; tail->synced++) {
        if (!tail_put(tail, reg->tail_arena, reg->types[tail->synced].qualified_name, tail->synced))
            return;
    }
}

void cbm_registry_index_types_into(CBMTypeRegistry *reg, CBMArena *idx_arena) {
    if (!reg || !idx_arena)
        return;
    bool first = reg->index_first_registered;
    reg->index_first_registered = true;
    build_qn_index(reg, idx_arena, /*for_funcs=*/false);
    build_type_short_index(reg, idx_arena, type_key_short_name);
    reg->index_first_registered = first;
    tail_sync_types(reg);
}

CBMRegisteredType *cbm_registry_first_own_type(CBMTypeRegistry *reg, const char *qualified_name) {
    if (!reg || !qualified_name)
        return NULL;
    int indexed = 0, lowest = -1;
    if (reg->type_qn_buckets && reg->type_qn_bucket_count > 0) {
        indexed = reg->type_qn_entry_count;
        uint64_t h = fnv1a(qualified_name);
        int slot = (int)(h & (uint64_t)(reg->type_qn_bucket_count - 1));
        for (int idx = reg->type_qn_buckets[slot]; idx >= 0;
             idx = reg->type_qn_entries[idx].next_index) {
            CBM_LSP_WORK(1);
            int p = reg->type_qn_entries[idx].payload_index;
            if (reg->type_qn_entries[idx].hash == h && reg->types[p].qualified_name &&
                strcmp(reg->types[p].qualified_name, qualified_name) == 0 &&
                (lowest < 0 || p < lowest)) {
                lowest = p;
            }
        }
    }
    if (lowest < 0)
        lowest = tail_first_type(reg, indexed, qualified_name);
    return lowest >= 0 ? &reg->types[lowest] : NULL;
}

CBMRegisteredFunc *cbm_registry_first_own_func(CBMTypeRegistry *reg, const char *qualified_name) {
    if (!reg || !qualified_name)
        return NULL;
    int indexed = 0, lowest = -1;
    if (reg->func_qn_buckets && reg->func_qn_bucket_count > 0) {
        indexed = reg->func_qn_entry_count;
        uint64_t h = fnv1a(qualified_name);
        int slot = (int)(h & (uint64_t)(reg->func_qn_bucket_count - 1));
        for (int idx = reg->func_qn_buckets[slot]; idx >= 0;
             idx = reg->func_qn_entries[idx].next_index) {
            CBM_LSP_WORK(1);
            int p = reg->func_qn_entries[idx].payload_index;
            if (reg->func_qn_entries[idx].hash == h && reg->funcs[p].qualified_name &&
                strcmp(reg->funcs[p].qualified_name, qualified_name) == 0 &&
                (lowest < 0 || p < lowest)) {
                lowest = p;
            }
        }
    }
    if (lowest < 0) {
        /* The tail answers by qualified_name or lookup_qn; this asks for the
         * qualified_name alone, so a row found through its lookup_qn sends the
         * rest of the tail to the scan. */
        lowest = tail_first_func(reg, indexed, qualified_name);
        if (lowest >= 0 && (!reg->funcs[lowest].qualified_name ||
                            strcmp(reg->funcs[lowest].qualified_name, qualified_name) != 0)) {
            int from = lowest + 1;
            lowest = -1;
            for (int i = from; i < reg->func_count; i++) {
                CBM_LSP_WORK(1);
                if (reg->funcs[i].qualified_name &&
                    strcmp(reg->funcs[i].qualified_name, qualified_name) == 0) {
                    lowest = i;
                    break;
                }
            }
        }
    }
    return lowest >= 0 ? &reg->funcs[lowest] : NULL;
}

int cbm_registry_first_method_row(const CBMTypeRegistry *reg, const char *receiver_qn,
                                  const char *method_name) {
    if (!reg || !receiver_qn || !method_name)
        return reg ? reg->func_count : 0;
    int from = 0;
    if (reg->method_buckets && reg->method_bucket_count > 0) {
        int lowest = -1;
        uint64_t h = fnv1a_pair(receiver_qn, method_name);
        int slot = (int)(h & (uint64_t)(reg->method_bucket_count - 1));
        for (int idx = reg->method_buckets[slot]; idx >= 0;
             idx = reg->method_entries[idx].next_index) {
            CBM_LSP_WORK(1);
            if (reg->method_entries[idx].hash != h)
                continue;
            int p = reg->method_entries[idx].payload_index;
            const CBMRegisteredFunc *f = &reg->funcs[p];
            if (f->receiver_type && f->short_name && strcmp(f->receiver_type, receiver_qn) == 0 &&
                strcmp(f->short_name, method_name) == 0 && (lowest < 0 || p < lowest))
                lowest = p;
        }
        if (lowest >= 0)
            return lowest;
        from = reg->func_qn_entry_count; /* the method index covers the rows before */
    }
    for (int i = from; i < reg->func_count; i++) {
        CBM_LSP_WORK(1);
        const CBMRegisteredFunc *f = &reg->funcs[i];
        if (f->receiver_type && f->short_name && strcmp(f->receiver_type, receiver_qn) == 0 &&
            strcmp(f->short_name, method_name) == 0)
            return i;
    }
    return reg->func_count;
}

void cbm_registry_finalize_into(CBMTypeRegistry* reg, CBMArena* idx_arena) {
    if (!reg || !idx_arena) return;
    build_qn_index(reg, idx_arena, /*for_funcs=*/true);
    build_qn_index(reg, idx_arena, /*for_funcs=*/false);
    build_method_index(reg, idx_arena);
    build_type_embed_index(reg, idx_arena);
    build_ffunc_short_index(reg, idx_arena);
    build_type_short_index(reg, idx_arena, type_key_short_name);
}

void cbm_registry_finalize(CBMTypeRegistry* reg) {
    if (!reg) return;
    cbm_registry_finalize_into(reg, reg->arena);
}

void cbm_registry_init(CBMTypeRegistry* reg, CBMArena* arena) {
    memset(reg, 0, sizeof(CBMTypeRegistry));
    reg->arena = arena;
}

void cbm_registry_add_func(CBMTypeRegistry* reg, CBMRegisteredFunc func) {
    if (reg->func_count >= reg->func_cap) {
        int new_cap = reg->func_cap == 0 ? 64 : reg->func_cap * 2;
        CBMRegisteredFunc* new_items = (CBMRegisteredFunc*)cbm_arena_alloc(reg->arena,
            (size_t)new_cap * sizeof(CBMRegisteredFunc));
        if (!new_items) return;
        if (reg->funcs && reg->func_count > 0) {
            memcpy(new_items, reg->funcs, (size_t)reg->func_count * sizeof(CBMRegisteredFunc));
        }
        reg->funcs = new_items;
        reg->func_cap = new_cap;
    }
    reg->funcs[reg->func_count++] = func;
    tail_sync_funcs(reg);
}

void cbm_registry_add_type(CBMTypeRegistry* reg, CBMRegisteredType type) {
    if (reg->type_count >= reg->type_cap) {
        int new_cap = reg->type_cap == 0 ? 64 : reg->type_cap * 2;
        CBMRegisteredType* new_items = (CBMRegisteredType*)cbm_arena_alloc(reg->arena,
            (size_t)new_cap * sizeof(CBMRegisteredType));
        if (!new_items) return;
        if (reg->types && reg->type_count > 0) {
            memcpy(new_items, reg->types, (size_t)reg->type_count * sizeof(CBMRegisteredType));
        }
        reg->types = new_items;
        reg->type_cap = new_cap;
    }
    reg->types[reg->type_count++] = type;
    tail_sync_types(reg);
}

static const CBMRegisteredFunc* lookup_method_self(const CBMTypeRegistry* reg,
    const char* receiver_qn, const char* method_name) {
    // Hashed path when registry is finalized.
    if (reg->method_buckets && reg->method_bucket_count > 0) {
        uint64_t h = fnv1a_pair(receiver_qn, method_name);
        int slot = (int)(h & (uint64_t)(reg->method_bucket_count - 1));
        for (int idx = reg->method_buckets[slot]; idx >= 0;
             idx = reg->method_entries[idx].next_index) {
            CBM_LSP_WORK(1);
            if (reg->method_entries[idx].hash != h) continue;
            const CBMRegisteredFunc* f = &reg->funcs[reg->method_entries[idx].payload_index];
            if (f->receiver_type && f->short_name &&
                strcmp(f->receiver_type, receiver_qn) == 0 &&
                strcmp(f->short_name, method_name) == 0) {
                return f;
            }
        }
        /* Funcs added AFTER finalize are not in the buckets — scan only that
         * tail (func_qn_entry_count == func_count at finalize time) so
         * post-finalize additions stay visible instead of silently vanishing. */
        for (int i = reg->func_qn_entry_count; i < reg->func_count; i++) {
            const CBMRegisteredFunc* f = &reg->funcs[i];
            CBM_LSP_WORK(1);
            if (f->receiver_type && f->short_name &&
                strcmp(f->receiver_type, receiver_qn) == 0 &&
                strcmp(f->short_name, method_name) == 0) {
                return f;
            }
        }
        return NULL;
    }

    for (int i = 0; i < reg->func_count; i++) {
        const CBMRegisteredFunc* f = &reg->funcs[i];
        CBM_LSP_WORK(1);
        if (f->receiver_type && f->short_name &&
            strcmp(f->receiver_type, receiver_qn) == 0 &&
            strcmp(f->short_name, method_name) == 0) {
            return f;
        }
    }
    return NULL;
}

const CBMRegisteredFunc* cbm_registry_lookup_method(const CBMTypeRegistry* reg,
    const char* receiver_qn, const char* method_name) {
    if (!reg || !receiver_qn || !method_name) return NULL;
    const CBMRegisteredFunc* r = lookup_method_self(reg, receiver_qn, method_name);
    if (!r && reg->fallback) {
        return cbm_registry_lookup_method(reg->fallback, receiver_qn, method_name);
    }
    return r;
}

static const CBMRegisteredType* lookup_type_self(const CBMTypeRegistry* reg,
    const char* qualified_name) {
    if (reg->type_qn_buckets && reg->type_qn_bucket_count > 0) {
        uint64_t h = fnv1a(qualified_name);
        int slot = (int)(h & (uint64_t)(reg->type_qn_bucket_count - 1));
        for (int idx = reg->type_qn_buckets[slot]; idx >= 0;
             idx = reg->type_qn_entries[idx].next_index) {
            CBM_LSP_WORK(1);
            if (reg->type_qn_entries[idx].hash != h) continue;
            int p = reg->type_qn_entries[idx].payload_index;
            if (reg->types[p].qualified_name &&
                strcmp(reg->types[p].qualified_name, qualified_name) == 0) {
                return &reg->types[p];
            }
        }
        /* Tail-scan types added after finalize (see lookup_method_self); the
         * tail memo answers for a long tail when the caller opted in. */
        int tail_row = tail_first_type(reg, reg->type_qn_entry_count, qualified_name);
        return tail_row >= 0 ? &reg->types[tail_row] : NULL;
    }

    int row = tail_first_type(reg, 0, qualified_name);
    return row >= 0 ? &reg->types[row] : NULL;
}

const CBMRegisteredType* cbm_registry_lookup_type(const CBMTypeRegistry* reg,
    const char* qualified_name) {
    if (!reg || !qualified_name) return NULL;
    const CBMRegisteredType* r = lookup_type_self(reg, qualified_name);
    if (!r && reg->fallback) {
        return cbm_registry_lookup_type(reg->fallback, qualified_name);
    }
    return r;
}

static const CBMRegisteredFunc* lookup_func_self(const CBMTypeRegistry* reg,
    const char* qualified_name) {
    if (reg->func_qn_buckets && reg->func_qn_bucket_count > 0) {
        uint64_t h = fnv1a(qualified_name);
        int slot = (int)(h & (uint64_t)(reg->func_qn_bucket_count - 1));
        for (int idx = reg->func_qn_buckets[slot]; idx >= 0;
             idx = reg->func_qn_entries[idx].next_index) {
            CBM_LSP_WORK(1);
            if (reg->func_qn_entries[idx].hash != h) continue;
            int p = reg->func_qn_entries[idx].payload_index;
            if (func_matches_qn(&reg->funcs[p], qualified_name)) {
                return &reg->funcs[p];
            }
        }
        /* Tail-scan funcs added after finalize (see lookup_method_self); the
         * tail memo answers for a long tail when the caller opted in. */
        int tail_row = tail_first_func(reg, reg->func_qn_entry_count, qualified_name);
        return tail_row >= 0 ? &reg->funcs[tail_row] : NULL;
    }

    int row = tail_first_func(reg, 0, qualified_name);
    return row >= 0 ? &reg->funcs[row] : NULL;
}

const CBMRegisteredFunc* cbm_registry_lookup_func(const CBMTypeRegistry* reg,
    const char* qualified_name) {
    if (!reg || !qualified_name) return NULL;
    const CBMRegisteredFunc* r = lookup_func_self(reg, qualified_name);
    if (!r && reg->fallback) {
        return cbm_registry_lookup_func(reg->fallback, qualified_name);
    }
    return r;
}

const CBMRegisteredType* cbm_registry_resolve_alias(const CBMTypeRegistry* reg, const char* type_qn) {
    if (!reg || !type_qn) return NULL;
    const CBMRegisteredType* rt = cbm_registry_lookup_type(reg, type_qn);
    for (int i = 0; i < 16 && rt && rt->alias_of; i++) {
        const CBMRegisteredType* next = cbm_registry_lookup_type(reg, rt->alias_of);
        if (!next) return rt;
        rt = next;
    }
    return rt;
}

const CBMRegisteredFunc* cbm_registry_lookup_method_aliased(const CBMTypeRegistry* reg,
    const char* receiver_qn, const char* method_name) {
    if (!reg || !receiver_qn || !method_name) return NULL;

    // Direct lookup first
    const CBMRegisteredFunc* f = cbm_registry_lookup_method(reg, receiver_qn, method_name);
    if (f) return f;

    // Follow alias chain
    const CBMRegisteredType* rt = cbm_registry_lookup_type(reg, receiver_qn);
    for (int i = 0; i < 16 && rt && rt->alias_of; i++) {
        f = cbm_registry_lookup_method(reg, rt->alias_of, method_name);
        if (f) return f;
        rt = cbm_registry_lookup_type(reg, rt->alias_of);
    }
    return NULL;
}

const CBMRegisteredFunc* cbm_registry_lookup_symbol(const CBMTypeRegistry* reg,
    const char* package_qn, const char* name) {
    if (!reg || !package_qn || !name) return NULL;

    // Build expected QN: package_qn.name
    size_t pkg_len = strlen(package_qn);
    size_t name_len = strlen(name);
    size_t total_len = pkg_len + 1 + name_len;

    char buf[512];
    if (total_len >= sizeof(buf)) return NULL;

    memcpy(buf, package_qn, pkg_len);
    buf[pkg_len] = '.';
    memcpy(buf + pkg_len + 1, name, name_len);
    buf[total_len] = '\0';

    return cbm_registry_lookup_func(reg, buf);
}

/* ── QN order snapshots (upstream 23e29105 / 24eb2645) ─────────────────── */

/* A stable total order, independent of qsort's treatment of equal keys. */
static int registry_qn_entry_cmp(const void* left, const void* right) {
    const auto* a = static_cast<const CBMRegistryQNEntry*>(left);
    const auto* b = static_cast<const CBMRegistryQNEntry*>(right);
    int cmp = strcmp(a->qualified_name, b->qualified_name);
    return cmp ? cmp : (a->func_index > b->func_index) - (a->func_index < b->func_index);
}

static int registry_type_qn_entry_cmp(const void* left, const void* right) {
    const auto* a = static_cast<const CBMRegistryTypeQNEntry*>(left);
    const auto* b = static_cast<const CBMRegistryTypeQNEntry*>(right);
    int cmp = strcmp(a->qualified_name, b->qualified_name);
    return cmp ? cmp : (a->type_index > b->type_index) - (a->type_index < b->type_index);
}

void cbm_registry_build_func_qn_order(CBMTypeRegistry* reg, CBMArena* arena) {
    if (!reg || !arena || reg->read_only) return;
    /* A failed rebuild must not leave an old snapshot authoritative. */
    reg->func_qn_sorted = NULL;
    reg->func_qn_sorted_count = 0;
    reg->func_qn_sorted_upto = 0;
    if (reg->func_count <= 0 ||
        (size_t)reg->func_count > (SIZE_MAX - 7) / sizeof(CBMRegistryQNEntry))
        return;
    auto* sorted = static_cast<CBMRegistryQNEntry*>(
        cbm_arena_alloc(arena, (size_t)reg->func_count * sizeof(CBMRegistryQNEntry)));
    if (!sorted) return;
    int count = 0;
    for (int i = 0; i < reg->func_count; i++) {
        if (reg->funcs[i].qualified_name) {
            sorted[count].qualified_name = reg->funcs[i].qualified_name;
            sorted[count].func_index = i;
            count++;
        }
    }
    qsort(sorted, (size_t)count, sizeof(*sorted), registry_qn_entry_cmp);
    reg->func_qn_sorted = sorted;
    reg->func_qn_sorted_count = count;
    reg->func_qn_sorted_upto = reg->func_count;
}

void cbm_registry_build_type_qn_order(CBMTypeRegistry* reg, CBMArena* arena) {
    if (!reg || !arena || reg->read_only) return;
    reg->type_qn_sorted = NULL;
    reg->type_qn_sorted_count = 0;
    reg->type_qn_sorted_upto = 0;
    if (!reg->types || reg->type_count <= 0 ||
        (size_t)reg->type_count > (SIZE_MAX - 7) / sizeof(CBMRegistryTypeQNEntry))
        return;
    auto* sorted = static_cast<CBMRegistryTypeQNEntry*>(
        cbm_arena_alloc(arena, (size_t)reg->type_count * sizeof(CBMRegistryTypeQNEntry)));
    if (!sorted) return;
    int count = 0;
    for (int i = 0; i < reg->type_count; i++) {
        if (reg->types[i].qualified_name) {
            sorted[count].qualified_name = reg->types[i].qualified_name;
            sorted[count].type_index = i;
            count++;
        }
    }
    qsort(sorted, (size_t)count, sizeof(*sorted), registry_type_qn_entry_cmp);
    reg->type_qn_sorted = sorted;
    reg->type_qn_sorted_count = count;
    reg->type_qn_sorted_upto = reg->type_count;
}

static bool registry_link_has_func_qn_prefix(const CBMTypeRegistry* reg, const char* prefix,
                                             size_t length, uint64_t* visits) {
    int scan_from = 0;
    if (reg->func_qn_sorted && reg->func_qn_sorted_upto <= reg->func_count) {
        int lo = 0, hi = reg->func_qn_sorted_count;
        while (lo < hi) {
            int mid = lo + (hi - lo) / 2;
            if (visits) (*visits)++;
            if (strcmp(reg->func_qn_sorted[mid].qualified_name, prefix) < 0)
                lo = mid + 1;
            else
                hi = mid;
        }
        if (lo < reg->func_qn_sorted_count) {
            if (visits) (*visits)++;
            if (strncmp(reg->func_qn_sorted[lo].qualified_name, prefix, length) == 0) return true;
        }
        scan_from = reg->func_qn_sorted_upto;
    }
    for (int i = scan_from; i < reg->func_count; i++) {
        if (visits) (*visits)++;
        const char* qn = reg->funcs[i].qualified_name;
        if (qn && strncmp(qn, prefix, length) == 0) return true;
    }
    return false;
}

bool cbm_registry_has_func_qn_prefix(const CBMTypeRegistry* reg, const char* prefix,
                                     uint64_t* visits) {
    if (!prefix) return false;
    size_t length = strlen(prefix);
    for (const CBMTypeRegistry* link = reg; link; link = link->fallback) {
        if (registry_link_has_func_qn_prefix(link, prefix, length, visits)) return true;
    }
    return false;
}

static int registry_index_cmp(const void* left, const void* right) {
    int a = *static_cast<const int*>(left), b = *static_cast<const int*>(right);
    return (a > b) - (a < b);
}

void cbm_registry_types_with_qn_prefix(const CBMTypeRegistry* reg, const char* prefix,
                                       CBMArena* scratch, CBMQNPrefixIter* out) {
    if (!out) return;
    memset(out, 0, sizeof(*out));
    out->reg = reg;
    out->prefix = prefix;
    if (!reg || !prefix || !reg->types) return;
    out->prefix_len = strlen(prefix);
    int total = reg->type_count > 0 ? reg->type_count : 0;
    out->tail_end = total;
    int covered = reg->type_qn_sorted_upto;
    int sorted_count = reg->type_qn_sorted_count;
    if (!reg->type_qn_sorted || covered < 0 || covered > total || sorted_count < 0 ||
        sorted_count > covered)
        return; /* initialized full-registry fallback */
    int lo = 0, hi = sorted_count;
    while (lo < hi) {
        int mid = lo + (hi - lo) / 2;
        out->visits++;
        if (strcmp(reg->type_qn_sorted[mid].qualified_name, prefix) < 0)
            lo = mid + 1;
        else
            hi = mid;
    }
    int end = lo;
    while (end < sorted_count) {
        out->visits++;
        if (strncmp(reg->type_qn_sorted[end].qualified_name, prefix, out->prefix_len) != 0) break;
        end++;
    }
    int count = end - lo;
    if (count == 0) {
        out->tail_i = covered;
        return;
    }
    if (!scratch || (size_t)count > (SIZE_MAX - 7) / sizeof(int)) return;
    auto* indices = static_cast<int*>(cbm_arena_alloc(scratch, (size_t)count * sizeof(int)));
    if (!indices) return;
    for (int i = 0; i < count; i++) indices[i] = reg->type_qn_sorted[lo + i].type_index;
    qsort(indices, (size_t)count, sizeof(*indices), registry_index_cmp);
    /* Publish only a complete block; every earlier return scans from zero. */
    out->indices = indices;
    out->count = count;
    out->tail_i = covered;
}

int cbm_qn_prefix_iter_next(CBMQNPrefixIter* it) {
    if (!it || !it->reg || !it->prefix) return -1;
    if (it->pos < it->count) return it->indices[it->pos++];
    while (it->tail_i < it->tail_end) {
        int index = it->tail_i++;
        const char* qn = it->reg->types[index].qualified_name;
        it->visits++;
        if (qn && strncmp(qn, it->prefix, it->prefix_len) == 0) return index;
    }
    return -1;
}

// Count parameters in a FUNC signature.
static int count_func_params(const CBMRegisteredFunc* f) {
    if (!f || !f->signature || f->signature->kind != CBM_TYPE_FUNC) return -1;
    if (!f->signature->data.func.param_types) return 0;
    int count = 0;
    while (f->signature->data.func.param_types[count]) count++;
    return count;
}

const CBMRegisteredFunc* cbm_registry_lookup_method_by_args(const CBMTypeRegistry* reg,
    const char* receiver_qn, const char* method_name, int arg_count) {
    if (!reg || !receiver_qn || !method_name) return NULL;

    const CBMRegisteredFunc* first_match = NULL;
    const CBMRegisteredFunc* range_match = NULL;

    // Hashed path when finalized: walk only the (receiver,name) overload chain
    // instead of every registered func. The chain holds exactly the funcs whose
    // (receiver_type, short_name) hash to this key, so results are identical to
    // the linear scan below — just O(overloads) instead of O(func_count). This
    // matters on project-wide registries: a header with thousands of method
    // calls × tens of thousands of registered funcs was O(calls×funcs) (#410).
    if (reg->method_buckets && reg->method_bucket_count > 0) {
        // The chain is in descending registration order, but the linear scan
        // resolves ties by LOWEST registration index (first exact match, else
        // first range match, else first match). Track the lowest index in each
        // category so the hashed path returns the identical func.
        int exact_pi = -1, range_pi = -1, first_pi = -1;
        uint64_t h = fnv1a_pair(receiver_qn, method_name);
        int slot = (int)(h & (uint64_t)(reg->method_bucket_count - 1));
        for (int idx = reg->method_buckets[slot]; idx >= 0;
             idx = reg->method_entries[idx].next_index) {
            if (reg->method_entries[idx].hash != h) continue;
            int pi = reg->method_entries[idx].payload_index;
            const CBMRegisteredFunc* f = &reg->funcs[pi];
            if (!f->receiver_type || !f->short_name ||
                strcmp(f->receiver_type, receiver_qn) != 0 ||
                strcmp(f->short_name, method_name) != 0)
                continue;
            if (first_pi < 0 || pi < first_pi) first_pi = pi;
            int pc = count_func_params(f);
            if (pc == arg_count) {
                if (exact_pi < 0 || pi < exact_pi) exact_pi = pi;
                continue;
            }
            int min_pc = (f->min_params >= 0) ? f->min_params : pc;
            if (arg_count >= min_pc && arg_count <= pc) {
                if (range_pi < 0 || pi < range_pi) range_pi = pi;
            }
        }
        int sel = exact_pi >= 0 ? exact_pi : (range_pi >= 0 ? range_pi : first_pi);
        if (sel >= 0) return &reg->funcs[sel];
        if (reg->fallback) {
            return cbm_registry_lookup_method_by_args(reg->fallback, receiver_qn, method_name,
                                                      arg_count);
        }
        return NULL;
    }

    for (int i = 0; i < reg->func_count; i++) {
        const CBMRegisteredFunc* f = &reg->funcs[i];
        if (f->receiver_type && f->short_name &&
            strcmp(f->receiver_type, receiver_qn) == 0 &&
            strcmp(f->short_name, method_name) == 0) {
            if (!first_match) first_match = f;
            int pc = count_func_params(f);
            if (pc == arg_count) return f;  // exact match
            // Accept if arg_count is in [min_params, pc] (default args)
            int min_pc = (f->min_params >= 0) ? f->min_params : pc;
            if (!range_match && arg_count >= min_pc && arg_count <= pc) {
                range_match = f;
            }
        }
    }
    const CBMRegisteredFunc* res = range_match ? range_match : first_match;
    if (!res && reg->fallback) {
        return cbm_registry_lookup_method_by_args(reg->fallback, receiver_qn, method_name, arg_count);
    }
    return res;
}

// --- Overload scoring by parameter type ---

// Unwrap pointer/reference to get the core QN for comparison.
static const char* type_to_qn_simple(const CBMType* t) {
    if (!t) return NULL;
    // Unwrap references and pointers
    while (t) {
        switch (t->kind) {
        case CBM_TYPE_POINTER:   t = t->data.pointer.elem; continue;
        case CBM_TYPE_REFERENCE: t = t->data.reference.elem; continue;
        case CBM_TYPE_RVALUE_REF: t = t->data.reference.elem; continue;
        case CBM_TYPE_NAMED:     return t->data.named.qualified_name;
        case CBM_TYPE_TEMPLATE:  return t->data.template_type.template_name;
        case CBM_TYPE_BUILTIN:   return t->data.builtin.name;
        default: return NULL;
        }
    }
    return NULL;
}

// Check if two types are compatible via implicit conversion.
static bool c_types_compatible(const char* expected_qn, const char* actual_qn) {
    if (!expected_qn || !actual_qn) return false;
    // const char* / char* -> std::string, std::string_view
    if (strcmp(actual_qn, "char") == 0) {
        if (strcmp(expected_qn, "std.string") == 0 ||
            strcmp(expected_qn, "std.basic_string") == 0 ||
            strcmp(expected_qn, "std.string_view") == 0 ||
            strcmp(expected_qn, "std.basic_string_view") == 0 ||
            strcmp(expected_qn, "absl.string_view") == 0) return true;
    }
    // Numeric promotions: all numeric builtins are interconvertible
    static const char* numerics[] = {"int", "long", "short", "float", "double",
        "unsigned", "size_t", "int8_t", "int16_t", "int32_t", "int64_t",
        "uint8_t", "uint16_t", "uint32_t", "uint64_t", "ptrdiff_t", NULL};
    bool exp_numeric = false, act_numeric = false;
    for (int i = 0; numerics[i]; i++) {
        if (strcmp(expected_qn, numerics[i]) == 0) exp_numeric = true;
        if (strcmp(actual_qn, numerics[i]) == 0) act_numeric = true;
    }
    if (exp_numeric && act_numeric) return true;
    // bool <-> int
    if ((strcmp(expected_qn, "bool") == 0 && act_numeric) ||
        (exp_numeric && strcmp(actual_qn, "bool") == 0)) return true;
    return false;
}

// Score an overload match: higher = better. 0 = wrong arg count (no match).
static int score_overload_match(const CBMRegisteredFunc* f, const CBMType** arg_types, int arg_count) {
    int pc = count_func_params(f);
    int min_pc = (f->min_params >= 0) ? f->min_params : pc;
    if (arg_count < min_pc || arg_count > pc) return 0;  // out of range
    if (!arg_types || !f->signature || !f->signature->data.func.param_types) return 50;
    int score = 50;
    for (int i = 0; i < arg_count; i++) {
        const CBMType* expected = f->signature->data.func.param_types[i];
        const CBMType* actual = arg_types[i];
        if (!expected || !actual || cbm_type_is_unknown(actual)) continue; // neutral
        const char* exp_qn = type_to_qn_simple(expected);
        const char* act_qn = type_to_qn_simple(actual);
        if (!exp_qn || !act_qn) continue;
        if (strcmp(exp_qn, act_qn) == 0) {
            score += 10; // exact type match
        } else if (c_types_compatible(exp_qn, act_qn)) {
            score += 5;  // implicit conversion
        }
    }
    return score;
}

const CBMRegisteredFunc* cbm_registry_lookup_method_by_types(const CBMTypeRegistry* reg,
    const char* receiver_qn, const char* method_name,
    const CBMType** arg_types, int arg_count) {
    if (!reg || !receiver_qn || !method_name) return NULL;
    // If no type info, fall back to arg-count matching
    if (!arg_types) return cbm_registry_lookup_method_by_args(reg, receiver_qn, method_name, arg_count);

    const CBMRegisteredFunc* best = NULL;
    int best_score = 0;
    const CBMRegisteredFunc* first_match = NULL;

    // Hashed path when finalized: score only the (receiver,name) overload chain
    // instead of every registered func. Identical result set to the linear scan
    // below (same membership test), but O(overloads) instead of O(func_count) —
    // the hot per-call lookup that made large-header resolve O(calls×funcs)
    // (#410: a 10989-def header took ~34s/file in the resolve phase).
    if (reg->method_buckets && reg->method_bucket_count > 0) {
        // The chain is in descending registration order. The linear scan keeps
        // the first (lowest-index) func at the best score (strict '>'), and
        // falls back to the lowest-index match. Track lowest index per category
        // so the hashed path returns the identical func.
        int best_pi = -1, first_pi = -1;
        uint64_t h = fnv1a_pair(receiver_qn, method_name);
        int slot = (int)(h & (uint64_t)(reg->method_bucket_count - 1));
        for (int idx = reg->method_buckets[slot]; idx >= 0;
             idx = reg->method_entries[idx].next_index) {
            if (reg->method_entries[idx].hash != h) continue;
            int pi = reg->method_entries[idx].payload_index;
            const CBMRegisteredFunc* f = &reg->funcs[pi];
            if (!f->receiver_type || !f->short_name ||
                strcmp(f->receiver_type, receiver_qn) != 0 ||
                strcmp(f->short_name, method_name) != 0)
                continue;
            if (first_pi < 0 || pi < first_pi) first_pi = pi;
            int s = score_overload_match(f, arg_types, arg_count);
            if (s > best_score || (s == best_score && best_pi >= 0 && pi < best_pi)) {
                best_score = s;
                best_pi = pi;
            }
        }
        // best_score starts at 0; a score of 0 means "wrong arg count" → no
        // match, exactly as the linear scan (which never sets best on s==0).
        int sel = (best_pi >= 0 && best_score > 0) ? best_pi : first_pi;
        if (sel >= 0) return &reg->funcs[sel];
        if (reg->fallback) {
            return cbm_registry_lookup_method_by_types(reg->fallback, receiver_qn, method_name,
                                                       arg_types, arg_count);
        }
        return NULL;
    }

    for (int i = 0; i < reg->func_count; i++) {
        const CBMRegisteredFunc* f = &reg->funcs[i];
        if (f->receiver_type && f->short_name &&
            strcmp(f->receiver_type, receiver_qn) == 0 &&
            strcmp(f->short_name, method_name) == 0) {
            if (!first_match) first_match = f;
            int s = score_overload_match(f, arg_types, arg_count);
            if (s > best_score) { best_score = s; best = f; }
        }
    }
    const CBMRegisteredFunc* res = best ? best : first_match;
    if (!res && reg->fallback) {
        return cbm_registry_lookup_method_by_types(reg->fallback, receiver_qn, method_name,
                                                   arg_types, arg_count);
    }
    return res;
}

const CBMRegisteredFunc* cbm_registry_lookup_symbol_by_types(const CBMTypeRegistry* reg,
    const char* package_qn, const char* name,
    const CBMType** arg_types, int arg_count) {
    if (!reg || !package_qn || !name) return NULL;
    if (!arg_types) return cbm_registry_lookup_symbol_by_args(reg, package_qn, name, arg_count);

    size_t pkg_len = strlen(package_qn);
    size_t name_len = strlen(name);
    size_t total_len = pkg_len + 1 + name_len;
    char buf[512];
    if (total_len >= sizeof(buf)) return NULL;
    memcpy(buf, package_qn, pkg_len);
    buf[pkg_len] = '.';
    memcpy(buf + pkg_len + 1, name, name_len);
    buf[total_len] = '\0';

    const CBMRegisteredFunc* best = NULL;
    int best_score = 0;
    const CBMRegisteredFunc* first_match = NULL;

    // Hashed path when finalized: walk only the QN overload chain. The func QN
    // index chains functions by graph identity and optional family name, scoring the exact
    // same overload set as the linear scan, in O(overloads) not O(func_count).
    if (reg->func_qn_buckets && reg->func_qn_bucket_count > 0) {
        int best_pi = -1, first_pi = -1;
        uint64_t h = fnv1a(buf);
        int slot = (int)(h & (uint64_t)(reg->func_qn_bucket_count - 1));
        for (int idx = reg->func_qn_buckets[slot]; idx >= 0;
             idx = reg->func_qn_entries[idx].next_index) {
            if (reg->func_qn_entries[idx].hash != h) continue;
            int pi = reg->func_qn_entries[idx].payload_index;
            const CBMRegisteredFunc* f = &reg->funcs[pi];
            if (!func_matches_qn(f, buf)) continue;
            if (first_pi < 0 || pi < first_pi) first_pi = pi;
            int s = score_overload_match(f, arg_types, arg_count);
            if (s > best_score || (s == best_score && best_pi >= 0 && pi < best_pi)) {
                best_score = s;
                best_pi = pi;
            }
        }
        int sel = (best_pi >= 0 && best_score > 0) ? best_pi : first_pi;
        if (sel >= 0) return &reg->funcs[sel];
        if (reg->fallback) {
            return cbm_registry_lookup_symbol_by_types(reg->fallback, package_qn, name, arg_types,
                                                       arg_count);
        }
        return NULL;
    }

    for (int i = 0; i < reg->func_count; i++) {
        const CBMRegisteredFunc* f = &reg->funcs[i];
        if (func_matches_qn(f, buf)) {
            if (!first_match) first_match = f;
            int s = score_overload_match(f, arg_types, arg_count);
            if (s > best_score) { best_score = s; best = f; }
        }
    }
    const CBMRegisteredFunc* res = best ? best : first_match;
    if (!res && reg->fallback) {
        return cbm_registry_lookup_symbol_by_types(reg->fallback, package_qn, name,
                                                   arg_types, arg_count);
    }
    return res;
}

const CBMRegisteredFunc* cbm_registry_lookup_symbol_by_args(const CBMTypeRegistry* reg,
    const char* package_qn, const char* name, int arg_count) {
    if (!reg || !package_qn || !name) return NULL;

    size_t pkg_len = strlen(package_qn);
    size_t name_len = strlen(name);
    size_t total_len = pkg_len + 1 + name_len;
    char buf[512];
    if (total_len >= sizeof(buf)) return NULL;
    memcpy(buf, package_qn, pkg_len);
    buf[pkg_len] = '.';
    memcpy(buf + pkg_len + 1, name, name_len);
    buf[total_len] = '\0';

    const CBMRegisteredFunc* first_match = NULL;
    const CBMRegisteredFunc* range_match = NULL;

    // Hashed path when finalized: walk only the QN overload chain (see
    // cbm_registry_lookup_symbol_by_types). O(overloads) not O(func_count).
    if (reg->func_qn_buckets && reg->func_qn_bucket_count > 0) {
        int exact_pi = -1, range_pi = -1, first_pi = -1;
        uint64_t h = fnv1a(buf);
        int slot = (int)(h & (uint64_t)(reg->func_qn_bucket_count - 1));
        for (int idx = reg->func_qn_buckets[slot]; idx >= 0;
             idx = reg->func_qn_entries[idx].next_index) {
            if (reg->func_qn_entries[idx].hash != h) continue;
            int pi = reg->func_qn_entries[idx].payload_index;
            const CBMRegisteredFunc* f = &reg->funcs[pi];
            if (!func_matches_qn(f, buf)) continue;
            if (first_pi < 0 || pi < first_pi) first_pi = pi;
            int pc = count_func_params(f);
            if (pc == arg_count) {
                if (exact_pi < 0 || pi < exact_pi) exact_pi = pi;
                continue;
            }
            int min_pc = (f->min_params >= 0) ? f->min_params : pc;
            if (arg_count >= min_pc && arg_count <= pc) {
                if (range_pi < 0 || pi < range_pi) range_pi = pi;
            }
        }
        int sel = exact_pi >= 0 ? exact_pi : (range_pi >= 0 ? range_pi : first_pi);
        if (sel >= 0) return &reg->funcs[sel];
        if (reg->fallback) {
            return cbm_registry_lookup_symbol_by_args(reg->fallback, package_qn, name, arg_count);
        }
        return NULL;
    }

    for (int i = 0; i < reg->func_count; i++) {
        const CBMRegisteredFunc* f = &reg->funcs[i];
        if (func_matches_qn(f, buf)) {
            if (!first_match) first_match = f;
            int pc = count_func_params(f);
            if (pc == arg_count) return f;
            int min_pc = (f->min_params >= 0) ? f->min_params : pc;
            if (!range_match && arg_count >= min_pc && arg_count <= pc) {
                range_match = f;
            }
        }
    }
    const CBMRegisteredFunc* res = range_match ? range_match : first_match;
    if (!res && reg->fallback) {
        return cbm_registry_lookup_symbol_by_args(reg->fallback, package_qn, name, arg_count);
    }
    return res;
}

// --- TS-specific helpers ---

const CBMRegisteredFunc* cbm_registry_lookup_callable(const CBMTypeRegistry* reg,
    CBMArena* arena, const char* type_qn) {
    if (!reg || !type_qn || !arena) return NULL;

    const CBMRegisteredType* rt = cbm_registry_lookup_type(reg, type_qn);
    if (!rt || !rt->call_signature) return NULL;

    // Synthesise a CBMRegisteredFunc whose QN is "<type_qn>.__call".
    // Allocated in the caller's arena so it lives at least as long as the registry context.
    size_t qn_len = strlen(type_qn);
    const char suffix[] = ".__call";
    size_t total = qn_len + sizeof(suffix);  // sizeof includes the NUL
    char* qn = (char*)cbm_arena_alloc(arena, total);
    if (!qn) return NULL;
    memcpy(qn, type_qn, qn_len);
    memcpy(qn + qn_len, suffix, sizeof(suffix));

    CBMRegisteredFunc* f = (CBMRegisteredFunc*)cbm_arena_alloc(arena, sizeof(CBMRegisteredFunc));
    if (!f) return NULL;
    memset(f, 0, sizeof(*f));
    f->qualified_name = qn;
    f->short_name = "__call";
    f->receiver_type = rt->qualified_name;
    f->signature = rt->call_signature;
    f->min_params = -1;
    return f;
}

const CBMType* cbm_registry_lookup_index_signature(const CBMTypeRegistry* reg,
    const char* type_qn, const CBMType* key_type) {
    if (!reg || !type_qn) return NULL;

    const CBMRegisteredType* rt = cbm_registry_lookup_type(reg, type_qn);
    if (!rt || !rt->index_value_type) return NULL;

    // If no expected key type is recorded, accept any index. Otherwise require a match
    // on BUILTIN tag — TS allows string and number index signatures and one of each.
    if (!rt->index_key_type || !key_type) return rt->index_value_type;

    if (rt->index_key_type->kind == CBM_TYPE_BUILTIN && key_type->kind == CBM_TYPE_BUILTIN) {
        const char* a = rt->index_key_type->data.builtin.name;
        const char* b = key_type->data.builtin.name;
        if (a && b && strcmp(a, b) == 0) return rt->index_value_type;
        // String index also accepts numeric keys (number → toString).
        if (a && strcmp(a, "string") == 0) return rt->index_value_type;
    }
    return NULL;
}
