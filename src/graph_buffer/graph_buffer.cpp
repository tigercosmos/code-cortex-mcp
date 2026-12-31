/*
 * graph_buffer.c — In-memory graph buffer for pipeline indexing.
 *
 * Uses foundation hash tables for O(1) node lookup by QN and edge dedup.
 * Uses dynamic arrays for ordered iteration and secondary indexes.
 *
 * Memory ownership: each node/edge is individually heap-allocated so that
 * pointers stored in hash tables remain stable when the pointer-array grows.
 * The buffer frees everything in cbm_gbuf_free().
 */
#include "foundation/constants.h"

enum {
    GB_ERR = -1,
    GB_COL_2 = 2,
    GB_COL_3 = 3,
    GB_COL_4 = 4,
    GB_COL_5 = 5,
    GB_COL_6 = 6,
    GB_COL_7 = 7,
    GB_URL_PATH_PREFIX = 12, /* strlen(""url_path":"") */
    GB_MIN_FOR_DEDUP = 2,    /* need at least 2 vectors to sort+dedup */
    GB_DEDUP_LOOKAHEAD = 1,  /* compare current with next element */
};

/* Sentinel for an edge property blob carrying no parseable "confidence": any
 * blob that states one outranks a blob that does not. */
#define CBM_EDGE_CONF_ABSENT (-1.0)
#include "graph_buffer/graph_buffer.h"
#include <yyjson/yyjson.h> // url_path extraction must match json_extract semantics
#include "store/store.h"
#include "sqlite_writer.h"
#include "foundation/hash_table.h"
#include "foundation/compat.h"
#include "foundation/log.h"
#include "foundation/dyn_array.h"
#include "foundation/profile.h"
#include "foundation/mem.h"
#include "foundation/str_util.h" // cbm_json_escape
#define XXH_INLINE_ALL
#include "xxhash/xxhash.h"
#include <sqlite3.h>

#include <chrono>
#include <algorithm>
#include <string>
#include <vector>
#include <limits.h>

#include "foundation/cbm_atomic.h"
#include <errno.h>
#include <stdint.h> // int64_t
#include <stdio.h>
#include <stdlib.h>
#include <string.h> // strdup
#include <time.h>

static inline void *intptr_to_ptr(intptr_t v) {
    void *p;
    memcpy(&p, &v, sizeof(p));
    return p;
}

/* ── Internal types ──────────────────────────────────────────────── */

/* Scratch buffer for the composite "srcID:type" secondary-index keys. */
#define EDGE_KEY_BUF CBM_SZ_256

/* One slot of the edge dedup index: a 128-bit key hash and the edge it
 * identifies. edge == NULL marks the slot empty. */
typedef struct {
    uint64_t h0;
    uint64_t h1;
    cbm_gbuf_edge_t *edge;
} edge_key_slot_t;

typedef struct {
    edge_key_slot_t *slots;
    size_t cap;   /* power of two, 0 = not allocated */
    size_t count; /* occupied slots */
} edge_key_map_t;

/* Per-type or per-key edge list stored in hash tables as values */
typedef CBM_DYN_ARRAY(const cbm_gbuf_edge_t *) edge_ptr_array_t;

/* Per-label or per-name node list */
typedef CBM_DYN_ARRAY(const cbm_gbuf_node_t *) node_ptr_array_t;

struct cbm_gbuf {
    char *project;
    char *root_path;
    int64_t next_id;
    std::atomic<int64_t> *shared_ids; /* NULL = use next_id, non-NULL = atomic source */

    /* Node storage: array of pointers to individually heap-allocated nodes.
     * This ensures pointers stored in hash tables remain valid when the
     * pointer array reallocs (only the pointer array moves, not the nodes). */
    CBM_DYN_ARRAY(cbm_gbuf_node_t *) nodes;

    /* Primary index: QN → cbm_gbuf_node_t* */
    CBMHashTable *node_by_qn;
    /* Dense id → node array (ids are sequential from alloc_next_id, shared
     * with edges → holes where edges took ids). Replaces a hash table keyed
     * on STRDUP'D DECIMAL STRINGS of the id — ~0.44 GB of buckets + key
     * strings at kernel scale, plus a snprintf+strdup+hash on every one of
     * the ~18 hot find_by_id call sites. */
    cbm_gbuf_node_t **by_id;
    /* Worker buffers (cbm_gbuf_new_worker) keep no by_id array: their ids come
     * from the shared counter, so a dense array would span the whole global id
     * space in every worker and all of them would double in lockstep. */
    bool by_id_off;
    int64_t by_id_cap;

    /* Secondary node indexes */
    CBMHashTable *nodes_by_label; /* key: label, value: (node_ptr_array_t*) */
    CBMHashTable *nodes_by_name;  /* key: name, value: (node_ptr_array_t*) */

    /* Edge storage: array of pointers to individually heap-allocated edges */
    CBM_DYN_ARRAY(cbm_gbuf_edge_t *) edges;

    /* Edge dedup index: 128-bit hash of (source, target, type[, local_name])
     * → cbm_gbuf_edge_t*. See edge_key_hash. */
    edge_key_map_t edge_by_key;

    /* Edge secondary indexes: composite keys → edge_ptr_array_t */
    CBMHashTable *edges_by_source_type; /* "srcID:type" → edge_ptr_array_t* */
    CBMHashTable *edges_by_target_type; /* "tgtID:type" → edge_ptr_array_t* */
    CBMHashTable *edges_by_type;        /* "type" → edge_ptr_array_t* */

    /* String intern pool for highly-repetitive fields (node label/file_path,
     * edge type). Maps string content → owned canonical copy, collapsing
     * O(nodes+edges) duplicate allocations to O(distinct). The pool owns the
     * copies; interned pointers are stable for the buffer lifetime and are NOT
     * freed by free_node_strings/free_edge_strings — only once in cbm_gbuf_free. */
    CBMHashTable *intern_pool;

    /* See cbm_gbuf_set_edge_writer. Both borrowed. */
    const char *edge_writer;
    const cbm_gbuf_t *edge_writer_nodes;

    /* Vector storage for semantic embeddings (filled by pass_semantic_edges,
     * consumed by cbm_write_db during dump). */
    CBMDumpVector *dump_vectors;
    int dump_vector_count;
    int dump_vector_cap;

    /* Token vector storage for enriched RI vectors (query-time lookup). */
    CBMDumpTokenVec *dump_token_vecs;
    int dump_token_vec_count;
    int dump_token_vec_cap;
};

/* ── Helpers ─────────────────────────────────────────────────────── */

static char *heap_strdup(const char *s) {
    return s ? strdup(s) : strdup("{}");
}

/* Intern a repetitive string into the buffer's pool: identical content collapses
 * to a single heap copy owned by the pool. NULL maps to "{}" (matches
 * heap_strdup). The returned pointer is stable for the buffer's lifetime and
 * must never be freed or mutated by callers. Returns NULL only on OOM. */
static const char *gb_intern(cbm_gbuf_t *gb, const char *s) {
    const char *key = s ? s : "{}";
    const char *found = (const char *)cbm_ht_get(gb->intern_pool, key);
    if (found) {
        return found;
    }
    char *copy = strdup(key);
    if (copy) {
        cbm_ht_set(gb->intern_pool, copy, copy); /* key == value == owned copy */
    }
    return copy;
}

/* Format an int64 as decimal (same output as snprintf "%lld"). Key building
 * runs on every node/edge lookup and insert — millions of calls per index —
 * and snprintf's format machinery dominated the resolve/dump profile here.
 * Returns the number of chars written (excluding the NUL). */
static size_t fmt_i64(char *buf, size_t bufsz, int64_t v) {
    char tmp[CBM_SZ_32];
    size_t n = 0;
    uint64_t u = v < 0 ? (uint64_t)(-(v + 1)) + 1u : (uint64_t)v;
    do {
        tmp[n++] = (char)('0' + (u % 10u));
        u /= 10u;
    } while (u > 0);
    size_t w = 0;
    if (v < 0 && w + SKIP_ONE < bufsz) {
        buf[w++] = '-';
    }
    while (n > 0 && w + SKIP_ONE < bufsz) {
        buf[w++] = tmp[--n];
    }
    buf[w] = '\0';
    return w;
}

/* Append src (NUL-terminated) to buf starting at offset w, bounded by bufsz.
 * Returns the new write offset. */
static size_t append_str(char *buf, size_t bufsz, size_t w, const char *src) {
    while (*src && w + SKIP_ONE < bufsz) {
        buf[w++] = *src++;
    }
    if (w < bufsz) {
        buf[w] = '\0';
    }
    return w;
}

static void make_id_key(char *buf, size_t bufsz, int64_t id) {
    fmt_i64(buf, bufsz, id);
}

/* ── Edge dedup index: 128-bit key hash → edge, open addressing ───────
 *
 * The dedup key is (source_id, target_id, type) plus, for IMPORTS edges, the
 * imported symbol's local_name (#768): IMPORTS edges carry exactly one
 * local_name each, so two named imports from the same specifier resolve to
 * the same (source, target) pair but are DISTINCT symbols. Keying on
 * local_name too stops the second import from dedup-colliding with and
 * overwriting the first — every pass that walks IMPORTS edges
 * (pass_calls.cpp, pass_usages.cpp, pass_semantic.cpp, pass_lsp_cross.cpp)
 * expects one local_name per edge, so losing an edge here silently breaks
 * cross-file call resolution for whichever symbol got dropped, not just
 * "who imports X" queries. Other edge types keep the plain
 * (source, target, type) key: collapsing repeat edges of the same type
 * between the same two nodes (e.g. multiple call sites) into one preserves
 * the relationship; CALLS properties retain the distinct source lines
 * separately.
 *
 * The key used to be composed as the string "src:tgt:type[:local_name]" in a
 * 256-byte buffer and strdup'd into a string-keyed hash table — one heap
 * string per edge (15.8M of them on a kernel-sized repo), plus a re-keying
 * branch for local_names too long for the buffer, because a TRUNCATED key
 * would collide two long names sharing a prefix and drop an edge. Hashing the
 * components instead costs 16 bytes per edge, has no length limit at all, and
 * retires the truncation branch. Component boundaries are unambiguous because
 * each step seeds the next from the whole accumulator, so a differing prefix
 * changes every later step. A false dedup needs both 64-bit halves to
 * collide: ~n²/2¹²⁹ for n edges, below every other failure mode of the index.
 *
 * Linear probing, backward-shift deletion (no tombstones), load under 1/2.
 * Values are the edge pointers, which are stable heap records. */

/* Fold one key component into the running 128-bit accumulator. */
static XXH128_hash_t edge_key_mix(XXH128_hash_t acc, const void *data, size_t len) {
    XXH128_hash_t h = XXH3_128bits_withSeed(data, len, acc.low64);
    h.low64 ^= acc.high64;
    h.high64 += acc.low64;
    return h;
}

static XXH128_hash_t edge_key_hash(int64_t src, int64_t tgt, const char *type,
                                   const char *properties_json) {
    int64_t ids[PAIR_LEN] = {src, tgt};
    XXH128_hash_t h = XXH3_128bits(ids, sizeof(ids));
    h = edge_key_mix(h, type, strlen(type));

    if (properties_json && strcmp(type, "IMPORTS") == 0) {
        static const char local_name_key[] = "\"local_name\":\"";
        const char *ln = strstr(properties_json, local_name_key);
        if (ln) {
            ln += sizeof(local_name_key) - SKIP_ONE;
            const char *end = strchr(ln, '"');
            size_t ln_len = end ? (size_t)(end - ln) : strlen(ln);
            h = edge_key_mix(h, ln, ln_len);
        }
    }
    return h;
}

static void edge_key_map_free(edge_key_map_t *m) {
    free(m->slots);
    m->slots = NULL;
    m->cap = 0;
    m->count = 0;
}

static edge_key_slot_t *edge_key_map_find(const edge_key_map_t *m, XXH128_hash_t h) {
    if (!m->slots) {
        return NULL;
    }
    size_t mask = m->cap - SKIP_ONE;
    for (size_t i = (size_t)h.low64 & mask;; i = (i + SKIP_ONE) & mask) {
        edge_key_slot_t *slot = &m->slots[i];
        if (!slot->edge) {
            return NULL;
        }
        if (slot->h0 == h.low64 && slot->h1 == h.high64) {
            return slot;
        }
    }
}

/* Double the table and re-home every live slot. Returns false on OOM, leaving
 * the table untouched — the caller then skips the dedup entry (a duplicate
 * edge, never a lost one). */
static bool edge_key_map_grow(edge_key_map_t *m) {
    size_t new_cap = m->cap ? m->cap * PAIR_LEN : (size_t)CBM_SZ_512;
    edge_key_slot_t *slots = (edge_key_slot_t *)calloc(new_cap, sizeof(*slots));
    if (!slots) {
        return false;
    }
    size_t mask = new_cap - SKIP_ONE;
    for (size_t i = 0; i < m->cap; i++) {
        edge_key_slot_t *slot = &m->slots[i];
        if (!slot->edge) {
            continue;
        }
        size_t j = (size_t)slot->h0 & mask;
        while (slots[j].edge) {
            j = (j + SKIP_ONE) & mask;
        }
        slots[j] = *slot;
    }
    free(m->slots);
    m->slots = slots;
    m->cap = new_cap;
    return true;
}

static bool edge_key_map_set(edge_key_map_t *m, XXH128_hash_t h, cbm_gbuf_edge_t *edge) {
    if ((m->count + SKIP_ONE) * PAIR_LEN > m->cap && !edge_key_map_grow(m)) {
        return false;
    }
    size_t mask = m->cap - SKIP_ONE;
    size_t i = (size_t)h.low64 & mask;
    while (m->slots[i].edge) {
        if (m->slots[i].h0 == h.low64 && m->slots[i].h1 == h.high64) {
            m->slots[i].edge = edge;
            return true;
        }
        i = (i + SKIP_ONE) & mask;
    }
    m->slots[i].h0 = h.low64;
    m->slots[i].h1 = h.high64;
    m->slots[i].edge = edge;
    m->count++;
    return true;
}

