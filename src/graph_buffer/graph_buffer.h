/*
 * graph_buffer.h — In-memory graph buffer for pipeline indexing.
 *
 * Holds all nodes and edges in RAM during indexing, then dumps to SQLite.
 * Provides O(1) node lookup by qualified name and edge dedup by key.
 *
 * Depends on: foundation (hash_table, dyn_array), store (data structs)
 */
#ifndef CBM_GRAPH_BUFFER_H
#define CBM_GRAPH_BUFFER_H

#include <stdbool.h>
#include <stdint.h>
#include "foundation/cbm_atomic.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ── Opaque handle ──────────────────────────────────────────────── */

typedef struct cbm_gbuf cbm_gbuf_t;

/* Forward declare store for dump path */
typedef struct cbm_store cbm_store_t;

/* ── Node / Edge structs (owned by the buffer) ───────────────────── */

typedef struct {
    int64_t id;           /* temp ID (sequential from 1) */
    char *label;          /* heap-owned */
    char *name;           /* heap-owned */
    char *qualified_name; /* heap-owned */
    char *file_path;      /* heap-owned */
    int start_line;
    int end_line;
    char *properties_json; /* heap-owned JSON string, "{}" default */
} cbm_gbuf_node_t;

typedef struct {
    int64_t id;            /* temp ID */
    int64_t source_id;     /* temp node ID */
    int64_t target_id;     /* temp node ID */
    char *type;            /* heap-owned */
    char *properties_json; /* heap-owned JSON string, "{}" default */
} cbm_gbuf_edge_t;

/* ── Lifecycle ──────────────────────────────────────────────────── */

/* Create a new graph buffer for a project. */
cbm_gbuf_t *cbm_gbuf_new(const char *project, const char *root_path);

/* Create a graph buffer with a shared atomic ID source.
 * IDs are allocated via atomic_fetch_add on *id_source.
 * Used for parallel extraction where multiple gbufs need unique IDs.
 * If id_source is NULL, behaves like cbm_gbuf_new(). */
cbm_gbuf_t *cbm_gbuf_new_shared_ids(const char *project, const char *root_path,
                                    cbm_atomic_int64 *id_source);

/* Create a WORKER graph buffer with a shared atomic ID source: append-only
 * until cbm_gbuf_merge folds it into the main buffer.
 *
 * It keeps only the two indexes the append path itself needs — node_by_qn
 * (upsert) and the edge dedup index — and builds NEITHER the dense id → node
 * array NOR the four secondary indexes (nodes_by_label, nodes_by_name,
 * edges_by_source_type, edges_by_target_type, edges_by_type). Ids come from
 * the shared counter, so a dense array in every worker spans the WHOLE global
 * id space (8.5M ids × 8 B × 18 workers on a kernel-sized repo) and all of
 * them double in the same instant.
 *
 * A buffer made this way answers cbm_gbuf_find_by_id with NULL and the
 * find_by_label / find_by_name / find_edges_by_* queries with an empty result:
 * do not query it by those keys. The main buffer it merges into answers them
 * for the merged nodes and edges. If id_source is NULL, ids are buffer-local
 * (as cbm_gbuf_new), and the indexes are still absent. */
cbm_gbuf_t *cbm_gbuf_new_worker(const char *project, const char *root_path,
                                cbm_atomic_int64 *id_source);

/* Free the graph buffer and all owned data. NULL-safe. */
void cbm_gbuf_free(cbm_gbuf_t *gb);

/* Merge all nodes and edges from src into dst.
 * Nodes are merged by QN: on collision, src wins (updates dst node fields).
 * New nodes are inserted with their original IDs (from shared ID source).
 * Edges are remapped for any QN-colliding nodes, then inserted with dedup.
 * After merge, src can be safely freed (all data is copied).
 * Returns 0 on success, -1 on error. */
int cbm_gbuf_merge(cbm_gbuf_t *dst, cbm_gbuf_t *src);

/* ── Node operations ─────────────────────────────────────────────── */

/* Upsert a node by qualified name. Returns the temp ID.
 * All string fields are copied (buffer owns the copies).
 * Returns 0 on error. */
int64_t cbm_gbuf_upsert_node(cbm_gbuf_t *gb, const char *label, const char *name,
                             const char *qualified_name, const char *file_path, int start_line,
                             int end_line, const char *properties_json);

/* Replace a node's properties JSON with a copy of `json`. Returns 0, or -1
 * (node unchanged) on NULL input or OOM. */
int cbm_gbuf_node_set_properties_json(cbm_gbuf_node_t *node, const char *json);

/* Find a node by qualified name. Returns NULL if not found. */
const cbm_gbuf_node_t *cbm_gbuf_find_by_qn(const cbm_gbuf_t *gb, const char *qn);

/* Find a node by temp ID. Returns NULL if not found. */
const cbm_gbuf_node_t *cbm_gbuf_find_by_id(const cbm_gbuf_t *gb, int64_t id);

/* Find nodes by label. Sets *out and *count. Caller does NOT free.
 * Returns 0 on success, -1 on error. */