static void edge_key_map_delete(edge_key_map_t *m, XXH128_hash_t h) {
    edge_key_slot_t *slot = edge_key_map_find(m, h);
    if (!slot) {
        return;
    }
    size_t mask = m->cap - SKIP_ONE;
    size_t i = (size_t)(slot - m->slots);
    m->slots[i].edge = NULL;
    m->count--;
    /* Backward shift: pull later entries of the same probe run into the hole,
     * so the run stays contiguous and no tombstone is needed. */
    for (size_t j = (i + SKIP_ONE) & mask; m->slots[j].edge; j = (j + SKIP_ONE) & mask) {
        size_t home = (size_t)m->slots[j].h0 & mask;
        /* The entry at j may move to i when its home is not inside (i, j]. */
        bool movable = (i <= j) ? (home <= i || home > j) : (home <= i && home > j);
        if (movable) {
            m->slots[i] = m->slots[j];
            m->slots[j].edge = NULL;
            i = j;
        }
    }
}

static void make_src_type_key(char *buf, size_t bufsz, int64_t src, const char *type) {
    size_t w = fmt_i64(buf, bufsz, src);
    w = append_str(buf, bufsz, w, ":");
    append_str(buf, bufsz, w, type);
}

/* Get or create a node_ptr_array_t in a hash table */
static node_ptr_array_t *get_or_create_node_array(CBMHashTable *ht, const char *key) {
    if (!ht) {
        return NULL; /* worker buffer: no secondary indexes (cbm_gbuf_new_worker) */
    }
    node_ptr_array_t *arr = (node_ptr_array_t *)cbm_ht_get(ht, key);
    if (!arr) {
        arr = (__typeof__(arr))calloc(CBM_ALLOC_ONE, sizeof(node_ptr_array_t));
        // Most secondary-index keys have one value. Keep geometric growth,
        // but avoid reserving eight pointers for every singleton bucket.
        cbm_da_reserve(arr, 1);
        cbm_ht_set(ht, strdup(key), arr);
    }
    return arr;
}

/* Get or create an edge_ptr_array_t in a hash table */
static edge_ptr_array_t *get_or_create_edge_array(CBMHashTable *ht, const char *key) {
    if (!ht) {
        return NULL; /* worker buffer: no secondary indexes (cbm_gbuf_new_worker) */
    }
    edge_ptr_array_t *arr = (edge_ptr_array_t *)cbm_ht_get(ht, key);
    if (!arr) {
        arr = (__typeof__(arr))calloc(CBM_ALLOC_ONE, sizeof(edge_ptr_array_t));
        // Most secondary-index keys have one value. Keep geometric growth,
        // but avoid reserving eight pointers for every singleton bucket.
        cbm_da_reserve(arr, 1);
        cbm_ht_set(ht, strdup(key), arr);
    }
    return arr;
}

/* Free a node_ptr_array_t (callback for hash table iteration) */
static void free_node_array(const char *key, void *value, void *ud) {
    (void)ud;
    node_ptr_array_t *arr = (node_ptr_array_t *)value;
    if (arr) {
        cbm_da_free(arr);
        free(arr);
    }
    free((void *)key);
}

/* Free an edge_ptr_array_t (callback) */
static void free_edge_array(const char *key, void *value, void *ud) {
    (void)ud;
    edge_ptr_array_t *arr = (edge_ptr_array_t *)value;
    if (arr) {
        cbm_da_free(arr);
        free(arr);
    }
    free((void *)key);
}

/* Free keys only (for edge_by_key, deleted_set) */
static void free_key_only(const char *key, void *value, void *ud) {
    (void)value;
    (void)ud;
    free((void *)key);
}

/* Free a single node's owned strings. label and file_path are interned
 * (pool-owned) — NOT freed here; the pool frees them once in cbm_gbuf_free. */
static void free_node_strings(cbm_gbuf_node_t *n) {
    free(n->name);
    free(n->qualified_name);
    free(n->properties_json);
}

/* Free a single edge's owned strings. type is interned (pool-owned) — NOT
 * freed here; the pool frees it once in cbm_gbuf_free. */
static void free_edge_strings(cbm_gbuf_edge_t *e) {
    free(e->properties_json);
}

/* Allocate the next buffer-local or shared-atomic ID. */
static int64_t alloc_next_id(cbm_gbuf_t *gb) {
    if (gb->shared_ids) {
        return atomic_fetch_add_explicit(gb->shared_ids, SKIP_ONE, memory_order_relaxed);
    }
    return gb->next_id++;
}

/* Swap-remove a node from a node_ptr_array by ID. */
static void remove_node_from_ptr_array(node_ptr_array_t *arr, int64_t node_id) {
    if (!arr) {
        return;
    }
    for (int j = 0; j < arr->count; j++) {
        if (arr->items[j]->id == node_id) {
            arr->items[j] = arr->items[--arr->count];
            return;
        }
    }
}

/* A deleted edge (id 0) or node (no qualified name) still listed in an index. */
static bool array_item_deleted(const cbm_gbuf_edge_t *e) {
    return e->id == 0;
}
static bool array_item_deleted(const cbm_gbuf_node_t *n) {
    return n->qualified_name == NULL;
}

/* Drop the deleted items from every listed bucket, keeping the order of the
 * rest. A bucket is compacted once however often it is listed, so a bulk
 * deletion costs the size of the touched buckets, not that times the number
 * of deleted items. */
template <typename Array> static void compact_touched_buckets(std::vector<Array *> &touched) {
    std::sort(touched.begin(), touched.end());
    touched.erase(std::unique(touched.begin(), touched.end()), touched.end());
    for (Array *arr : touched) {
        if (!arr) {
            continue;
        }
        int kept = 0;
        for (int i = 0; i < arr->count; i++) {
            if (!array_item_deleted(arr->items[i])) {
                arr->items[kept++] = arr->items[i];
            }
        }
        arr->count = kept;
    }
}

int cbm_gbuf_delete_edges_if(cbm_gbuf_t *gb, cbm_gbuf_edge_pred_fn drop, void *userdata) {
    if (!gb || !drop) {
        return 0;
    }
    std::vector<cbm_gbuf_edge_t *> dead;
    std::vector<edge_ptr_array_t *> touched;
    int kept = 0;
    for (int i = 0; i < gb->edges.count; i++) {
        cbm_gbuf_edge_t *e = gb->edges.items[i];
        if (!drop(e, userdata)) {
            gb->edges.items[kept++] = e;
            continue;
        }
        edge_key_map_delete(&gb->edge_by_key,
                            edge_key_hash(e->source_id, e->target_id, e->type, e->properties_json));
        if (gb->edges_by_type) {
            char key[EDGE_KEY_BUF];
            make_src_type_key(key, sizeof(key), e->source_id, e->type);
            touched.push_back((edge_ptr_array_t *)cbm_ht_get(gb->edges_by_source_type, key));
            make_src_type_key(key, sizeof(key), e->target_id, e->type);
            touched.push_back((edge_ptr_array_t *)cbm_ht_get(gb->edges_by_target_type, key));
            touched.push_back((edge_ptr_array_t *)cbm_ht_get(gb->edges_by_type, e->type));
        }
        e->id = 0;
        dead.push_back(e);
    }
    gb->edges.count = kept;
    compact_touched_buckets(touched);
    for (cbm_gbuf_edge_t *e : dead) {
        free_edge_strings(e);
        free(e);
    }
    return (int)dead.size();
}

/* Deletes an edge whose endpoint was just taken out of the by-id index. */
static bool edge_lost_endpoint(cbm_gbuf_edge_t *e, void *userdata) {
    const cbm_gbuf_t *gb = (const cbm_gbuf_t *)userdata;
    return !cbm_gbuf_find_by_id(gb, e->source_id) || !cbm_gbuf_find_by_id(gb, e->target_id);
}

static void node_array_push(node_ptr_array_t *arr, const cbm_gbuf_node_t *node);

/* Register a node in primary (QN, ID) and secondary (label, name) indexes. */
static void register_node_in_indexes(cbm_gbuf_t *gb, cbm_gbuf_node_t *node) {
    cbm_ht_set(gb->node_by_qn, node->qualified_name, node);

    if (!gb->by_id_off) {
        if (node->id >= gb->by_id_cap) {
            int64_t nc = gb->by_id_cap > 0 ? gb->by_id_cap : (int64_t)CBM_SZ_1K;
            while (nc <= node->id) {
                nc *= 2;
            }
            cbm_gbuf_node_t **grown =
                (cbm_gbuf_node_t **)realloc(gb->by_id, (size_t)nc * sizeof(*grown));
            if (grown) {
                memset(grown + gb->by_id_cap, 0, (size_t)(nc - gb->by_id_cap) * sizeof(*grown));
                gb->by_id = grown;
                gb->by_id_cap = nc;
            }
        }
        if (node->id >= 0 && node->id < gb->by_id_cap) {
            gb->by_id[node->id] = node;
        }
    }

    node_array_push(get_or_create_node_array(gb->nodes_by_label, node->label ? node->label : ""),
                    node);
    node_array_push(get_or_create_node_array(gb->nodes_by_name, node->name ? node->name : ""),
                    node);
}

/* Push a node/edge pointer into a dynamic array (wraps macro to reduce CC
 * contribution). NULL = the buffer has no such index (worker buffers). */
static void node_array_push(node_ptr_array_t *arr, const cbm_gbuf_node_t *node) {
    if (!arr) {
        return;
    }
    cbm_da_push(arr, node);
}

static void edge_array_push(edge_ptr_array_t *arr, const cbm_gbuf_edge_t *edge) {
    if (!arr) {
        return;
    }
    cbm_da_push(arr, edge);
}

/* Index an edge by one key into a hash table bucket. */
static void index_edge_by_key(CBMHashTable *ht, const char *key, cbm_gbuf_edge_t *edge) {
    edge_ptr_array_t *arr = get_or_create_edge_array(ht, key);
    edge_array_push(arr, (const cbm_gbuf_edge_t *)edge);
}

/* Register an edge in secondary indexes (source_type, target_type, type). */
static void register_edge_in_indexes(cbm_gbuf_t *gb, cbm_gbuf_edge_t *edge) {
    char key[EDGE_KEY_BUF];

    make_src_type_key(key, sizeof(key), edge->source_id, edge->type);
    index_edge_by_key(gb->edges_by_source_type, key, edge);

    make_src_type_key(key, sizeof(key), edge->target_id, edge->type);
    index_edge_by_key(gb->edges_by_target_type, key, edge);

    index_edge_by_key(gb->edges_by_type, edge->type, edge);
}

/* Release all lookup hash tables (used by dump after building arrays). */
static void release_gbuf_indexes(cbm_gbuf_t *gb) {
    cbm_ht_free(gb->node_by_qn);
    gb->node_by_qn = NULL;
    free(gb->by_id);
    gb->by_id = NULL;
    gb->by_id_cap = 0;
    cbm_ht_foreach(gb->nodes_by_label, free_node_array, NULL);
    cbm_ht_free(gb->nodes_by_label);
    gb->nodes_by_label = NULL;
    cbm_ht_foreach(gb->nodes_by_name, free_node_array, NULL);
    cbm_ht_free(gb->nodes_by_name);
    gb->nodes_by_name = NULL;
    edge_key_map_free(&gb->edge_by_key);
    cbm_ht_foreach(gb->edges_by_source_type, free_edge_array, NULL);
    cbm_ht_free(gb->edges_by_source_type);
    gb->edges_by_source_type = NULL;
    cbm_ht_foreach(gb->edges_by_target_type, free_edge_array, NULL);
    cbm_ht_free(gb->edges_by_target_type);
    gb->edges_by_target_type = NULL;
    cbm_ht_foreach(gb->edges_by_type, free_edge_array, NULL);
    cbm_ht_free(gb->edges_by_type);
    gb->edges_by_type = NULL;
}

/* ── Lifecycle ──────────────────────────────────────────────────── */

cbm_gbuf_t *cbm_gbuf_new(const char *project, const char *root_path) {
    cbm_gbuf_t *gb = (cbm_gbuf_t *)calloc(CBM_ALLOC_ONE, sizeof(cbm_gbuf_t));
    if (!gb) {
        return NULL;
    }

    gb->project = strdup(project ? project : "");
    gb->root_path = strdup(root_path ? root_path : "");
    gb->next_id = SKIP_ONE;
    gb->shared_ids = NULL;

    gb->node_by_qn = cbm_ht_create(CBM_SZ_256);
    gb->by_id = NULL;
    gb->by_id_cap = 0;
    gb->nodes_by_label = cbm_ht_create(CBM_SZ_32);
    gb->nodes_by_name = cbm_ht_create(CBM_SZ_256);

    gb->edges_by_source_type = cbm_ht_create(CBM_SZ_256);
    gb->edges_by_target_type = cbm_ht_create(CBM_SZ_256);
    gb->edges_by_type = cbm_ht_create(CBM_SZ_32);

    gb->intern_pool = cbm_ht_create(CBM_SZ_1K);

    return gb;
}

cbm_gbuf_t *cbm_gbuf_new_shared_ids(const char *project, const char *root_path,
                                    std::atomic<int64_t> *id_source) {
    cbm_gbuf_t *gb = cbm_gbuf_new(project, root_path);
    if (gb && id_source) {
        gb->shared_ids = id_source;
    }
    return gb;
}

cbm_gbuf_t *cbm_gbuf_new_worker(const char *project, const char *root_path,
                                std::atomic<int64_t> *id_source) {
    cbm_gbuf_t *gb = cbm_gbuf_new_shared_ids(project, root_path, id_source);
    if (!gb) {
        return NULL;
    }
    /* A worker buffer is appended to and merged; it is never asked by label,
     * name or edge type, and never by id (every cbm_gbuf_find_by_id caller
     * runs on the main buffer). Its secondary indexes are pure cost: on a
     * kernel-sized repo the index class peaked at 7.1 GB during resolve
     * against 2.5 GB live in the main buffer, the difference being the
     * workers' throwaway indexes, and the dense id array alone stepped 1 GB
     * at once when the shared counter crossed a power of two (upstream,
     * 2026-09-14). node_by_qn and edge_by_key stay: upsert and dedup need
     * them. cbm_gbuf_merge rebuilds every dropped index in the main buffer. */
    cbm_ht_free(gb->nodes_by_label);
    cbm_ht_free(gb->nodes_by_name);
    cbm_ht_free(gb->edges_by_source_type);
    cbm_ht_free(gb->edges_by_target_type);
    cbm_ht_free(gb->edges_by_type);
    gb->nodes_by_label = NULL;
    gb->nodes_by_name = NULL;
    gb->edges_by_source_type = NULL;
    gb->edges_by_target_type = NULL;
    gb->edges_by_type = NULL;
    free(gb->by_id);
    gb->by_id = NULL;
    gb->by_id_cap = 0;
    gb->by_id_off = true;
    return gb;
}

void cbm_gbuf_free(cbm_gbuf_t *gb) {
    if (!gb) {
        return;
    }

    /* Free each individually-allocated node */
    for (int i = 0; i < gb->nodes.count; i++) {
        cbm_gbuf_node_t *n = gb->nodes.items[i];
        free_node_strings(n);
        free(n);
    }
    cbm_da_free(&gb->nodes);

    /* Free each individually-allocated edge */
    for (int i = 0; i < gb->edges.count; i++) {
        cbm_gbuf_edge_t *e = gb->edges.items[i];
        free_edge_strings(e);
        free(e);
    }
    cbm_da_free(&gb->edges);

    /* Free hash tables — may be NULL if already released by dump_to_sqlite */
    if (gb->node_by_qn) {
        cbm_ht_free(gb->node_by_qn);
    }
    free(gb->by_id);
    if (gb->nodes_by_label) {
        cbm_ht_foreach(gb->nodes_by_label, free_node_array, NULL);
        cbm_ht_free(gb->nodes_by_label);
    }
    if (gb->nodes_by_name) {
        cbm_ht_foreach(gb->nodes_by_name, free_node_array, NULL);
        cbm_ht_free(gb->nodes_by_name);
    }
    edge_key_map_free(&gb->edge_by_key);
    if (gb->edges_by_source_type) {
        cbm_ht_foreach(gb->edges_by_source_type, free_edge_array, NULL);
        cbm_ht_free(gb->edges_by_source_type);
    }
    if (gb->edges_by_target_type) {
        cbm_ht_foreach(gb->edges_by_target_type, free_edge_array, NULL);
        cbm_ht_free(gb->edges_by_target_type);
    }
    if (gb->edges_by_type) {
        cbm_ht_foreach(gb->edges_by_type, free_edge_array, NULL);
        cbm_ht_free(gb->edges_by_type);
    }

    /* Free vector storage */
    for (int i = 0; i < gb->dump_vector_count; i++) {
        free((void *)gb->dump_vectors[i].vector);
    }
    free(gb->dump_vectors);

    /* Free token vector storage */
    for (int i = 0; i < gb->dump_token_vec_count; i++) {
        free((void *)gb->dump_token_vecs[i].token);
        free((void *)gb->dump_token_vecs[i].vector);
    }
    free(gb->dump_token_vecs);

    /* Free interned strings (node label/file_path, edge type) — pool owns one
     * copy each (key == value), freed exactly once via free_key_only. Done after
     * nodes/edges since they borrowed these pointers. */
    if (gb->intern_pool) {
        cbm_ht_foreach(gb->intern_pool, free_key_only, NULL);
        cbm_ht_free(gb->intern_pool);
    }

    free(gb->project);
    free(gb->root_path);
    free(gb);
}

/* ── Vector storage ──────────────────────────────────────────────── */

int cbm_gbuf_store_vector(cbm_gbuf_t *gb, int64_t node_id, const uint8_t *vector, int vector_len) {
    if (!gb || !vector || vector_len <= 0) {
        return GB_ERR;
    }
    enum { VEC_INIT_CAP = 1024, VEC_GROW = 2 };
    if (gb->dump_vector_count >= gb->dump_vector_cap) {
        int new_cap =
            gb->dump_vector_cap < VEC_INIT_CAP ? VEC_INIT_CAP : gb->dump_vector_cap * VEC_GROW;
        CBMDumpVector *grown =
            (CBMDumpVector *)realloc(gb->dump_vectors, (size_t)new_cap * sizeof(CBMDumpVector));
        if (!grown) {
            return GB_ERR;
        }
        gb->dump_vectors = grown;
        gb->dump_vector_cap = new_cap;
    }
    /* Copy vector data */
    uint8_t *vec_copy = (uint8_t *)malloc((size_t)vector_len);
    if (!vec_copy) {
        return GB_ERR;
    }
    memcpy(vec_copy, vector, (size_t)vector_len);

    gb->dump_vectors[gb->dump_vector_count++] = (CBMDumpVector){
        .node_id = node_id,
        .project = gb->project, /* borrowed — valid until gbuf_free */
        .vector = vec_copy,
        .vector_len = vector_len,
    };
    return 0;
}

int cbm_gbuf_store_token_vector(cbm_gbuf_t *gb, const char *token, const uint8_t *vector,
                                int vector_len, float idf) {
    if (!gb || !token || !vector || vector_len <= 0) {
        return GB_ERR;
    }
    enum { TV_INIT_CAP = 256, TV_GROW = 2 };
    if (gb->dump_token_vec_count >= gb->dump_token_vec_cap) {
        int new_cap =
            gb->dump_token_vec_cap < TV_INIT_CAP ? TV_INIT_CAP : gb->dump_token_vec_cap * TV_GROW;
        CBMDumpTokenVec *grown = (CBMDumpTokenVec *)realloc(
            gb->dump_token_vecs, (size_t)new_cap * sizeof(CBMDumpTokenVec));
        if (!grown) {
            return GB_ERR;
        }
        gb->dump_token_vecs = grown;
        gb->dump_token_vec_cap = new_cap;
    }
    uint8_t *vec_copy = (uint8_t *)malloc((size_t)vector_len);
    if (!vec_copy) {
        return GB_ERR;
    }
    memcpy(vec_copy, vector, (size_t)vector_len);

    int idx = gb->dump_token_vec_count;
    gb->dump_token_vecs[idx] = (CBMDumpTokenVec){
        .id = idx + SKIP_ONE, /* 1-based sequential ID */
        .project = gb->project,
        .token = strdup(token),
        .vector = vec_copy,
        .vector_len = vector_len,
        .idf = idf,
    };
    gb->dump_token_vec_count++;
    return 0;
}

/* ── ID accessors ────────────────────────────────────────────────── */

int64_t cbm_gbuf_next_id(const cbm_gbuf_t *gb) {
    if (!gb) {
        return SKIP_ONE;
    }
    if (gb->shared_ids) {
        return atomic_load(gb->shared_ids);
    }
    return gb->next_id;
}

void cbm_gbuf_set_next_id(cbm_gbuf_t *gb, int64_t next_id) {
    if (!gb) {
        return;
    }
    gb->next_id = next_id;
}

void cbm_gbuf_raise_next_id(cbm_gbuf_t *gb, int64_t next_id) {
    if (gb && next_id > gb->next_id) {
        gb->next_id = next_id;
    }
}

static int gb_id_cmp(const void *a, const void *b) {
    int64_t x = *(const int64_t *)a;
    int64_t y = *(const int64_t *)b;
    return (x > y) - (x < y);
}

int cbm_gbuf_duplicate_edge_ids(const cbm_gbuf_t *gb) {
    if (!gb || gb->edges.count < PAIR_LEN) {
        return 0;
    }
    int n = gb->edges.count;
    auto *ids = static_cast<int64_t *>(malloc((size_t)n * sizeof(int64_t)));
    if (!ids) {
        return CBM_NOT_FOUND;
    }
    for (int i = 0; i < n; i++) {
        ids[i] = gb->edges.items[i]->id;
    }
    qsort(ids, (size_t)n, sizeof(*ids), gb_id_cmp);
    int dups = 0;
    for (int i = 1; i < n; i++) {
        dups += ids[i] == ids[i - SKIP_ONE];
    }
    free(ids);
    return dups;
}

/* ── Node operations ─────────────────────────────────────────────── */

/* Canonical winner for a qualified-name collision, as a pure function of the
 * two candidates: > 0 keeps `existing`, <= 0 lets the arrival through.
 *
 * Distinct source entities can share a QN (C: a struct, a function and a macro
 * with one name), and the same entity can be re-upserted with fresh content.
 * Letting the LAST arrival win made the survivor depend on worker merge order,
 * so the node set flickered run to run and every order-sensitive consumer
 * inherited it. The order here is smallest file_path, then LARGEST start_line,
 * then largest name, then largest label, then the RICHER property blob
 * (longer, ties broken lexicographically). A mixed-direction composite is
 * still a total order, so the pick is commutative and scheduling-free.
 * Line-descending within a file keeps the classic upsert contract — a later
 * definition in the same file (macro redefinition, a refresh of the same
 * entity with new content) replaces the earlier one, deterministically,
 * because intra-file arrival order is fixed. The property tie-break settles
 * the case where two passes reach the same synthetic node from different
 * angles (a Route found both as a handler registration and as a URL argument):
 * everything else about them is identical, so without it the merge order chose
 * the blob. A full tie is the same entity re-upserted → refresh in place.
 * Kind-disambiguated QNs (the real cure) remain a follow-up. */
/* First key of the canonical same-QN collision order: how strong a claim the
 * entity has on a qualified name. A macro is the weakest: when a "Macro" and
 * a definition share a QN, the definition, which carries the body, the
 * signature and every edge, owns it whichever comes first.
 *
 * C-preprocessor macros no longer get here: their QN carries its own
 * namespace (`...#macro`, CBM_MACRO_QN_SUFFIX) and cannot equal a definition's.
 * What is left is any other grammar that labels a def "Macro" under a plain
 * QN next to a same-named definition in one module. */
static int gb_qn_claim_rank(const char *label) {
    return (label && strcmp(label, "Macro") == 0) ? 0 : 1;
}

static int node_collision_cmp(const cbm_gbuf_node_t *existing, const char *label, const char *name,
                              const char *file_path, int start_line, const char *properties_json) {
    /* Ahead of everything below, a definition beats a macro (gb_qn_claim_rank). */
    int c = gb_qn_claim_rank(existing->label) - gb_qn_claim_rank(label);
    if (c != 0) {
        return c;
    }
    c = strcmp(file_path ? file_path : "", existing->file_path ? existing->file_path : "");
    if (c == 0) {
        c = existing->start_line - start_line;
    }
    if (c == 0) {
        c = strcmp(existing->name ? existing->name : "", name ? name : "");
    }
    if (c == 0) {
        c = strcmp(existing->label ? existing->label : "", label ? label : "");
    }
    if (c == 0) {
        const char *ep = existing->properties_json ? existing->properties_json : "";
        const char *np = properties_json ? properties_json : "";
        size_t el = strlen(ep);
        size_t np_len = strlen(np);
        c = (el != np_len) ? (el > np_len ? 1 : -1) : strcmp(ep, np);
    }
    return c;
}

int64_t cbm_gbuf_upsert_node(cbm_gbuf_t *gb, const char *label, const char *name,
                             const char *qualified_name, const char *file_path, int start_line,
                             int end_line, const char *properties_json) {
    if (!gb || !qualified_name) {
        return 0;
    }

    /* Check if node already exists */
    cbm_gbuf_node_t *existing = (cbm_gbuf_node_t *)cbm_ht_get(gb->node_by_qn, qualified_name);
    if (existing) {
        /* Don't let a per-file "Module" def touch a structural directory node
         * ("Project" root or "Folder"). In a directory-based-module language
         * (Go/Java) a file's module_qn equals its directory QN: a root file →
         * the project name (== the "Project" node's QN); a file in pkg/ →
         * proj.pkg (== the "pkg/" Folder node's QN). Its always-emitted Module
         * def collides here; the directory node is the package/module container
         * and must keep its structural label AND its own name/file_path/range.
         * Updating those in place set the shared node's file_path to whichever
         * same-package file happened to be processed LAST (worker-order
         * dependent) — the nondeterministic file attribution behind #787 — and
         * left the Folder node exposed to delete-nodes-by-file on incremental
         * reindex of that file. Skip the update entirely. (Both the sequential
         * upsert and the parallel local-gbuf merge route through this function.) */
        if (existing->label && label && strcmp(label, "Module") == 0 &&
            (strcmp(existing->label, "Project") == 0 || strcmp(existing->label, "Folder") == 0)) {
            return existing->id;
        }
        /* Same-QN arrival: see node_collision_cmp for the canonical rule. */
        int c = node_collision_cmp(existing, label, name, file_path, start_line, properties_json);
        if (c > 0) {
            return existing->id; /* existing entity is the canonical winner */
        }
        /* Update in-place. name/properties are strdup'd BEFORE freeing old ones
         * (callers may pass existing->name as an argument). label/file_path are
         * interned: gb_intern returns a stable pool pointer (idempotent even when
         * label == existing->label), so the old value is replaced, never freed.
         * When the surviving label/name changes, keep the secondary indexes
         * consistent (the old code left the node listed under its ORIGINAL
         * label/name — cbm_gbuf_find_by_label/name then missed or mis-listed it,
         * which is how the flickering Function set reached the semantic pass). */
        char *new_name = heap_strdup(name);
        char *new_props = properties_json ? heap_strdup(properties_json) : NULL;
        const char *new_label_interned = gb_intern(gb, label);
        bool label_changed = !existing->label || !new_label_interned ||
                             strcmp(existing->label, new_label_interned) != 0;
        bool name_changed = !existing->name || !new_name || strcmp(existing->name, new_name) != 0;
        if (label_changed) {
            remove_node_from_ptr_array(
                (node_ptr_array_t *)cbm_ht_get(gb->nodes_by_label,
                                               existing->label ? existing->label : ""),
                existing->id);
        }
        if (name_changed) {
            remove_node_from_ptr_array((node_ptr_array_t *)cbm_ht_get(
                                           gb->nodes_by_name, existing->name ? existing->name : ""),
                                       existing->id);
        }
        existing->label = (char *)new_label_interned;
        free(existing->name);
        existing->name = new_name;
        existing->file_path = (char *)gb_intern(gb, file_path);
        existing->start_line = start_line;
        existing->end_line = end_line;
        if (new_props) {
            free(existing->properties_json);
            existing->properties_json = new_props;
        }
        if (label_changed) {
            node_array_push(get_or_create_node_array(gb->nodes_by_label,
                                                     existing->label ? existing->label : ""),
                            existing);
        }
        if (name_changed) {
            node_array_push(
                get_or_create_node_array(gb->nodes_by_name, existing->name ? existing->name : ""),
                existing);
        }
        return existing->id;
    }

    /* Heap-allocate a new node (pointer stays stable across array growth) */
    cbm_gbuf_node_t *node = (cbm_gbuf_node_t *)calloc(CBM_ALLOC_ONE, sizeof(cbm_gbuf_node_t));
    if (!node) {
        return 0;
    }

    int64_t id = alloc_next_id(gb);
    node->id = id;
    node->label = (char *)gb_intern(gb, label);
    node->name = heap_strdup(name);
    node->qualified_name = heap_strdup(qualified_name);
    node->file_path = (char *)gb_intern(gb, file_path);
    node->start_line = start_line;
    node->end_line = end_line;
    node->properties_json = heap_strdup(properties_json);

    /* Store pointer in array and register in all indexes */
    cbm_da_push(&gb->nodes, node);
    register_node_in_indexes(gb, node);

    return id;
}