int cbm_gbuf_find_by_label(const cbm_gbuf_t *gb, const char *label, const cbm_gbuf_node_t ***out,
                           int *count);

/* Find nodes by name (exact). Sets *out and *count. Caller does NOT free. */
int cbm_gbuf_find_by_name(const cbm_gbuf_t *gb, const char *name, const cbm_gbuf_node_t ***out,
                          int *count);

/* Count total nodes in buffer. */
int cbm_gbuf_node_count(const cbm_gbuf_t *gb);

/* Get the next ID that would be assigned. Used to initialize shared atomic counters. */
int64_t cbm_gbuf_next_id(const cbm_gbuf_t *gb);

/* Set the next ID counter. Used after merging worker gbufs to sync the main counter. */
void cbm_gbuf_set_next_id(cbm_gbuf_t *gb, int64_t next_id);

/* Raise the next ID counter to at least next_id; never lowers it, so no id
 * already handed out comes back. Used to sync after merging worker gbufs. */
void cbm_gbuf_raise_next_id(cbm_gbuf_t *gb, int64_t next_id);

/* Number of edges whose id an earlier edge already carries (0 = ids unique,
 * CBM_NOT_FOUND on allocation failure). Diagnostic/test use; O(E log E). */
int cbm_gbuf_duplicate_edge_ids(const cbm_gbuf_t *gb);

/* Delete all nodes with a label. Cascade-deletes referencing edges. */
int cbm_gbuf_delete_by_label(cbm_gbuf_t *gb, const char *label);

/* Delete all nodes for a given file path. Cascade-deletes referencing edges.
 * Used by incremental indexing to remove stale nodes before re-extraction.
 * Returns the number of nodes deleted. */
int cbm_gbuf_delete_by_file(cbm_gbuf_t *gb, const char *file_path);

/* Delete every node `drop` returns true for and the edges that touch one, in
 * one pass over each. Returns the number of nodes deleted. */
typedef bool (*cbm_gbuf_node_pred_fn)(const cbm_gbuf_node_t *node, void *userdata);
int cbm_gbuf_delete_nodes_if(cbm_gbuf_t *gb, cbm_gbuf_node_pred_fn drop, void *userdata);

/* cbm_gbuf_delete_by_file for `count` paths in one pass over the nodes and one
 * over the edges, whatever the number of paths (upstream b750cd12). NULL paths
 * are ignored. Returns the number of nodes deleted, -1 on error (nothing
 * deleted). */
int cbm_gbuf_delete_by_files(cbm_gbuf_t *gb, const char *const *file_paths, int count);

/* Bulk-load all nodes and edges for a project from an existing SQLite DB
 * into this graph buffer. Returns 0 on success. */
int cbm_gbuf_load_from_db(cbm_gbuf_t *gb, const char *db_path, const char *project);

/* ── Memory accounting (diagnostics) ─────────────────────────────── */

/* Heap held by the buffer, split by what holds it. Everything is in bytes
 * except the two counts. Filled by cbm_gbuf_mem_stats. */
typedef struct {
    long nodes;          /* live node count */
    long edges;          /* edge count */
    size_t node_structs; /* cbm_gbuf_node_t records + the pointer array */
    size_t node_strings; /* name + qualified_name + properties_json */
    size_t edge_structs; /* cbm_gbuf_edge_t records + the pointer array */
    size_t edge_strings; /* properties_json (type and label are interned) */
    size_t intern_pool;  /* the one copy of each distinct label/path/type */
    size_t indexes;      /* QN, by-id, by-label, by-name, and the 4 edge indexes */
    size_t vectors;      /* semantic node + token vectors staged for the dump */
} cbm_gbuf_mem_t;

/* Walk the buffer and fill *out. O(nodes + edges) with a few strlens per
 * record — call it at phase boundaries, not in a loop. */
void cbm_gbuf_mem_stats(const cbm_gbuf_t *gb, cbm_gbuf_mem_t *out);

/* Impose a canonical, scheduling-independent order on every ordered view of
 * the buffer: the node array (and so the final IDs the dump assigns), the
 * per-label and per-name node lists, the edge array, and the per-key edge
 * lists. Parallel extraction merges worker buffers in whatever order the
 * workers finished, so those views otherwise differ between identical runs,
 * and every downstream pass that truncates at a cap, breaks a tie, or takes
 * the first match inherits the difference. Idempotent; call after each
 * parallel merge. The dump calls it itself. */
void cbm_gbuf_canonicalize(cbm_gbuf_t *gb);

/* Iterate all live nodes (not deleted from QN index). */
typedef void (*cbm_gbuf_node_visitor_fn)(const cbm_gbuf_node_t *node, void *userdata);
void cbm_gbuf_foreach_node(const cbm_gbuf_t *gb, cbm_gbuf_node_visitor_fn fn, void *userdata);

/* Iterate all edges. */
typedef void (*cbm_gbuf_edge_visitor_fn)(const cbm_gbuf_edge_t *edge, void *userdata);
void cbm_gbuf_foreach_edge(const cbm_gbuf_t *gb, cbm_gbuf_edge_visitor_fn fn, void *userdata);

/* ── Edge operations ─────────────────────────────────────────────── */