int cbm_gbuf_node_set_properties_json(cbm_gbuf_node_t *node, const char *json) {
    if (!node || !json) {
        return CBM_NOT_FOUND;
    }
    char *copy = strdup(json);
    if (!copy) {
        return CBM_NOT_FOUND;
    }
    free(node->properties_json);
    node->properties_json = copy;
    return 0;
}

const cbm_gbuf_node_t *cbm_gbuf_find_by_qn(const cbm_gbuf_t *gb, const char *qn) {
    if (!gb || !qn) {
        return NULL;
    }
    return (const cbm_gbuf_node_t *)cbm_ht_get(gb->node_by_qn, qn);
}

const cbm_gbuf_node_t *cbm_gbuf_find_by_id(const cbm_gbuf_t *gb, int64_t id) {
    if (!gb || !gb->by_id || id < 0 || id >= gb->by_id_cap) {
        return NULL;
    }
    return gb->by_id[id];
}

int cbm_gbuf_find_by_label(const cbm_gbuf_t *gb, const char *label, const cbm_gbuf_node_t ***out,
                           int *count) {
    if (!gb || !out || !count) {
        return CBM_NOT_FOUND;
    }
    node_ptr_array_t *arr = (node_ptr_array_t *)cbm_ht_get(gb->nodes_by_label, label ? label : "");
    if (arr && arr->count > 0) {
        *out = arr->items;
        *count = arr->count;
    } else {
        *out = NULL;
        *count = 0;
    }
    return 0;
}

int cbm_gbuf_find_by_name(const cbm_gbuf_t *gb, const char *name, const cbm_gbuf_node_t ***out,
                          int *count) {
    if (!gb || !out || !count) {
        return CBM_NOT_FOUND;
    }
    node_ptr_array_t *arr = (node_ptr_array_t *)cbm_ht_get(gb->nodes_by_name, name ? name : "");
    if (arr && arr->count > 0) {
        *out = arr->items;
        *count = arr->count;
    } else {
        *out = NULL;
        *count = 0;
    }
    return 0;
}

int cbm_gbuf_node_count(const cbm_gbuf_t *gb) {
    /* Use QN hash table count since it's authoritative (handles deletes) */
    return gb ? (int)cbm_ht_count(gb->node_by_qn) : 0;
}

int cbm_gbuf_delete_by_label(cbm_gbuf_t *gb, const char *label) {
    if (!gb || !label) {
        return CBM_NOT_FOUND;
    }

    node_ptr_array_t *arr = (node_ptr_array_t *)cbm_ht_get(gb->nodes_by_label, label);
    if (!arr || arr->count == 0) {
        return 0;
    }

    for (int i = 0; i < arr->count; i++) {
        const cbm_gbuf_node_t *n = arr->items[i];

        /* Remove from primary indexes */
        cbm_ht_delete(gb->node_by_qn, n->qualified_name);
        if (n->id >= 0 && n->id < gb->by_id_cap) {
            gb->by_id[n->id] = NULL;
        }
    }

    /* Clear the label array */
    cbm_da_clear(arr);

    /* Cascade-delete edges referencing deleted nodes */
    cbm_gbuf_delete_edges_if(gb, edge_lost_endpoint, gb);
    return 0;
}

int cbm_gbuf_delete_nodes_if(cbm_gbuf_t *gb, cbm_gbuf_node_pred_fn drop, void *userdata) {
    if (!gb || !drop) {
        return 0;
    }
    std::vector<node_ptr_array_t *> touched;
    int deleted_count = 0;
    for (int i = 0; i < gb->nodes.count; i++) {
        cbm_gbuf_node_t *n = gb->nodes.items[i];
        if (!n->qualified_name || !cbm_ht_get(gb->node_by_qn, n->qualified_name) ||
            !drop(n, userdata)) {
            continue;
        }
        touched.push_back((node_ptr_array_t *)cbm_ht_get(gb->nodes_by_label, n->label));
        touched.push_back((node_ptr_array_t *)cbm_ht_get(gb->nodes_by_name, n->name));

        /* Remove from primary indexes */
        cbm_ht_delete(gb->node_by_qn, n->qualified_name);
        if (n->id >= 0 && n->id < gb->by_id_cap) {
            gb->by_id[n->id] = NULL;
        }

        /* NULL out QN so dump's liveness check (cbm_ht_get by QN) fails
         * even if a new node with the same QN is inserted later via merge. */
        free(n->qualified_name);
        n->qualified_name = NULL;
        deleted_count++;
    }
    if (deleted_count == 0) {
        return 0;
    }
    compact_touched_buckets(touched);
    /* Cascade-delete edges referencing deleted nodes */
    cbm_gbuf_delete_edges_if(gb, edge_lost_endpoint, gb);
    return deleted_count;
}

static bool node_file_listed(const cbm_gbuf_node_t *n, void *userdata) {
    return n->file_path && cbm_ht_get((const CBMHashTable *)userdata, n->file_path);
}

int cbm_gbuf_delete_by_files(cbm_gbuf_t *gb, const char *const *file_paths, int count) {
    if (!gb || (!file_paths && count > 0) || count < 0) {
        return CBM_NOT_FOUND;
    }
    CBMHashTable *paths = cbm_ht_create((uint32_t)count * PAIR_LEN + CBM_SZ_32);
    if (!paths) {
        return CBM_NOT_FOUND;
    }
    for (int i = 0; i < count; i++) {
        if (file_paths[i]) {
            cbm_ht_set(paths, file_paths[i], intptr_to_ptr(SKIP_ONE)); /* key borrowed */
        }
    }
    int deleted_count = cbm_gbuf_delete_nodes_if(gb, node_file_listed, paths);
    cbm_ht_free(paths);
    return deleted_count;
}

int cbm_gbuf_delete_by_file(cbm_gbuf_t *gb, const char *file_path) {
    return file_path ? cbm_gbuf_delete_by_files(gb, &file_path, SKIP_ONE) : CBM_NOT_FOUND;
}

int cbm_gbuf_load_from_db(cbm_gbuf_t *gb, const char *db_path, const char *project) {
    if (!gb || !db_path || !project) {
        return CBM_NOT_FOUND;
    }

    cbm_store_t *store = cbm_store_open_path(db_path);
    if (!store) {
        return CBM_NOT_FOUND;
    }

    sqlite3 *db = cbm_store_get_db(store);
    if (!db) {
        cbm_store_close(store);
        return CBM_NOT_FOUND;
    }

    /* First pass: find max node ID for mapping array */
    sqlite3_stmt *stmt = NULL;
    if (sqlite3_prepare_v2(db, "SELECT MAX(id) FROM nodes WHERE project = ?", CBM_NOT_FOUND, &stmt,
                           NULL) != SQLITE_OK) {
        cbm_store_close(store);
        return CBM_NOT_FOUND;
    }
    sqlite3_bind_text(stmt, SKIP_ONE, project, CBM_NOT_FOUND, SQLITE_STATIC);
    int64_t max_old_id = 0;
    if (sqlite3_step(stmt) == SQLITE_ROW) {
        max_old_id = sqlite3_column_int64(stmt, 0);
    }
    sqlite3_finalize(stmt);

    int64_t *old_to_new = (int64_t *)calloc((size_t)(max_old_id + SKIP_ONE), sizeof(int64_t));
    if (!old_to_new) {
        cbm_store_close(store);
        return CBM_NOT_FOUND;
    }

    /* Load all nodes */
    if (sqlite3_prepare_v2(
            db,
            "SELECT id, label, name, qualified_name, file_path, start_line, end_line, properties "
            "FROM nodes WHERE project = ? ORDER BY id",
            CBM_NOT_FOUND, &stmt, NULL) != SQLITE_OK) {
        free(old_to_new);
        cbm_store_close(store);
        return CBM_NOT_FOUND;
    }
    sqlite3_bind_text(stmt, SKIP_ONE, project, CBM_NOT_FOUND, SQLITE_STATIC);

    while (sqlite3_step(stmt) == SQLITE_ROW) {
        int64_t old_id = sqlite3_column_int64(stmt, 0);
        const char *label = (const char *)sqlite3_column_text(stmt, SKIP_ONE);
        const char *name = (const char *)sqlite3_column_text(stmt, GB_COL_2);
        const char *qn = (const char *)sqlite3_column_text(stmt, GB_COL_3);
        const char *fp = (const char *)sqlite3_column_text(stmt, GB_COL_4);
        int sl = sqlite3_column_int(stmt, GB_COL_5);
        int el = sqlite3_column_int(stmt, GB_COL_6);
        const char *props = (const char *)sqlite3_column_text(stmt, GB_COL_7);

        int64_t new_id = cbm_gbuf_upsert_node(gb, label, name, qn, fp, sl, el, props);
        if (new_id > 0 && old_id <= max_old_id) {
            old_to_new[old_id] = new_id;
        }
    }
    sqlite3_finalize(stmt);

    /* Load all edges, remap IDs */
    if (sqlite3_prepare_v2(db,
                           "SELECT source_id, target_id, type, properties "
                           "FROM edges WHERE project = ?",
                           CBM_NOT_FOUND, &stmt, NULL) != SQLITE_OK) {
        free(old_to_new);
        cbm_store_close(store);
        return CBM_NOT_FOUND;
    }
    sqlite3_bind_text(stmt, SKIP_ONE, project, CBM_NOT_FOUND, SQLITE_STATIC);

    while (sqlite3_step(stmt) == SQLITE_ROW) {
        int64_t old_src = sqlite3_column_int64(stmt, 0);
        int64_t old_tgt = sqlite3_column_int64(stmt, SKIP_ONE);
        const char *type = (const char *)sqlite3_column_text(stmt, GB_COL_2);
        const char *props = (const char *)sqlite3_column_text(stmt, GB_COL_3);

        int64_t new_src = (old_src <= max_old_id) ? old_to_new[old_src] : 0;
        int64_t new_tgt = (old_tgt <= max_old_id) ? old_to_new[old_tgt] : 0;
        if (new_src > 0 && new_tgt > 0) {
            cbm_gbuf_insert_edge(gb, new_src, new_tgt, type, props);
        }
    }
    sqlite3_finalize(stmt);

    free(old_to_new);
    cbm_store_close(store);
    return 0;
}

/* ── Memory accounting (diagnostics) ─────────────────────────────── */

/* malloc bookkeeping per allocation, so a table of 4.7M short strings does not
 * report as if only its bytes were resident. mimalloc rounds small requests up
 * to a size class; 16 bytes is a deliberate under-estimate of that. */
enum { GB_MALLOC_OVERHEAD = 16 };

static size_t gb_str_bytes(const char *s) {
    return s ? strlen(s) + 1 + GB_MALLOC_OVERHEAD : 0;
}

static void mem_count_node_array(const char *key, void *value, void *ud) {
    (void)key;
    size_t *acc = (size_t *)ud;
    const node_ptr_array_t *arr = (const node_ptr_array_t *)value;
    if (arr) {
        *acc += (size_t)arr->cap * sizeof(*arr->items) + GB_MALLOC_OVERHEAD;
    }
}

static void mem_count_edge_array(const char *key, void *value, void *ud) {
    (void)key;
    size_t *acc = (size_t *)ud;
    const edge_ptr_array_t *arr = (const edge_ptr_array_t *)value;
    if (arr) {
        /* + the strdup'd composite key the table borrows. */
        *acc +=
            (size_t)arr->cap * sizeof(*arr->items) + gb_str_bytes(key) + (2 * GB_MALLOC_OVERHEAD);
    }
}

static void mem_count_intern(const char *key, void *value, void *ud) {
    (void)value;
    size_t *acc = (size_t *)ud;
    *acc += gb_str_bytes(key);
}

void cbm_gbuf_mem_stats(const cbm_gbuf_t *gb, cbm_gbuf_mem_t *out) {
    if (!out) {
        return;
    }
    memset(out, 0, sizeof(*out));
    if (!gb) {
        return;
    }

    out->nodes = (long)cbm_ht_count(gb->node_by_qn);
    out->edges = gb->edges.count;

    out->node_structs = ((size_t)gb->nodes.count * (sizeof(cbm_gbuf_node_t) + GB_MALLOC_OVERHEAD)) +
                        ((size_t)gb->nodes.cap * sizeof(*gb->nodes.items));
    for (int i = 0; i < gb->nodes.count; i++) {
        const cbm_gbuf_node_t *n = gb->nodes.items[i];
        /* label and file_path point into the intern pool — counted there. */
        out->node_strings += gb_str_bytes(n->name) + gb_str_bytes(n->qualified_name) +
                             gb_str_bytes(n->properties_json);
    }

    out->edge_structs = ((size_t)gb->edges.count * (sizeof(cbm_gbuf_edge_t) + GB_MALLOC_OVERHEAD)) +
                        ((size_t)gb->edges.cap * sizeof(*gb->edges.items));
    for (int i = 0; i < gb->edges.count; i++) {
        out->edge_strings += gb_str_bytes(gb->edges.items[i]->properties_json);
    }

    cbm_ht_foreach(gb->intern_pool, mem_count_intern, &out->intern_pool);
    out->intern_pool += cbm_ht_memory_bytes(gb->intern_pool);

    size_t idx = cbm_ht_memory_bytes(gb->node_by_qn) + cbm_ht_memory_bytes(gb->nodes_by_label) +
                 cbm_ht_memory_bytes(gb->nodes_by_name) +
                 (gb->edge_by_key.cap * sizeof(*gb->edge_by_key.slots)) +
                 cbm_ht_memory_bytes(gb->edges_by_source_type) +
                 cbm_ht_memory_bytes(gb->edges_by_target_type) +
                 cbm_ht_memory_bytes(gb->edges_by_type);
    idx += (size_t)gb->by_id_cap * sizeof(*gb->by_id);
    cbm_ht_foreach(gb->nodes_by_label, mem_count_node_array, &idx);
    cbm_ht_foreach(gb->nodes_by_name, mem_count_node_array, &idx);
    cbm_ht_foreach(gb->edges_by_source_type, mem_count_edge_array, &idx);
    cbm_ht_foreach(gb->edges_by_target_type, mem_count_edge_array, &idx);
    cbm_ht_foreach(gb->edges_by_type, mem_count_edge_array, &idx);
    out->indexes = idx;

    out->vectors = ((size_t)gb->dump_vector_cap * sizeof(*gb->dump_vectors)) +
                   ((size_t)gb->dump_token_vec_cap * sizeof(*gb->dump_token_vecs));
    for (int i = 0; i < gb->dump_vector_count; i++) {
        out->vectors += (size_t)gb->dump_vectors[i].vector_len + GB_MALLOC_OVERHEAD;
    }
    for (int i = 0; i < gb->dump_token_vec_count; i++) {
        out->vectors += (size_t)gb->dump_token_vecs[i].vector_len + GB_MALLOC_OVERHEAD +
                        gb_str_bytes(gb->dump_token_vecs[i].token);
    }
}

/* ── Canonical ordering ──────────────────────────────────────────── */

/* Total order over nodes that reads only node CONTENT. qualified_name is the
 * primary key (unique among live nodes), so the remaining fields only break
 * ties between a live node and a stale same-QN entry left in the array by a
 * delete. */
/* strcmp with NULL read as "". */
static int gb_strcmp_nullable(const char *a, const char *b) {
    return strcmp(a ? a : "", b ? b : "");
}

static int node_canon_cmp(const cbm_gbuf_node_t *a, const cbm_gbuf_node_t *b) {
    int by_qn = gb_strcmp_nullable(a->qualified_name, b->qualified_name);
    if (by_qn != 0) {
        return by_qn;
    }
    int by_file = gb_strcmp_nullable(a->file_path, b->file_path);
    if (by_file != 0) {
        return by_file;
    }
    if (a->start_line != b->start_line) {
        return a->start_line < b->start_line ? -1 : 1;
    }
    int by_label = gb_strcmp_nullable(a->label, b->label);
    if (by_label != 0) {
        return by_label;
    }
    return gb_strcmp_nullable(a->name, b->name);
}

/* Node rank table: temp node id → position in the canonically sorted node
 * array. Lets the edge comparator order endpoints by node CONTENT at the cost
 * of one array index, instead of two strcmps on the endpoint QNs. */
typedef struct {
    const int32_t *rank;
    int64_t cap;
} canon_rank_t;

enum { GB_RANK_UNKNOWN = INT32_MAX };

static int32_t canon_rank_of(const canon_rank_t *r, int64_t id) {
    return (id >= 0 && id < r->cap) ? r->rank[id] : (int32_t)GB_RANK_UNKNOWN;
}

/* Total order over edges: endpoints by canonical node rank, then type, then
 * the property blob. Edges whose endpoints are not live nodes (dropped at
 * dump time) fall back to their temp ids, which is enough to keep the sort a
 * strict weak ordering. */
static int edge_canon_cmp(const canon_rank_t *r, const cbm_gbuf_edge_t *a,
                          const cbm_gbuf_edge_t *b) {
    int32_t sa = canon_rank_of(r, a->source_id);
    int32_t sb = canon_rank_of(r, b->source_id);
    if (sa != sb) {
        return sa < sb ? -1 : 1;
    }
    int32_t ta = canon_rank_of(r, a->target_id);
    int32_t tb = canon_rank_of(r, b->target_id);
    if (ta != tb) {
        return ta < tb ? -1 : 1;
    }
    const int by_type = strcmp(a->type ? a->type : "", b->type ? b->type : "");
    if (by_type != 0) {
        return by_type;
    }
    const int by_properties = strcmp(a->properties_json ? a->properties_json : "",
                                     b->properties_json ? b->properties_json : "");
    if (by_properties != 0) {
        return by_properties;
    }
    if (a->source_id != b->source_id) {
        return a->source_id < b->source_id ? -1 : 1;
    }
    if (a->target_id != b->target_id) {
        return a->target_id < b->target_id ? -1 : 1;
    }
    return 0;
}

static void canon_sort_node_array(const char *key, void *value, void *ud) {
    (void)key;
    (void)ud;
    node_ptr_array_t *arr = (node_ptr_array_t *)value;
    if (arr && arr->count > 1) {
        std::sort(arr->items, arr->items + arr->count,
                  [](const cbm_gbuf_node_t *a, const cbm_gbuf_node_t *b) {
                      return node_canon_cmp(a, b) < 0;
                  });
    }
}

static void canon_sort_edge_array(const char *key, void *value, void *ud) {
    (void)key;
    const canon_rank_t *r = (const canon_rank_t *)ud;
    edge_ptr_array_t *arr = (edge_ptr_array_t *)value;
    if (arr && arr->count > 1) {
        std::sort(arr->items, arr->items + arr->count,
                  [r](const cbm_gbuf_edge_t *a, const cbm_gbuf_edge_t *b) {
                      return edge_canon_cmp(r, a, b) < 0;
                  });
    }
}

/* `include_indexes` sorts the per-label / per-name / per-key lookup lists as
 * well as the node and edge arrays. The dump passes false: it reads only the
 * two arrays and releases every index a moment later, and at kernel scale
 * sorting the index lists costs more than the arrays themselves. */
static void gbuf_canonicalize_ex(cbm_gbuf_t *gb, bool include_indexes) {
    if (!gb) {
        return;
    }
    CBM_PROF_START(t_canon);

    if (gb->nodes.count > 1) {
        std::sort(gb->nodes.items, gb->nodes.items + gb->nodes.count,
                  [](const cbm_gbuf_node_t *a, const cbm_gbuf_node_t *b) {
                      return node_canon_cmp(a, b) < 0;
                  });
    }

    /* Rank table over the freshly sorted node array. Sized by the id space
     * (ids are shared with edges, so it is sparse); freed before returning. */
    canon_rank_t ranks = {NULL, 0};
    int64_t cap = gb->next_id > 0 ? gb->next_id : 0;
    int32_t *rank = NULL;
    if (cap > 0 && cap <= INT32_MAX) {
        rank = (int32_t *)malloc((size_t)cap * sizeof(*rank));
    }
    if (rank) {
        for (int64_t i = 0; i < cap; i++) {
            rank[i] = (int32_t)GB_RANK_UNKNOWN;
        }
        for (int i = 0; i < gb->nodes.count; i++) {
            int64_t id = gb->nodes.items[i]->id;
            if (id >= 0 && id < cap) {
                rank[id] = i;
            }
        }
        ranks.rank = rank;
        ranks.cap = cap;
    }

    if (include_indexes) {
        cbm_ht_foreach(gb->nodes_by_label, canon_sort_node_array, NULL);
        cbm_ht_foreach(gb->nodes_by_name, canon_sort_node_array, NULL);
    }

    if (gb->edges.count > 1) {
        std::sort(gb->edges.items, gb->edges.items + gb->edges.count,
                  [&ranks](const cbm_gbuf_edge_t *a, const cbm_gbuf_edge_t *b) {
                      return edge_canon_cmp(&ranks, a, b) < 0;
                  });
    }
    if (include_indexes) {
        cbm_ht_foreach(gb->edges_by_source_type, canon_sort_edge_array, &ranks);
        cbm_ht_foreach(gb->edges_by_target_type, canon_sort_edge_array, &ranks);
        cbm_ht_foreach(gb->edges_by_type, canon_sort_edge_array, &ranks);
    }

    free(rank);
    CBM_PROF_END_N("gbuf", include_indexes ? "canonicalize" : "canonicalize_arrays", t_canon,
                   gb->nodes.count + gb->edges.count);
}

void cbm_gbuf_canonicalize(cbm_gbuf_t *gb) {
    gbuf_canonicalize_ex(gb, true);
}

void cbm_gbuf_foreach_node(const cbm_gbuf_t *gb, cbm_gbuf_node_visitor_fn fn, void *userdata) {
    if (!gb || !fn) {
        return;
    }
    for (int i = 0; i < gb->nodes.count; i++) {
        const cbm_gbuf_node_t *n = gb->nodes.items[i];
        if (n->qualified_name && cbm_ht_get(gb->node_by_qn, n->qualified_name)) {
            fn(n, userdata);
        }
    }
}

void cbm_gbuf_foreach_edge(const cbm_gbuf_t *gb, cbm_gbuf_edge_visitor_fn fn, void *userdata) {
    if (!gb || !fn) {
        return;
    }
    for (int i = 0; i < gb->edges.count; i++) {
        fn(gb->edges.items[i], userdata);
    }
}

/* ── Edge operations ─────────────────────────────────────────────── */

/* Read "confidence":<double> out of an edge property blob. Absent/unparseable
 * reads as -1 so any edge that carries a confidence outranks one that does
 * not. */
static double edge_props_confidence(const char *props_json) {
    if (!props_json) {
        return CBM_EDGE_CONF_ABSENT;
    }
    static const char conf_key[] = "\"confidence\":";
    const char *p = strstr(props_json, conf_key);
    if (!p) {
        return CBM_EDGE_CONF_ABSENT;
    }
    /* strtod answers 0.0 for text it cannot read, and 0.0 is a real
     * confidence that beats CBM_EDGE_CONF_ABSENT. So a blob carrying
     * "confidence":null used to outrank a clean blob that carries no
     * confidence at all, and displace it. Ask strtod where it stopped: an
     * end pointer that never moved means it read nothing. */
    const char *value = p + sizeof(conf_key) - SKIP_ONE;
    char *end = NULL;
    double conf = strtod(value, &end);
    if (end == value) {
        return CBM_EDGE_CONF_ABSENT;
    }
    return conf;
}

/* Read "line":<int> out of an edge property blob, -1 when absent or
 * unreadable. A "line" key inside an args string is escaped (\"line\"), so the
 * first unescaped match is the blob's own key. */
static long edge_props_line(const char *props_json) {
    static const char line_key[] = "\"line\":";
    const char *p = props_json ? strstr(props_json, line_key) : NULL;
    if (!p) {
        return CBM_NOT_FOUND;
    }
    const char *value = p + sizeof(line_key) - SKIP_ONE;
    char *end = NULL;
    long line = strtol(value, &end, 10);
    if (end == value || line < 0) {
        return CBM_NOT_FOUND;
    }
    return line;
}

/* Decide whether an incoming property blob replaces the stored one on a
 * duplicate edge key.
 *
 * confidence/strategy/via are not part of the edge key (edge_key_hash keys
 * everything but IMPORTS on source:target:type alone), and the same logical
 * edge is legitimately minted by more than one strategy carrying different
 * values — LSP resolution and registry-textual matching both produce CALLS
 * edges. Per-worker edge buffers merge in worker-slot order, so any rule that
 * depends on arrival order makes the surviving attributes a function of thread
 * scheduling.
 *
 * This rule is a total order over the two candidates, hence commutative and
 * associative — the outcome is independent of arrival order:
 *   1. higher "confidence" wins, which also enforces the intended precedence
 *      that an LSP-resolved call outranks a textual match;
 *   2. for CALLS, on equal confidence, the earliest call site (smallest
 *      "line") wins, and a blob with a line beats one without. The blob also
 *      holds that site's "args". Step 3 alone compared "line":12 below
 *      "line":9 as text, and the sequential and parallel routes write "line"
 *      and "args" in a different order, so the kept site was arbitrary;
 *   3. otherwise the lexicographically greater blob wins, giving a
 *      deterministic choice between otherwise equal candidates.
 * An empty or absent incoming blob never displaces stored properties. */
static bool edge_props_should_replace(const char *type, const char *existing_json,
                                      const char *incoming_json) {
    if (!incoming_json || strcmp(incoming_json, "{}") == 0) {
        return false;
    }
    if (!existing_json || strcmp(existing_json, "{}") == 0) {
        return true;
    }
    double inc = edge_props_confidence(incoming_json);
    double cur = edge_props_confidence(existing_json);
    if (inc != cur) {
        return inc > cur;
    }
    if (strcmp(type, "CALLS") == 0) {
        long inc_line = edge_props_line(incoming_json);
        long cur_line = edge_props_line(existing_json);
        if (inc_line != cur_line) {
            if (inc_line < 0 || cur_line < 0) {
                return inc_line >= 0;
            }
            return inc_line < cur_line;
        }
    }
    return strcmp(incoming_json, existing_json) > 0;
}

/* Keep one relationship and its deterministic representative metadata, but
 * union every known call line. Remove the aggregate before choosing metadata:
 * otherwise a previously merged array changes the tie-break between workers. */
static char *merge_call_props(const char *existing, const char *incoming) {
    yyjson_doc *reads[2] = {};
    yyjson_mut_doc *copies[2] = {};
    char *base[2] = {};
    const char *inputs[2] = {existing, incoming};
    std::vector<int> lines;
    for (int i = 0; i < 2; i++) {
        const char *input = inputs[i] ? inputs[i] : "{}";
        reads[i] = yyjson_read(input, strlen(input), 0);
        yyjson_val *root = reads[i] ? yyjson_doc_get_root(reads[i]) : nullptr;
        if (!yyjson_is_obj(root)) {
            continue;
        }
        auto add_line = [&](yyjson_val *value) {
            if (yyjson_is_int(value)) {
                int64_t line = yyjson_get_sint(value);
                if (line > 0 && line < INT_MAX) {
                    lines.push_back((int)line);
                }
            }
        };
        add_line(yyjson_obj_get(root, "line"));
        yyjson_val *array = yyjson_obj_get(root, "call_lines");
        size_t index, count;
        yyjson_val *value;
        yyjson_arr_foreach(array, index, count, value) {
            add_line(value);
        }
        copies[i] = yyjson_doc_mut_copy(reads[i], nullptr);
        if (copies[i]) {
            yyjson_mut_obj_remove_str(yyjson_mut_doc_get_root(copies[i]), "call_lines");
            base[i] = yyjson_mut_write(copies[i], 0, nullptr);
        }
    }
    char *result = nullptr;
    if (base[0] && base[1]) {
        int winner = edge_props_should_replace("CALLS", base[0], base[1]) ? 1 : 0;
        std::sort(lines.begin(), lines.end());
        lines.erase(std::unique(lines.begin(), lines.end()), lines.end());
        if (!lines.empty()) {
            yyjson_mut_val *array = yyjson_mut_arr(copies[winner]);
            for (int line : lines) {
                yyjson_mut_arr_add_int(copies[winner], array, line);
            }
            yyjson_mut_obj_add_val(copies[winner], yyjson_mut_doc_get_root(copies[winner]),
                                   "call_lines", array);
        }
        result = yyjson_mut_write(copies[winner], 0, nullptr);
    }
    for (int i = 0; i < 2; i++) {
        free(base[i]);
        yyjson_mut_doc_free(copies[i]);
        yyjson_doc_free(reads[i]);
    }
    return result;
}