/* Insert an edge. Deduplicates by (source_id, target_id, type).
 * On duplicate, merges properties (later wins). Returns edge temp ID.
 * Returns 0 on error. */
int64_t cbm_gbuf_insert_edge(cbm_gbuf_t *gb, int64_t source_id, int64_t target_id, const char *type,
                             const char *properties_json);

/* The file the edges inserted from here on are written for (NULL = none).
 *
 * An edge normally belongs to the file of its source node. It does not when
 * another file spells it: a Rust `impl Trait for T` beside the trait, a route
 * registration that names a handler elsewhere, a header hanging its references
 * on the Module node it shares with its source file. An edge inserted for a
 * file that is not its source node's gets the property "written_by": the
 * writing files, sorted, the source's own file among them when it writes the
 * edge as well. No property means the source node's file alone. DEFINES_METHOD
 * never carries it: its writer is the method's file. An incremental update
 * reads it to keep an edge as long as a file that writes it stands.
 *
 * `nodes` is the buffer that answers cbm_gbuf_find_by_id for source nodes
 * (a worker buffer cannot; NULL = gb). Both pointers are borrowed. */
void cbm_gbuf_set_edge_writer(cbm_gbuf_t *gb, const cbm_gbuf_t *nodes, const char *rel_path);

#ifdef CBM_ENABLE_TEST_SEAMS
/* Make the calling thread's next new-edge append to the primary edge array
 * fail as if its growth had run out of memory (one-shot). */
void cbm_gbuf_fail_next_edge_append_for_testing(void);
/* Disarm the failure; returns true when an append consumed it. */
bool cbm_gbuf_reset_edge_append_failure_for_testing(void);
#endif

/* Find edges from source_id with given type.
 * Sets *out and *count. Caller does NOT free. */
int cbm_gbuf_find_edges_by_source_type(const cbm_gbuf_t *gb, int64_t source_id, const char *type,
                                       const cbm_gbuf_edge_t ***out, int *count);

/* Find edges to target_id with given type. */
int cbm_gbuf_find_edges_by_target_type(const cbm_gbuf_t *gb, int64_t target_id, const char *type,
                                       const cbm_gbuf_edge_t ***out, int *count);

/* Find all edges of a given type. */
int cbm_gbuf_find_edges_by_type(const cbm_gbuf_t *gb, const char *type,
                                const cbm_gbuf_edge_t ***out, int *count);

/* Count total edges. */
int cbm_gbuf_edge_count(const cbm_gbuf_t *gb);

/* Count edges of a given type. */
int cbm_gbuf_edge_count_by_type(const cbm_gbuf_t *gb, const char *type);

/* Delete all edges of a type. */
int cbm_gbuf_delete_edges_by_type(cbm_gbuf_t *gb, const char *type);

/* Delete every edge `drop` returns true for, in one pass. The visitor may
 * replace the edge's properties (cbm_gbuf_edge_set_properties_json) but must
 * not otherwise change the buffer. Returns the number of edges deleted. */
typedef bool (*cbm_gbuf_edge_pred_fn)(cbm_gbuf_edge_t *edge, void *userdata);
int cbm_gbuf_delete_edges_if(cbm_gbuf_t *gb, cbm_gbuf_edge_pred_fn drop, void *userdata);

/* Replace an edge's properties JSON with a copy of `json`. Returns 0, or -1
 * (edge unchanged) on NULL input or OOM. */
int cbm_gbuf_edge_set_properties_json(cbm_gbuf_edge_t *edge, const char *json);

/* ── Vector storage (for semantic embeddings) ───────────────────── */

/* Store an int8-quantized vector for a node. The vector data is copied.
 * Called by pass_semantic_edges after computing RI vectors.
 * Vectors are carried through to cbm_write_db during the dump phase. */
int cbm_gbuf_store_vector(cbm_gbuf_t *gb, int64_t node_id, const uint8_t *vector, int vector_len);

/* Store an enriched token vector for query-time lookup.
 * Called by pass_semantic_edges after corpus finalization.
 * Token string and vector data are copied. */
int cbm_gbuf_store_token_vector(cbm_gbuf_t *gb, const char *token, const uint8_t *vector,
                                int vector_len, float idf);

/* ── Dump to SQLite ──────────────────────────────────────────────── */

/* Dump the entire buffer to a SQLite file using the direct page writer.
 * Assigns sequential final IDs and remaps edge references.
 * Returns 0 on success, -1 on error. */
int cbm_gbuf_dump_to_sqlite(cbm_gbuf_t *gb, const char *path);

/* Flush the buffer to an existing store via the store API.
 * Deletes existing project data first. Returns 0 on success. */
int cbm_gbuf_flush_to_store(cbm_gbuf_t *gb, cbm_store_t *store);

/* Merge the buffer into an existing store WITHOUT deleting existing data.
 * Upserts nodes, inserts edges. Used for incremental indexing.
 * Returns 0 on success. */
int cbm_gbuf_merge_into_store(cbm_gbuf_t *gb, cbm_store_t *store);

#ifdef __cplusplus
}
#endif

#endif /* CBM_GRAPH_BUFFER_H */