#ifdef CBM_ENABLE_TEST_SEAMS
static thread_local bool tl_fail_next_edge_append;
static thread_local bool tl_edge_append_failure_fired;

void cbm_gbuf_fail_next_edge_append_for_testing(void) {
    tl_edge_append_failure_fired = false;
    tl_fail_next_edge_append = true;
}

bool cbm_gbuf_reset_edge_append_failure_for_testing(void) {
    bool fired = tl_edge_append_failure_fired;
    tl_fail_next_edge_append = false;
    tl_edge_append_failure_fired = false;
    return fired;
}
#endif

/* Properties of an edge inserted twice: the calls' lines are united, any other
 * pair keeps the winner of edge_props_should_replace. */
static void settle_duplicate_edge_props(cbm_gbuf_edge_t *existing, const char *properties_json) {
    if (strcmp(existing->type, "CALLS") == 0 &&
        ((properties_json &&
          (strstr(properties_json, "\"line\"") || strstr(properties_json, "\"call_lines\""))) ||
         (existing->properties_json && (strstr(existing->properties_json, "\"line\"") ||
                                        strstr(existing->properties_json, "\"call_lines\""))))) {
        char *merged = merge_call_props(existing->properties_json, properties_json);
        if (merged) {
            free(existing->properties_json);
            existing->properties_json = merged;
            return;
        }
    }
    if (edge_props_should_replace(existing->type, existing->properties_json, properties_json)) {
        /* strdup BEFORE freeing the old blob: on OOM the edge keeps its
         * existing properties instead of being left with NULL. */
        char *new_props = heap_strdup(properties_json);
        if (new_props) {
            free(existing->properties_json);
            existing->properties_json = new_props;
        }
    }
}

int cbm_gbuf_edge_set_properties_json(cbm_gbuf_edge_t *edge, const char *json) {
    char *copy = edge && json ? strdup(json) : NULL;
    if (!copy) {
        return CBM_NOT_FOUND;
    }
    free(edge->properties_json);
    edge->properties_json = copy;
    return 0;
}

/* ── Edge writers (see cbm_gbuf_set_edge_writer) ─────────────────── */

static const char GB_WRITTEN_BY[] = "written_by";

void cbm_gbuf_set_edge_writer(cbm_gbuf_t *gb, const cbm_gbuf_t *nodes, const char *rel_path) {
    if (gb) {
        gb->edge_writer = rel_path;
        gb->edge_writer_nodes = nodes; /* kept with a NULL path: a later duplicate still
                                        * needs the source node's file */
    }
}

/* The file of an edge's source node, "" when it has none, NULL when this
 * buffer cannot tell. */
static const char *edge_source_file(const cbm_gbuf_t *gb, int64_t source_id) {
    const cbm_gbuf_node_t *src =
        cbm_gbuf_find_by_id(gb->edge_writer_nodes ? gb->edge_writer_nodes : gb, source_id);
    if (!src) {
        return NULL;
    }
    return src->file_path ? src->file_path : "";
}

static bool props_name_writers(const char *json) {
    return json && strstr(json, "\"written_by\":[") != NULL;
}

/* `props` with the current writer named, or NULL when it needs no name (or
 * memory ran out: the edge then reads as its source file's, as it would
 * without the property). Heap; the caller frees. */
static char *props_with_edge_writer(const cbm_gbuf_t *gb, int64_t source_id, const char *type,
                                    const char *props) {
    if (!gb->edge_writer || props_name_writers(props) || strcmp(type, "DEFINES_METHOD") == 0) {
        return NULL;
    }
    const char *own = edge_source_file(gb, source_id);
    if (!own || strcmp(own, gb->edge_writer) == 0) {
        return NULL;
    }
    const char *base = props ? props : "{}";
    size_t len = strlen(base);
    char esc[CBM_SZ_4K];
    cbm_json_escape(esc, (int)sizeof(esc), gb->edge_writer);
    if (len < PAIR_LEN || base[len - SKIP_ONE] != '}') {
        return NULL;
    }
    size_t cap = len + sizeof(GB_WRITTEN_BY) + strlen(esc) + CBM_SZ_16;
    char *out = (char *)malloc(cap);
    if (!out) {
        return NULL;
    }
    snprintf(out, cap, "%.*s%s\"%s\":[\"%s\"]}", (int)(len - SKIP_ONE), base,
             len > PAIR_LEN ? "," : "", GB_WRITTEN_BY, esc);
    return out;
}

/* Two inserts of one edge of which at least one names its writers: the
 * properties are settled as for any duplicate, without the names, and the
 * result names every writer of either. Neither step depends on the order the
 * inserts arrive in. Returns false (nothing changed) when a blob does not
 * parse or memory runs out. */
static bool merge_edge_writers(cbm_gbuf_t *gb, cbm_gbuf_edge_t *existing, const char *incoming) {
    const char *own = edge_source_file(gb, existing->source_id);
    const char *inputs[PAIR_LEN] = {existing->properties_json, incoming};
    char *bare[PAIR_LEN] = {};
    std::vector<std::string> writers;
    for (int i = 0; i < PAIR_LEN; i++) {
        const char *input = inputs[i] ? inputs[i] : "{}";
        yyjson_doc *doc = yyjson_read(input, strlen(input), 0);
        yyjson_mut_doc *copy = doc ? yyjson_doc_mut_copy(doc, NULL) : NULL;
        yyjson_mut_val *root = yyjson_mut_doc_get_root(copy);
        if (yyjson_mut_is_obj(root)) {
            yyjson_val *names = yyjson_obj_get(yyjson_doc_get_root(doc), GB_WRITTEN_BY);
            size_t idx;
            size_t max;
            yyjson_val *name;
            yyjson_arr_foreach(names, idx, max, name) {
                if (yyjson_is_str(name)) {
                    writers.emplace_back(yyjson_get_str(name));
                }
            }
            if (!names && own && own[0]) {
                writers.emplace_back(own);
            }
            yyjson_mut_obj_remove_str(root, GB_WRITTEN_BY);
            bare[i] = yyjson_mut_write(copy, 0, NULL);
        }
        yyjson_mut_doc_free(copy);
        yyjson_doc_free(doc);
    }
    bool ok = bare[0] && bare[1];
    if (ok) {
        std::sort(writers.begin(), writers.end());
        writers.erase(std::unique(writers.begin(), writers.end()), writers.end());
        free(existing->properties_json);
        existing->properties_json = bare[0];
        bare[0] = NULL;
        settle_duplicate_edge_props(existing, bare[1]);
        yyjson_doc *doc =
            yyjson_read(existing->properties_json, strlen(existing->properties_json), 0);
        yyjson_mut_doc *copy = doc ? yyjson_doc_mut_copy(doc, NULL) : NULL;
        yyjson_mut_val *root = yyjson_mut_doc_get_root(copy);
        bool own_only = writers.size() == 1 && own && writers[0] == own;
        if (yyjson_mut_is_obj(root) && !own_only) {
            yyjson_mut_val *names = yyjson_mut_arr(copy);
            for (const std::string &w : writers) {
                yyjson_mut_arr_add_strcpy(copy, names, w.c_str());
            }
            yyjson_mut_obj_add_val(copy, root, GB_WRITTEN_BY, names);
            char *named = yyjson_mut_write(copy, 0, NULL);
            if (named) {
                free(existing->properties_json);
                existing->properties_json = named;
            }
        }
        yyjson_mut_doc_free(copy);
        yyjson_doc_free(doc);
    }
    free(bare[0]);
    free(bare[1]);
    return ok;
}

static int64_t insert_edge_named(cbm_gbuf_t *gb, int64_t source_id, int64_t target_id,
                                 const char *type, const char *properties_json);

int64_t cbm_gbuf_insert_edge(cbm_gbuf_t *gb, int64_t source_id, int64_t target_id, const char *type,
                             const char *properties_json) {
    if (!gb || !type) {
        return 0;
    }
    char *named = props_with_edge_writer(gb, source_id, type, properties_json);
    int64_t id = insert_edge_named(gb, source_id, target_id, type, named ? named : properties_json);
    free(named);
    return id;
}

static int64_t insert_edge_named(cbm_gbuf_t *gb, int64_t source_id, int64_t target_id,
                                 const char *type, const char *properties_json) {

    /* Check for dedup */
    XXH128_hash_t key = edge_key_hash(source_id, target_id, type, properties_json);
    edge_key_slot_t *hit = edge_key_map_find(&gb->edge_by_key, key);
    cbm_gbuf_edge_t *existing = hit ? hit->edge : NULL;
    if (existing) {
        if (!(props_name_writers(existing->properties_json) ||
              props_name_writers(properties_json)) ||
            !merge_edge_writers(gb, existing, properties_json)) {
            settle_duplicate_edge_props(existing, properties_json);
        }
        return existing->id;
    }

    /* Heap-allocate a new edge (pointer stays stable) */
    cbm_gbuf_edge_t *edge = (cbm_gbuf_edge_t *)calloc(CBM_ALLOC_ONE, sizeof(cbm_gbuf_edge_t));
    if (!edge) {
        return 0;
    }

    int64_t id = alloc_next_id(gb);
    edge->id = id;
    edge->source_id = source_id;
    edge->target_id = target_id;
    edge->type = (char *)gb_intern(gb, type);
    edge->properties_json = heap_strdup(properties_json);

    /* Publication reads this primary array. Do not register a missing edge
     * in secondary indexes or report success when array growth fails. */
    int before = gb->edges.count;
#ifdef CBM_ENABLE_TEST_SEAMS
    if (tl_fail_next_edge_append) {
        tl_fail_next_edge_append = false;
        tl_edge_append_failure_fired = true;
    } else
#endif
    {
        cbm_da_push(&gb->edges, edge);
    }
    if (gb->edges.count != before + 1) {
        free(edge->properties_json);
        free(edge);
        return 0;
    }

    /* Dedup index */
    (void)edge_key_map_set(&gb->edge_by_key, key, edge);

    /* Secondary indexes */
    register_edge_in_indexes(gb, edge);

    return id;
}

int cbm_gbuf_find_edges_by_source_type(const cbm_gbuf_t *gb, int64_t source_id, const char *type,
                                       const cbm_gbuf_edge_t ***out, int *count) {
    if (!gb || !out || !count) {
        return CBM_NOT_FOUND;
    }
    char key[EDGE_KEY_BUF];
    make_src_type_key(key, sizeof(key), source_id, type);
    edge_ptr_array_t *arr = (edge_ptr_array_t *)cbm_ht_get(gb->edges_by_source_type, key);
    if (arr && arr->count > 0) {
        *out = arr->items;
        *count = arr->count;
    } else {
        *out = NULL;
        *count = 0;
    }
    return 0;
}

int cbm_gbuf_find_edges_by_target_type(const cbm_gbuf_t *gb, int64_t target_id, const char *type,
                                       const cbm_gbuf_edge_t ***out, int *count) {
    if (!gb || !out || !count) {
        return CBM_NOT_FOUND;
    }
    char key[EDGE_KEY_BUF];
    make_src_type_key(key, sizeof(key), target_id, type);
    edge_ptr_array_t *arr = (edge_ptr_array_t *)cbm_ht_get(gb->edges_by_target_type, key);
    if (arr && arr->count > 0) {
        *out = arr->items;
        *count = arr->count;
    } else {
        *out = NULL;
        *count = 0;
    }
    return 0;
}

int cbm_gbuf_find_edges_by_type(const cbm_gbuf_t *gb, const char *type,
                                const cbm_gbuf_edge_t ***out, int *count) {
    if (!gb || !out || !count) {
        return CBM_NOT_FOUND;
    }
    edge_ptr_array_t *arr = (edge_ptr_array_t *)cbm_ht_get(gb->edges_by_type, type);
    if (arr && arr->count > 0) {
        *out = arr->items;
        *count = arr->count;
    } else {
        *out = NULL;
        *count = 0;
    }
    return 0;
}

int cbm_gbuf_edge_count(const cbm_gbuf_t *gb) {
    return gb ? gb->edges.count : 0;
}

int cbm_gbuf_edge_count_by_type(const cbm_gbuf_t *gb, const char *type) {
    if (!gb || !type) {
        return 0;
    }
    edge_ptr_array_t *arr = (edge_ptr_array_t *)cbm_ht_get(gb->edges_by_type, type);
    return arr ? arr->count : 0;
}

static bool edge_has_type(cbm_gbuf_edge_t *e, void *userdata) {
    return strcmp(e->type, (const char *)userdata) == 0;
}

int cbm_gbuf_delete_edges_by_type(cbm_gbuf_t *gb, const char *type) {
    if (!gb || !type) {
        return CBM_NOT_FOUND;
    }

    cbm_gbuf_delete_edges_if(gb, edge_has_type, (void *)type);
    return 0;
}

/* ── Merge ───────────────────────────────────────────────────────── */

/* Free remap hash table entries (key = heap string, value = heap int64_t*) */
static void free_remap_entry(const char *key, void *val, void *ud) {
    (void)ud;
    free((void *)key);
    free(val);
}

/* Handle QN collision: update dst node fields (src wins), record remap if IDs differ.
 * label/file_path are re-interned into dst's pool (sn's pointers belong to src). */
static void merge_update_existing(cbm_gbuf_t *dst, cbm_gbuf_node_t *existing,
                                  const cbm_gbuf_node_t *sn, CBMHashTable **remap) {
    /* Same guard as cbm_gbuf_upsert_node: a per-file "Module" def coming from a
     * worker-local gbuf must not touch the structural directory node ("Project"
     * root or "Folder") that shares its QN in a directory-based-module language
     * (Java/Go). pass_structure seeds Folder/Project nodes on the MAIN gbuf
     * before the parallel extract, so every worker's always-emitted Module def
     * for that package collides here; unconditional "src wins" relabelled the
     * directory node to Module and set its file_path to whichever worker merged
     * LAST — the nondeterministic USAGE-source misattribution of #787. Keep the
     * structural node intact; the ID remap below still redirects the worker's
     * edges onto the canonical node. */
    bool module_on_container =
        existing->label && sn->label && strcmp(sn->label, "Module") == 0 &&
        (strcmp(existing->label, "Project") == 0 || strcmp(existing->label, "Folder") == 0);
    if (!module_on_container) {
        /* Canonical collision winner (determinism) — the same rule the upsert
         * path applies, so the two venues agree on the survivor. */
        int c = node_collision_cmp(existing, sn->label, sn->name, sn->file_path, sn->start_line,
                                   sn->properties_json);
        bool sn_wins = c <= 0;
        if (sn_wins) {
            /* Keep the secondary indexes consistent when the surviving
             * label/name changes (the old code left the node listed under its
             * original label/name, so find_by_label/name mis-listed it). */
            const char *new_label = gb_intern(dst, sn->label);
            bool label_changed =
                !existing->label || !new_label || strcmp(existing->label, new_label) != 0;
            bool name_changed =
                !existing->name || !sn->name || strcmp(existing->name, sn->name) != 0;
            if (label_changed) {
                remove_node_from_ptr_array(
                    (node_ptr_array_t *)cbm_ht_get(dst->nodes_by_label,
                                                   existing->label ? existing->label : ""),
                    existing->id);
            }
            if (name_changed) {
                remove_node_from_ptr_array(
                    (node_ptr_array_t *)cbm_ht_get(dst->nodes_by_name,
                                                   existing->name ? existing->name : ""),
                    existing->id);
            }
            existing->label = (char *)new_label;
            free(existing->name);
            existing->name = heap_strdup(sn->name);
            existing->file_path = (char *)gb_intern(dst, sn->file_path);
            existing->start_line = sn->start_line;
            existing->end_line = sn->end_line;
            if (sn->properties_json) {
                free(existing->properties_json);
                existing->properties_json = heap_strdup(sn->properties_json);
            }
            if (label_changed) {
                node_array_push(get_or_create_node_array(dst->nodes_by_label,
                                                         existing->label ? existing->label : ""),
                                existing);
            }
            if (name_changed) {
                node_array_push(get_or_create_node_array(dst->nodes_by_name,
                                                         existing->name ? existing->name : ""),
                                existing);
            }
        }
    }

    if (sn->id != existing->id) {
        if (!*remap) {
            *remap = cbm_ht_create(CBM_SZ_32);
        }
        char key[CBM_SZ_32];
        make_id_key(key, sizeof(key), sn->id);
        int64_t *val = (int64_t *)malloc(sizeof(int64_t));
        *val = existing->id;
        cbm_ht_set(*remap, strdup(key), val);
    }
}

/* Copy a non-colliding src node into dst with its original ID. */
static void merge_copy_new_node(cbm_gbuf_t *dst, const cbm_gbuf_node_t *sn) {
    cbm_gbuf_node_t *node = (cbm_gbuf_node_t *)calloc(CBM_ALLOC_ONE, sizeof(cbm_gbuf_node_t));
    if (!node) {
        return;
    }

    node->id = sn->id;
    node->label = (char *)gb_intern(dst, sn->label);
    node->name = heap_strdup(sn->name);
    node->qualified_name = heap_strdup(sn->qualified_name);
    node->file_path = (char *)gb_intern(dst, sn->file_path);
    node->start_line = sn->start_line;
    node->end_line = sn->end_line;
    node->properties_json = heap_strdup(sn->properties_json);

    cbm_da_push(&dst->nodes, node);
    register_node_in_indexes(dst, node);

    if (node->id >= dst->next_id) {
        dst->next_id = node->id + SKIP_ONE;
    }
}

/* Remap edge IDs using the collision remap table and insert into dst. */
static void merge_remap_edges(cbm_gbuf_t *dst, cbm_gbuf_t *src, CBMHashTable *remap) {
    for (int i = 0; i < src->edges.count; i++) {
        cbm_gbuf_edge_t *se = src->edges.items[i];

        int64_t new_src = se->source_id;
        int64_t new_tgt = se->target_id;

        if (remap) {
            char key[CBM_SZ_32];
            make_id_key(key, sizeof(key), se->source_id);
            int64_t *remapped = (int64_t *)cbm_ht_get(remap, key);
            if (remapped) {
                new_src = *remapped;
            }

            make_id_key(key, sizeof(key), se->target_id);
            remapped = (__typeof__(remapped))cbm_ht_get(remap, key);
            if (remapped) {
                new_tgt = *remapped;
            }
        }

        cbm_gbuf_insert_edge(dst, new_src, new_tgt, se->type, se->properties_json);
    }
}

int cbm_gbuf_merge(cbm_gbuf_t *dst, cbm_gbuf_t *src) {
    if (!dst || !src) {
        return CBM_NOT_FOUND;
    }
    if (src->nodes.count == 0 && src->edges.count == 0) {
        return 0;
    }

    /* ID remap for QN-colliding nodes: "src_id" → (int64_t*) dst_id.
     * Only populated when a src node's QN already exists in dst. */
    CBMHashTable *remap = NULL;

    for (int i = 0; i < src->nodes.count; i++) {
        cbm_gbuf_node_t *sn = src->nodes.items[i];
        if (!sn->qualified_name) {
            continue;
        }

        /* Skip nodes deleted from QN index */
        if (!cbm_ht_get(src->node_by_qn, sn->qualified_name)) {
            continue;
        }

        cbm_gbuf_node_t *existing =
            (cbm_gbuf_node_t *)cbm_ht_get(dst->node_by_qn, sn->qualified_name);
        if (existing) {
            merge_update_existing(dst, existing, sn, &remap);
        } else {
            merge_copy_new_node(dst, sn);
        }
    }

    /* Merge edges with optional ID remapping */
    merge_remap_edges(dst, src, remap);

    if (remap) {
        cbm_ht_foreach(remap, free_remap_entry, NULL);
        cbm_ht_free(remap);
    }

    return 0;
}

/* ── Dump / Flush ────────────────────────────────────────────────── */

/* Extract a string property from a properties JSON string.
 * Returns heap-allocated string or NULL. Caller must free.
 * Parses real JSON: the dump writer feeds these values into indexes whose
 * backing columns are GENERATED AS json_extract(properties,'$.<key>').
 * Naive byte slicing returned the ESCAPED text (and cut at embedded \\")
 * while json_extract yields the unescaped value — the mismatch left rows
 * "missing from index idx_edges_url_path" under PRAGMA integrity_check.
 * key_quoted ("\"key\"") is a fast pre-filter to skip the JSON parse. */
static char *extract_prop_string(const char *props, const char *key_quoted, const char *key) {
    if (!props || !strstr(props, key_quoted)) {
        return NULL;
    }
    yyjson_doc *doc = yyjson_read(props, strlen(props), 0);
    if (!doc) {
        return NULL;
    }
    char *out = NULL;
    yyjson_val *v = yyjson_obj_get(yyjson_doc_get_root(doc), key);
    if (v && yyjson_is_str(v)) {
        const char *sv = yyjson_get_str(v);
        out = cbm_strndup(sv, strlen(sv));
    }
    yyjson_doc_free(doc);
    return out;
}

static char *extract_url_path(const char *props) {
    return extract_prop_string(props, "\"url_path\"", "url_path");
}

/* local_name feeds the hand-built sqlite_autoindex_edges_1 — its backing
 * column local_name_gen is GENERATED only for IMPORTS edges (#768). */
static char *extract_local_name(const char *props) {
    return extract_prop_string(props, "\"local_name\"", "local_name");
}

/* Remap a temp edge ID to its final sequential ID, or 0 if out of range. */
static int64_t remap_id(const int64_t *temp_to_final, int64_t max_temp_id, int64_t temp_id) {
    return (temp_id < max_temp_id) ? temp_to_final[temp_id] : 0;
}

/* Build dump-ready node array with sequential IDs. Populates temp_to_final mapping. */
static bool dump_vector_id_less(const CBMDumpVector &a, const CBMDumpVector &b) {
    return a.node_id < b.node_id;
}

static CBMDumpNode *build_dump_nodes(cbm_gbuf_t *gb, int live_count, int64_t *temp_to_final,
                                     int64_t max_temp_id, int *out_count,
                                     cbm_gbuf_node_t ***src_out) {
    size_t cap = (size_t)(live_count > 0 ? live_count : SKIP_ONE);
    CBMDumpNode *dump_nodes = (CBMDumpNode *)malloc(cap * sizeof(CBMDumpNode));
    /* Parallel gbuf-node pointers so a streamed partition can free its heavy
     * properties_json after the rows are persisted. NULL on OOM disables the
     * per-partition free (the dump still succeeds). */
    cbm_gbuf_node_t **src = (cbm_gbuf_node_t **)malloc(cap * sizeof(cbm_gbuf_node_t *));
    int idx = 0;

    for (int i = 0; i < gb->nodes.count; i++) {
        cbm_gbuf_node_t *n = gb->nodes.items[i];
        if (!n->qualified_name || !cbm_ht_get(gb->node_by_qn, n->qualified_name)) {
            continue;
        }

        int64_t final_id = idx + SKIP_ONE; /* 1-based sequential */
        if (n->id < max_temp_id) {
            temp_to_final[n->id] = final_id;
        }

        const char *fp = n->file_path ? n->file_path : "";
        const char *props = n->properties_json ? n->properties_json : "{}";
        dump_nodes[idx] = (CBMDumpNode){
            .id = final_id,
            .project = gb->project,
            .label = n->label,
            .name = n->name,
            .qualified_name = n->qualified_name,
            .file_path = fp,
            .start_line = n->start_line,
            .end_line = n->end_line,
            .properties = props,
        };
        if (src) {
            src[idx] = n;
        }
        idx++;
    }

    *out_count = idx;
    *src_out = src;
    return dump_nodes;
}

/* Build dump-ready edge array with remapped IDs. Returns url_paths and
 * local_names (heap string arrays owned by the caller) via out params. */
static CBMDumpEdge *build_dump_edges(cbm_gbuf_t *gb, const int64_t *temp_to_final,
                                     int64_t max_temp_id, int *out_count, char ***out_url_paths,
                                     char ***out_local_names) {
    /* Count valid edges (both endpoints resolved) */
    int valid_edges = 0;
    for (int i = 0; i < gb->edges.count; i++) {
        cbm_gbuf_edge_t *e = gb->edges.items[i];
        if (remap_id(temp_to_final, max_temp_id, e->source_id) > 0 &&
            remap_id(temp_to_final, max_temp_id, e->target_id) > 0) {
            valid_edges++;
        }
    }

    CBMDumpEdge *dump_edges = (CBMDumpEdge *)malloc(
        (size_t)(valid_edges > 0 ? valid_edges : SKIP_ONE) * sizeof(CBMDumpEdge));
    char **url_paths =
        (char **)calloc((size_t)(valid_edges > 0 ? valid_edges : SKIP_ONE), sizeof(char *));
    char **local_names =
        (char **)calloc((size_t)(valid_edges > 0 ? valid_edges : SKIP_ONE), sizeof(char *));
    int idx = 0;

    for (int i = 0; i < gb->edges.count; i++) {
        cbm_gbuf_edge_t *e = gb->edges.items[i];
        int64_t src = remap_id(temp_to_final, max_temp_id, e->source_id);
        int64_t tgt = remap_id(temp_to_final, max_temp_id, e->target_id);
        if (src == 0 || tgt == 0) {
            continue;
        }

        char *url_path = extract_url_path(e->properties_json);
        url_paths[idx] = url_path;

        /* IMPORTS only — mirrors the local_name_gen CASE in the edges DDL. */
        char *local_name = (e->type && strcmp(e->type, "IMPORTS") == 0)
                               ? extract_local_name(e->properties_json)
                               : NULL;
        local_names[idx] = local_name;

        const char *props = e->properties_json ? e->properties_json : "{}";
        dump_edges[idx] = (CBMDumpEdge){
            .id = idx + SKIP_ONE,
            .project = gb->project,
            .source_id = src,
            .target_id = tgt,
            .type = e->type,
            .properties = props,
            .url_path = url_path ? url_path : "",
            .local_name = local_name ? local_name : "",
        };
        idx++;
    }

    *out_count = idx;
    *out_url_paths = url_paths;
    *out_local_names = local_names;
    return dump_edges;
}

/* Remap vector node IDs through temp_to_final, sort by ID, deduplicate. */
static void remap_sort_dedup_vectors(cbm_gbuf_t *gb, const int64_t *temp_to_final,
                                     int64_t max_temp_id) {
    int remapped = 0;
    int dropped = 0;
    for (int i = 0; i < gb->dump_vector_count; i++) {
        int64_t old_id = gb->dump_vectors[i].node_id;
        int64_t new_id = (old_id > 0 && old_id < max_temp_id) ? temp_to_final[old_id] : 0;
        if (new_id > 0) {
            gb->dump_vectors[remapped] = gb->dump_vectors[i];
            gb->dump_vectors[remapped].node_id = new_id;
            remapped++;
        } else {
            dropped++;
        }
    }
    if (dropped > 0) {
        char r_buf[CBM_SZ_16];
        char d_buf[CBM_SZ_16];
        snprintf(r_buf, sizeof(r_buf), "%d", remapped);
        snprintf(d_buf, sizeof(d_buf), "%d", dropped);
        cbm_log_info("dump.vectors.remap", "remapped", r_buf, "dropped", d_buf);
    }
    gb->dump_vector_count = remapped;

    if (gb->dump_vector_count >= GB_MIN_FOR_DEDUP) {
        std::sort(gb->dump_vectors, gb->dump_vectors + gb->dump_vector_count, dump_vector_id_less);
        int deduped = 0;
        for (int i = 0; i < gb->dump_vector_count; i++) {
            if (i + GB_DEDUP_LOOKAHEAD < gb->dump_vector_count &&
                gb->dump_vectors[i].node_id == gb->dump_vectors[i + GB_DEDUP_LOOKAHEAD].node_id) {
                continue;
            }
            gb->dump_vectors[deduped++] = gb->dump_vectors[i];
        }
        gb->dump_vector_count = deduped;
    }
}

static void log_dump_summary(int node_count, int edge_count) {
    char b1[CBM_SZ_16];
    char b2[CBM_SZ_16];
    snprintf(b1, sizeof(b1), "%d", node_count);
    snprintf(b2, sizeof(b2), "%d", edge_count);
    cbm_log_info("gbuf.dump", "nodes", b1, "edges", b2);
}

/* A dump that published nothing gets exactly one signature in the log.
 * Without it the writer's return code is the only evidence, and it reaches
 * the user as a generic pipeline failure that blames their repository
 * (#1620, #2001).
 *
 * failure_errno is read by the caller at the point of failure: the value is
 * only meaningful before the next library call. Zero means the failure did
 * not originate at the publish boundary — an append that failed many calls
 * earlier — and the field is omitted rather than claim a reason this record
 * does not have. */
static void log_dump_failed(int rc, int failure_errno, int node_count, int edge_count) {
    char b1[CBM_SZ_16];
    char b3[CBM_SZ_16];
    char b4[CBM_SZ_16];
    snprintf(b1, sizeof(b1), "%d", rc);
    snprintf(b3, sizeof(b3), "%d", node_count);
    snprintf(b4, sizeof(b4), "%d", edge_count);
    if (failure_errno == 0) {
        cbm_log_error("gbuf.dump_failed", "rc", b1, "nodes", b3, "edges", b4);
        return;
    }
    char b2[CBM_SZ_16];
    snprintf(b2, sizeof(b2), "%d", failure_errno);
    cbm_log_error("gbuf.dump_failed", "rc", b1, "errno", b2, "nodes", b3, "edges", b4);
}

static void free_dump_resources(char **url_paths, char **local_names, int edge_count,
                                CBMDumpEdge *dump_edges, CBMDumpNode *dump_nodes,
                                int64_t *temp_to_final) {
    for (int i = 0; i < edge_count; i++) {
        free(url_paths[i]);
        free(local_names[i]);
    }
    free(url_paths);
    free(local_names);
    free(dump_edges);
    free(dump_nodes);
    free(temp_to_final);
}

static int count_live_nodes(cbm_gbuf_t *gb) {
    int count = 0;
    for (int i = 0; i < gb->nodes.count; i++) {
        cbm_gbuf_node_t *n = gb->nodes.items[i];
        if (n->qualified_name && cbm_ht_get(gb->node_by_qn, n->qualified_name)) {
            count++;
        }
    }
    return count;
}

/* The dump's time, to the microsecond: it is also the graph's generation
 * (pipeline/artifact.cpp), and two dumps of different graphs within one
 * second (a quick rebuild from unchanged sources after an extractor change)
 * must not share it, or a stale artifact reads as current. Readers parse the
 * seconds and ignore the fraction. */
static void generate_iso_timestamp(char *buf, size_t buf_size) {
    auto now_tp = std::chrono::system_clock::now();
    auto us = std::chrono::duration_cast<std::chrono::microseconds>(now_tp.time_since_epoch());
    time_t now = (time_t)(us.count() / 1000000);
    long frac = (long)(us.count() % 1000000);
    struct tm tm_buf;
    struct tm *tm_val = cbm_gmtime_r(&now, &tm_buf);
    char sec[CBM_SZ_32];
    if (!tm_val || strftime(sec, sizeof(sec), "%Y-%m-%dT%H:%M:%S", tm_val) == 0) {
        snprintf(buf, buf_size, "1970-01-01T00:00:00Z");
        return;
    }
    snprintf(buf, buf_size, "%s.%06ldZ", sec, frac);
}

/* Release lookup indexes then remap+sort+dedup vectors for the B-tree writer. */
static void release_and_remap_vectors(cbm_gbuf_t *gb, const int64_t *temp_to_final,
                                      int64_t max_temp_id) {
    CBM_PROF_START(t_vec_remap);
    remap_sort_dedup_vectors(gb, temp_to_final, max_temp_id);
    CBM_PROF_END_N("dump", "5_vector_remap_sort", t_vec_remap, gb->dump_vector_count);
}

int cbm_gbuf_dump_to_sqlite(cbm_gbuf_t *gb, const char *path) {
    if (!gb || !path) {
        return CBM_NOT_FOUND;
    }

    /* Final IDs are positions in gb->nodes and edge row IDs are positions in
     * gb->edges, so the dump must run over a canonical order for two runs of
     * the same tree to produce the same database. */
    gbuf_canonicalize_ex(gb, false);

    CBM_PROF_START(t_count);
    int live_count = count_live_nodes(gb);
    CBM_PROF_END_N("dump", "1_count_live_nodes", t_count, live_count);

    CBM_PROF_START(t_build_nodes);
    int64_t max_temp_id = gb->next_id;
    int64_t *temp_to_final = (int64_t *)calloc((size_t)max_temp_id, sizeof(int64_t));
    if (!temp_to_final) {
        log_dump_failed(CBM_NOT_FOUND, errno, 0, 0);
        return CBM_NOT_FOUND;
    }

    int node_idx = 0;
    cbm_gbuf_node_t **src_nodes = NULL;
    CBMDumpNode *dump_nodes =
        build_dump_nodes(gb, live_count, temp_to_final, max_temp_id, &node_idx, &src_nodes);
    CBM_PROF_END_N("dump", "2_build_dump_nodes", t_build_nodes, node_idx);

    /* Release ALL lookup indexes NOW: nothing between here and finalize reads
     * them (stream-append uses dump_nodes/src_nodes, build_dump_edges uses
     * temp_to_final + gb->edges, the vector remap uses temp_to_final). At
     * kernel scale they are ~3.8 GB (hash buckets + key strings + pointer
     * arrays); releasing them only AFTER edge building made them coexist with
     * every dump-side transient array — the dump-phase RSS peak. */
    CBM_PROF_START(t_release_idx);
    release_gbuf_indexes(gb);
    CBM_PROF_END("dump", "4_release_gbuf_indexes", t_release_idx);

    char indexed_at[CBM_SZ_64];
    generate_iso_timestamp(indexed_at, sizeof(indexed_at));

    /* Stream node rows to the DB in partitions. Under memory pressure, free each
     * partition's heavy properties_json once persisted — the heavy column is
     * write-once and never read again, so this bounds the dump/finalize peak.
     * The DB output is identical whether or not freeing engages, so non-pressure
     * runs (and tests) leave the gbuf intact (the budget>0 guard keeps an
     * uninitialized budget from ever triggering the free). */
    cbm_db_writer_t *w = cbm_writer_open(path);
    if (!w) {
        log_dump_failed(CBM_NOT_FOUND, errno, node_idx, 0);
        free(src_nodes);
        free(dump_nodes);
        free(temp_to_final);
        return CBM_NOT_FOUND;
    }

    CBM_PROF_START(t_append);
    enum { DUMP_PARTITION_NODES = 1 << 16 };
    bool free_heavy = false;
    int rc = 0;
    for (int off = 0; off < node_idx; off += DUMP_PARTITION_NODES) {
        int chunk = node_idx - off;
        if (chunk > DUMP_PARTITION_NODES) {
            chunk = DUMP_PARTITION_NODES;
        }
        rc = cbm_writer_append_nodes(w, &dump_nodes[off], chunk);
        if (rc != 0) {
            break;
        }
        free_heavy = free_heavy || (cbm_mem_budget() > 0 && cbm_mem_over_budget());
        if (free_heavy && src_nodes) {
            for (int j = off; j < off + chunk; j++) {
                free(src_nodes[j]->properties_json);
                src_nodes[j]->properties_json = NULL;
                dump_nodes[j].properties = NULL;
            }
            cbm_mem_collect();
        }
    }
    CBM_PROF_END_N("dump", "2b_stream_append_nodes", t_append, node_idx);

    int edge_idx = 0;
    char **url_paths = NULL;
    char **local_names = NULL;
    CBMDumpEdge *dump_edges = NULL;
    if (rc == 0) {
        CBM_PROF_START(t_build_edges);
        dump_edges =
            build_dump_edges(gb, temp_to_final, max_temp_id, &edge_idx, &url_paths, &local_names);
        CBM_PROF_END_N("dump", "3_build_dump_edges", t_build_edges, edge_idx);
        release_and_remap_vectors(gb, temp_to_final, max_temp_id);
    }

    /* Finalize: nodes-table interior + edges/vectors/metadata/indexes/sqlite_master.
     * Frees w and closes the file; handles a prior append error cleanly. */
    CBM_PROF_START(t_finalize);
    int frc = cbm_writer_finalize(w, gb->project, gb->root_path, indexed_at, dump_nodes, node_idx,
                                  dump_edges, edge_idx, gb->dump_vectors, gb->dump_vector_count,
                                  gb->dump_token_vecs, gb->dump_token_vec_count);
    /* Read errno before anything else can touch it: the profiling macro
     * below is already one library call away from losing the reason. */
    int finalize_errno = errno;
    CBM_PROF_END_N("dump", "6_write_db_finalize", t_finalize, node_idx + edge_idx);
    if (rc == 0) {
        rc = frc;
    }

    if (rc != 0) {
        log_dump_failed(rc, finalize_errno, node_idx, edge_idx);
    } else {
        log_dump_summary(node_idx, edge_idx);
    }
    free_dump_resources(url_paths, local_names, edge_idx, dump_edges, dump_nodes, temp_to_final);
    free(src_nodes);
    return rc;
}

int cbm_gbuf_flush_to_store(cbm_gbuf_t *gb, cbm_store_t *store) {
    if (!gb || !store) {
        return CBM_NOT_FOUND;
    }

    /* Upsert project */
    cbm_store_upsert_project(store, gb->project, gb->root_path);

    /* Begin bulk mode */
    cbm_store_begin_bulk(store);
    cbm_store_drop_indexes(store);
    cbm_store_begin(store);

    /* Delete existing project data */
    cbm_store_delete_edges_by_project(store, gb->project);
    cbm_store_delete_nodes_by_project(store, gb->project);

    /* Build temp_id → real_id map.
     * Temp IDs start at 1 and are sequential, but can have gaps from edge inserts.
     * Use max_id as size. */
    int64_t max_temp_id = gb->next_id;
    int64_t *temp_to_real = (int64_t *)calloc(max_temp_id, sizeof(int64_t));

    for (int i = 0; i < gb->nodes.count; i++) {
        cbm_gbuf_node_t *n = gb->nodes.items[i];

        /* Skip if deleted from QN index */
        if (!n->qualified_name || !cbm_ht_get(gb->node_by_qn, n->qualified_name)) {
            continue;
        }

        cbm_node_t sn = {
            .project = gb->project,
            .label = n->label,
            .name = n->name,
            .qualified_name = n->qualified_name,
            .file_path = n->file_path,
            .start_line = n->start_line,
            .end_line = n->end_line,
            .properties_json = n->properties_json,
        };
        int64_t real_id = cbm_store_upsert_node(store, &sn);
        if (real_id > 0 && n->id < max_temp_id) {
            temp_to_real[n->id] = real_id;
        }
    }

    /* Insert all edges with remapped IDs */
    for (int i = 0; i < gb->edges.count; i++) {
        cbm_gbuf_edge_t *e = gb->edges.items[i];
        int64_t real_src = (e->source_id < max_temp_id) ? temp_to_real[e->source_id] : 0;
        int64_t real_tgt = (e->target_id < max_temp_id) ? temp_to_real[e->target_id] : 0;
        if (real_src == 0 || real_tgt == 0) {
            continue;
        }

        cbm_edge_t se = {
            .project = gb->project,
            .source_id = real_src,
            .target_id = real_tgt,
            .type = e->type,
            .properties_json = e->properties_json,
        };
        cbm_store_insert_edge(store, &se);
    }

    cbm_store_commit(store);
    cbm_store_create_indexes(store);
    cbm_store_end_bulk(store);

    free(temp_to_real);
    return 0;
}

int cbm_gbuf_merge_into_store(cbm_gbuf_t *gb, cbm_store_t *store) {
    if (!gb || !store) {
        return CBM_NOT_FOUND;
    }

    /* Begin bulk mode — no project wipe */
    cbm_store_begin(store);

    /* Build temp_id → real_id map */
    int64_t max_temp_id = gb->next_id;
    int64_t *temp_to_real = (int64_t *)calloc(max_temp_id, sizeof(int64_t));

    for (int i = 0; i < gb->nodes.count; i++) {
        cbm_gbuf_node_t *n = gb->nodes.items[i];

        if (!n->qualified_name || !cbm_ht_get(gb->node_by_qn, n->qualified_name)) {
            continue;
        }

        cbm_node_t sn = {
            .project = gb->project,
            .label = n->label,
            .name = n->name,
            .qualified_name = n->qualified_name,
            .file_path = n->file_path,
            .start_line = n->start_line,
            .end_line = n->end_line,
            .properties_json = n->properties_json,
        };
        int64_t real_id = cbm_store_upsert_node(store, &sn);
        if (real_id > 0 && n->id < max_temp_id) {
            temp_to_real[n->id] = real_id;
        }
    }

    for (int i = 0; i < gb->edges.count; i++) {
        cbm_gbuf_edge_t *e = gb->edges.items[i];
        int64_t real_src = (e->source_id < max_temp_id) ? temp_to_real[e->source_id] : 0;
        int64_t real_tgt = (e->target_id < max_temp_id) ? temp_to_real[e->target_id] : 0;
        if (real_src == 0 || real_tgt == 0) {
            continue;
        }

        cbm_edge_t se = {
            .project = gb->project,
            .source_id = real_src,
            .target_id = real_tgt,
            .type = e->type,
            .properties_json = e->properties_json,
        };
        cbm_store_insert_edge(store, &se);
    }

    cbm_store_commit(store);

    free(temp_to_real);
    return 0;
}
