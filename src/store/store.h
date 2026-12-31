/*
 * store.h — Opaque SQLite graph store for code knowledge graphs.
 *
 * All functions are prefixed cbm_store_*. The store handle is opaque —
 * callers never touch SQLite internals directly.
 *
 * Thread safety: a single store handle must not be used concurrently.
 * Use one store per thread or external synchronization.
 */
#ifndef CBM_STORE_H
#define CBM_STORE_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ── Opaque handle ──────────────────────────────────────────────── */

typedef struct cbm_store cbm_store_t;

/* ── Result codes ───────────────────────────────────────────────── */

#define CBM_STORE_OK 0
#define CBM_STORE_ERR (-1)
#define CBM_STORE_NOT_FOUND (-2)

/* Persisted index-format identity. Bump when a change alters the QN scheme
 * or node identity of an already-written graph, so an old DB is routed
 * through the full-reindex path instead of producing a mixed graph.
 * 1 = File QNs keep the file extension (#769/#964/#1077).
 * 2 = C/C++ Declaration nodes and declaration_key on callable definitions.
 * 3 = Primary class-template identities and reference parameter normalization.
 * 4 = C-family forward declarations are not Class nodes; a multi-line
 *     definition name is cut at its first line, or folded onto one when it
 *     continues (open bracket, trailing `operator` or `::`); numeric JS/TS
 *     member names are kept (2026-09-26 upstream sync).
 * 5 = C typedef/enumerator nodes and `#macro` QNs, macro-wrapped definition
 *     names, file/directory stem collisions keep both nodes, vocabulary-keyed
 *     semantic terms (2026-10-16 upstream sync).
 * 6 = receiver-qualified Go method QNs and one QN per Go init(); Python defs
 *     nested in function bodies and classes nested in class bodies; Haskell
 *     operator definition names; Java record accessors and no phantom
 *     interface-method Functions; C# 14 extension members; Elixir guarded
 *     definitions and Phoenix channels; C-family .inc files as C++ and
 *     dep-info .d files out of D (2026-11-11 upstream sync).
 * 7 = GoogleTest bodies own their calls, C/C++ includes resolved from the
 *     repository root, guarded header includes as IMPORTS (the C++ receiver
 *     gate reads their closure), C++ callers in namespaces joined to the
 *     engine, macro-renamed bodies, C# operator Methods and local-function
 *     scopes, Go call sites, embedded and package-level Go typing
 *     (2026-11-30 upstream sync).
 * 8 = C++ members inside `#if`, in-class member templates and out-of-line
 *     definitions under their class, C++ classes closed where their text ends;
 *     Python writes and references kept in their own scope, package re-exports
 *     followed; Go calls on foreign receivers and declared gRPC services;
 *     `written_by` on edges their source's file did not write, Folder chains
 *     without gaps (2026-12-30 upstream sync).
 * 9 = the file_defs table: an incremental update resolves against the
 *     definitions of the unchanged files.
 * 10 = C++ QNs with their namespaces; Rust, Java, Kotlin and PHP imports and
 *     bases at the definition they name, TypeScript/JavaScript calls under
 *     their own function, `member` on IMPORTS edges; stored definitions of
 *     every file that declares a namespace (2026-12-31). */
#define CBM_INDEX_FORMAT_VERSION 10

/* ── Data structures ────────────────────────────────────────────── */

typedef struct {
    int64_t id;
    const char *project;
    const char *label;          /* Function, Class, Method, Module, File, ... */
    const char *name;           /* short name */
    const char *qualified_name; /* full dotted path */
    const char *file_path;      /* relative file path */
    int start_line;
    int end_line;
    const char *properties_json; /* JSON string, NULL → "{}" */
} cbm_node_t;

typedef struct {
    int64_t id;
    const char *project;
    int64_t source_id;
    int64_t target_id;
    const char *type;            /* CALLS, HTTP_CALLS, IMPORTS, ... */
    const char *properties_json; /* JSON string, NULL → "{}" */
} cbm_edge_t;

typedef struct {
    const char *name;
    const char *indexed_at; /* ISO 8601 */
    const char *root_path;
} cbm_project_t;

typedef struct {
    const char *project;
    const char *rel_path;
    const char *sha256;
    int64_t mtime_ns;
    int64_t size;
} cbm_file_hash_t;

/* Find nodes overlapping a line range in a file (excludes Module/Package). */
int cbm_store_find_nodes_by_file_overlap(cbm_store_t *s, const char *project, const char *file_path,
                                         int start_line, int end_line, cbm_node_t **out,
                                         int *count);

/* Find nodes whose qualified_name ends with the given suffix (dot-boundary). */
int cbm_store_find_nodes_by_qn_suffix(cbm_store_t *s, const char *project, const char *suffix,
                                      cbm_node_t **out, int *count);

/* Get CALLS degree of a node (inbound and outbound). */
void cbm_store_node_degree(cbm_store_t *s, int64_t node_id, int *in_deg, int *out_deg);

/* Get distinct file paths for a project. Caller must free each out[i] and out itself.
 * Returns CBM_STORE_OK or CBM_STORE_ERR. */
int cbm_store_list_files(cbm_store_t *s, const char *project, char ***out, int *count);

/* Read/write the persisted index-format identity (PRAGMA user_version). A DB
 * written before the mechanism existed reads back 0. The setter WRITES, so it
 * needs a read-write connection (never call it from configure_pragmas). */
int cbm_store_get_format_version(cbm_store_t *s, int *out);
int cbm_store_set_format_version(cbm_store_t *s, int version);

/* The branch a database was built for is the project's Branch node
 * (QN "<project>.__branch__.<slug>", see git_context.h). get copies its
 * qualified name and display name (either buffer may be NULL) and returns
 * CBM_STORE_NOT_FOUND when the graph has no Branch node. set rewrites that
 * node in place — same id, so HAS_BRANCH keeps pointing at it — with the
 * edge's properties (recreating the edge from the Project node when it is
 * missing) and the node's full-text entry, in one transaction; an
 * incremental run reuses the stored structure and would otherwise keep the
 * branch of whichever run last rebuilt it. set WRITES. */
int cbm_store_get_branch(cbm_store_t *s, const char *project, char *qn_buf, size_t qn_sz,
                         char *name_buf, size_t name_sz);
int cbm_store_set_branch(cbm_store_t *s, const char *project, const char *qn, const char *name,
                         const char *props_json);
/* SHA-256 over the project's (rel_path, source digest) rows in file_hashes,
 * in path order: identical for identical indexed sources, different after
 * any source change. Not mtimes. One indexed scan of file_hashes. */
bool cbm_store_content_fingerprint(cbm_store_t *s, const char *project, char out[65]);

/* get, with qualified name, display name and properties (any may be NULL)
 * each in its own allocation, however long a branch name makes them. */
int cbm_store_get_branch_dup(cbm_store_t *s, const char *project, char **qn, char **name,
                             char **props);
/* True when the project has a Branch node and it, and every HAS_BRANCH edge,
 * already carry exactly these values, and the node has its HAS_BRANCH edge
 * whenever a Project node exists (set would change nothing). */
bool cbm_store_branch_is(cbm_store_t *s, const char *project, const char *qn, const char *name,
                         const char *props_json);
/* get, plus the node's properties: the git identity it was built from
 * (cbm_git_context_props_json). */
int cbm_store_get_branch_props(cbm_store_t *s, const char *project, char *qn_buf, size_t qn_sz,
                               char *name_buf, size_t name_sz, char *props_buf, size_t props_sz);

/* Get caller/callee names for a node (CALLS/HTTP_CALLS/ASYNC_CALLS edges).
 * Returns 0 on success. Caller must free each out_callers[i]/out_callees[i]
 * and the arrays themselves. */
int cbm_store_node_neighbor_names(cbm_store_t *s, int64_t node_id, int limit, char ***out_callers,
                                  int *caller_count, char ***out_callees, int *callee_count);

/* Batch count in/out degree for multiple nodes.
 * edge_type: filter by edge type (e.g. "CALLS"), or NULL/"" for all types.
 * out_in[i] and out_out[i] receive the in/out degree for node_ids[i].
 * Returns CBM_STORE_OK or CBM_STORE_ERR. */
int cbm_store_batch_count_degrees(cbm_store_t *s, const int64_t *node_ids, int id_count,
                                  const char *edge_type, int *out_in, int *out_out);

/* Upsert file hashes in batch. */
int cbm_store_upsert_file_hash_batch(cbm_store_t *s, const cbm_file_hash_t *hashes, int count);

/* Find edges whose properties contain a url_path matching the keyword. */
int cbm_store_find_edges_by_url_path(cbm_store_t *s, const char *project, const char *keyword,
                                     cbm_edge_t **out, int *count);

/* Restore database from another store (backup API). */
int cbm_store_restore_from(cbm_store_t *dst, cbm_store_t *src);

/* ── Search ─────────────────────────────────────────────────────── */

typedef struct {
    const char *project;
    const char *label;        /* NULL = any label */
    const char *name_pattern; /* regex on name, NULL = any */
    const char *qn_pattern;   /* regex on qualified_name, NULL = any */
    const char *file_pattern; /* glob on file_path, NULL = any */
    const char *relationship; /* edge type filter, NULL = any */
    const char *direction;    /* "inbound" / "outbound" / "any", NULL = any */
    int min_degree;           /* -1 = no filter (default), 0+ = minimum */
    int max_degree;           /* -1 = no filter (default), 0+ = maximum */
    int limit;                /* 0 = default (10) */
    int offset;
    bool exclude_entry_points;
    bool include_connected;
    const char *sort_by; /* "relevance" / "name" / "degree", NULL = relevance */
    bool case_sensitive;
    const char **exclude_labels; /* NULL-terminated array, or NULL */
} cbm_search_params_t;

typedef struct {
    cbm_node_t node;
    int in_degree;
    int out_degree;
    /* connected_names: allocated array of strings, count in connected_count */
    const char **connected_names;
    int connected_count;
} cbm_search_result_t;

typedef struct {
    cbm_search_result_t *results;
    int count;
    int total; /* total before pagination */
} cbm_search_output_t;

/* ── Traversal ──────────────────────────────────────────────────── */

typedef struct {
    cbm_node_t node;
    int hop; /* BFS depth from root */
} cbm_node_hop_t;

typedef struct {
    const char *from_name;
    const char *to_name;
    const char *type;
    double confidence;
    int64_t source_id; /* edge endpoints — let callers match an edge to a hop node */
    int64_t target_id;
    const char *properties_json; /* raw edge properties (carries CALLS arg expressions) */
} cbm_edge_info_t;

typedef struct {
    cbm_node_t root;
    cbm_node_hop_t *visited;
    int visited_count;
    cbm_edge_info_t *edges;
    int edge_count;
    /* True when trail expansion hit its recursive-row safety budget. */
    bool truncated;
} cbm_traverse_result_t;

/* ── Schema introspection ───────────────────────────────────────── */

typedef struct {
    const char *label;
    int count;
    char **properties; /* distinct property keys for this label (base + JSON) */
    int property_count;
} cbm_label_count_t;

typedef struct {
    const char *type;
    int count;
    char **properties; /* distinct property keys for this edge type (base + JSON) */
    int property_count;
} cbm_type_count_t;

typedef struct {
    cbm_label_count_t *node_labels;
    int node_label_count;
    cbm_type_count_t *edge_types;
    int edge_type_count;
    /* relationship patterns like "(Function)-[CALLS]->(Function) [123x]" */
    const char **rel_patterns;
    int rel_pattern_count;
    const char **sample_func_names;
    int sample_func_count;
    const char **sample_class_names;
    int sample_class_count;
    const char **sample_qns;
    int sample_qn_count;
} cbm_schema_info_t;

/* ── Lifecycle ──────────────────────────────────────────────────── */

/* Open an in-memory database (for testing). */
cbm_store_t *cbm_store_open_memory(void);

/* Open a file-backed database at the given path. Creates if needed. */
cbm_store_t *cbm_store_open_path(const char *db_path);

/* cbm_store_open_path, read-write, on an existing database only: NULL when
 * there is no file at db_path, never an empty new one. */
cbm_store_t *cbm_store_open_path_existing(const char *db_path);

/* Open an existing file-backed database for querying only. Opened READ-ONLY
 * (no SQLITE_OPEN_CREATE, no write pragmas) so queries never mutate the DB and
 * work on a read-only file / filesystem. Returns NULL if the file does not
 * exist — never creates a new .db file — and when another connection holds the
 * file locked past a bounded wait. A file that cannot be read for any other
 * reason (a read-only place, damage) is opened with immutable=1. */
cbm_store_t *cbm_store_open_path_query(const char *db_path);

/* cbm_store_open_path_query with the wait for a writer's lock in busy_ms.
 * *busy (may be NULL) tells a locked database from an absent one. */
cbm_store_t *cbm_store_open_path_query_wait(const char *db_path, int busy_ms, bool *busy);
#ifdef CBM_ENABLE_TEST_SEAMS
bool cbm_store_probe_allows_immutable_for_testing(int rc);
#endif

/* cbm_store_open_path_query on a project's live cache database, holding the
 * file's reader gate (cbm_db_read_gate_acquire, shared) until close: the
 * cache expiry sweep does not move a database a connection reads. The gate
 * is taken before the open, so a database moved meanwhile is not found.
 * NULL, too, when the gate stays held exclusive past its wait (a move in
 * progress). *busy as in cbm_store_open_path_query_wait. */
cbm_store_t *cbm_store_open_path_reader(const char *db_path, bool *busy);

/* The reader gate for a store opened without one (the fallback scan learns
 * which file it keeps only after reading it). False when the file left its
 * path before the gate was taken (the connection reads a moved database),
 * also when another file has taken that path since (a restore or re-index
 * after the move: the open's device and inode no longer match the path's),
 * or when the gate stays held exclusive past its wait (a move in progress). */
bool cbm_store_hold_read_gate(cbm_store_t *s);

/* The inode of the file this connection reads, as taken around its open.
 * False when that is unknown: no inode on the platform (Windows), a path
 * that could not be stat'ed, or a path that changed files during the open
 * (the connection may then read either file). */
bool cbm_store_open_inode(const cbm_store_t *s, uint64_t *ino);

/* On-disk path of a file-backed store, or NULL for an in-memory (:memory:)
 * store. The returned pointer is owned by the store. */
const char *cbm_store_db_path(const cbm_store_t *s);

/* Check database integrity. Returns true if the DB passes basic sanity checks
 * (projects table has correct types, no corruption indicators).
 * Returns false if corruption is detected — caller should delete and re-index. */
bool cbm_store_check_integrity(cbm_store_t *s);
/* True when the edges table carries the #768 local_name_gen discriminator,
 * the schema a read-write open (cbm_store_open_path) requires. A pre-#768
 * store still serves read-only queries but refuses every write open until it
 * is reindexed. Read-only: safe on a store opened for query. */
bool cbm_store_edges_schema_current(cbm_store_t *s);
/* Shallow check + PRAGMA quick_check — catches page-level corruption.
 * O(db size); use on rare paths (artifact import), not hot opens. */
bool cbm_store_check_integrity_deep(cbm_store_t *s);

/* Outcome of a quarantine-grade integrity check. Used to decide whether a DB
 * that failed the cheap open-time check should be quarantined (renamed to
 * .corrupt and rebuilt) or left alone. See cbm_store_check_integrity_verdict.
 * Plain (unscoped) enum on purpose — this header is consumed from C. */
typedef enum {
    CBM_INTEGRITY_OK = 0,        /* DB is healthy */
    CBM_INTEGRITY_CORRUPT = 1,   /* DB is structurally damaged — safe to quarantine */
    CBM_INTEGRITY_TRANSIENT = 2, /* SQL/busy/IO error — NOT corruption, do NOT quarantine */
} cbm_integrity_verdict_t;

/* Full integrity verdict for the quarantine decision path.
 *
 * The plain cbm_store_check_integrity() returns a single bool and cannot
 * distinguish "the projects table has 99 rows" (real corruption) from
 * "sqlite3_prepare_v2 returned SQLITE_BUSY because another instance held the
 * writer lock" (a transient lock contention, #1206). Quarantining on the latter
 * is what makes concurrent MCP instances destroy each other's healthy DBs.
 *
 * This function runs the shallow check, then PRAGMA quick_check, and classifies
 * the failure mode so the caller can quarantine ONLY on confirmed corruption.
 * O(db size); use only on the recovery/quarantine path, not hot opens. */
cbm_integrity_verdict_t cbm_store_check_integrity_verdict(cbm_store_t *s);

/* Open database for a named project in the default cache dir. */
cbm_store_t *cbm_store_open(const char *project);

/* Close the store and free all resources. NULL-safe. */
void cbm_store_close(cbm_store_t *s);

/* Reset every statement still holding a read open. Cached statements are
 * reset on their next use, not after the last row, so a long-lived connection
 * otherwise keeps reading the snapshot of its last query and never sees a
 * later in-place write (a Branch-node stamp, an ADR) by another connection.
 * Call between requests only, never while a caller is stepping a statement. */
void cbm_store_end_reads(cbm_store_t *s);

/* Get the underlying sqlite3 handle (for testing only). */
struct sqlite3 *cbm_store_get_db(cbm_store_t *s);

/* sqlite3_open_v2 for a file path: on Windows a path past MAX_PATH goes in
 * its extended-length form (\\?\...), which SQLite's VFS accepts but never
 * adds. Every open of a cache database goes through this. */
int cbm_store_sqlite_open(const char *path, struct sqlite3 **db, int flags);

/* A read-only open for previews that must leave the cache as it was. A
 * read-only connection to a WAL database still creates its -shm (and can
 * create its -wal) when they are absent, as after a clean close; a WAL
 * database without a -wal is opened immutable instead, which reads the main
 * file alone and is exact then. One whose -wal exists opens read-only as
 * cbm_store_sqlite_open does, since immutable would ignore committed frames
 * (it may then rebuild a missing -shm, which SQLite can always recreate). */
int cbm_store_sqlite_open_inspect(const char *path, struct sqlite3 **db);

/* Get the last error message (static string, valid until next call). */
const char *cbm_store_error(cbm_store_t *s);

/* ── Transaction ────────────────────────────────────────────────── */

/* Begin a transaction. Returns CBM_STORE_OK on success. */
int cbm_store_begin(cbm_store_t *s);

/* Commit the current transaction. */
int cbm_store_commit(cbm_store_t *s);

/* Rollback the current transaction. */
int cbm_store_rollback(cbm_store_t *s);

/* Read batch: run the reads that follow in one deferred read transaction,
 * renewed every 100 ms so a writer is never held back longer, instead of one
 * lock round trip per statement. Begin returns false (and does nothing) when
 * a transaction is already open. For read-only work only; end it before any
 * write or transaction on the same store. Close ends it. */
bool cbm_store_read_batch_begin(cbm_store_t *s);
void cbm_store_read_batch_end(cbm_store_t *s);
/* Test seam: make an open read batch due for renewal at its next statement. */
void cbm_store_read_batch_expire_for_test(cbm_store_t *s);

/* ── Bulk write optimization ────────────────────────────────────── */

/* Tune pragmas for bulk write throughput (synchronous=OFF, large cache).
 * WAL journal mode is preserved throughout for crash safety. */
int cbm_store_begin_bulk(cbm_store_t *s);

/* Restore normal pragmas (synchronous=NORMAL, the 64 MiB read-write cache)
 * after bulk writes. */
int cbm_store_end_bulk(cbm_store_t *s);

/* Drop user indexes for faster bulk inserts. */
int cbm_store_drop_indexes(cbm_store_t *s);

/* Recreate user indexes after bulk inserts. */
int cbm_store_create_indexes(cbm_store_t *s);

/* ── WAL / Checkpoint ───────────────────────────────────────────── */

/* Force WAL checkpoint + PRAGMA optimize. */
int cbm_store_checkpoint(cbm_store_t *s);

/* Resolve the mmap_size pragma value applied to on-disk stores from the
 * CBM_SQLITE_MMAP_SIZE environment variable. Defaults to 67108864 (64 MB)
 * when the variable is unset, malformed, or partially numeric. Negative
 * values clamp to 0 (which disables mmap and reverts to read()/pread()
 * I/O — recoverable SQLITE_IOERR instead of SIGBUS when concurrent
 * processes truncate the DB file under live mappings). Exposed for
 * testability. */
int64_t cbm_store_resolve_mmap_size(void);

/* Resolve the journal_size_limit pragma applied to on-disk write
 * connections (#1083) from CBM_SQLITE_JOURNAL_SIZE_LIMIT, in bytes.
 * Defaults to 268435456 (256 MiB) when unset or malformed; a negative value
 * gives -1 (no limit, SQLite's default). Exposed for testability. */
int64_t cbm_store_resolve_journal_size_limit(void);

/* The journal_size_limit of this connection, in bytes; -1 = unlimited. The
 * pragma is per connection and not persisted. */
int64_t cbm_store_journal_size_limit(cbm_store_t *s);

/* ── Dump / Restore ─────────────────────────────────────────────── */

/* Dump in-memory database to a file. */
int cbm_store_dump_to_file(cbm_store_t *s, const char *dest_path);

/* ── Project CRUD ───────────────────────────────────────────────── */

int cbm_store_upsert_project(cbm_store_t *s, const char *name, const char *root_path);
int cbm_store_get_project(cbm_store_t *s, const char *name, cbm_project_t *out);
int cbm_store_list_projects(cbm_store_t *s, cbm_project_t **out, int *count);
int cbm_store_delete_project(cbm_store_t *s, const char *name);

/* ── Node CRUD ──────────────────────────────────────────────────── */

/* Upsert a single node. Returns node ID (>0) or CBM_STORE_ERR. */
int64_t cbm_store_upsert_node(cbm_store_t *s, const cbm_node_t *n);

/* Upsert nodes in batch. out_ids must have room for count entries. */
int cbm_store_upsert_node_batch(cbm_store_t *s, const cbm_node_t *nodes, int count,
                                int64_t *out_ids);

/* Find node by primary key. Returns CBM_STORE_OK or CBM_STORE_NOT_FOUND. */
int cbm_store_find_node_by_id(cbm_store_t *s, int64_t id, cbm_node_t *out);

/* Find node by project + qualified_name. */
int cbm_store_find_node_by_qn(cbm_store_t *s, const char *project, const char *qn, cbm_node_t *out);

/* Find node by qualified_name only (no project filter — QNs are globally unique). */
int cbm_store_find_node_by_qn_any(cbm_store_t *s, const char *qn, cbm_node_t *out);

/* Find nodes by name (exact match). Returns allocated array, caller frees. */
int cbm_store_find_nodes_by_name(cbm_store_t *s, const char *project, const char *name,
                                 cbm_node_t **out, int *count);

/* Nodes whose name starts with `prefix` and is longer than it (at most
 * `limit`), by an index range. Returns allocated array, caller frees. */
int cbm_store_find_nodes_by_name_prefix(cbm_store_t *s, const char *project, const char *prefix,
                                        int limit, cbm_node_t **out, int *count);

/* Find nodes by name across all projects. Returns allocated array, caller frees. */
int cbm_store_find_nodes_by_name_any(cbm_store_t *s, const char *name, cbm_node_t **out,
                                     int *count);

/* Find nodes by label. */
/* Find ALL nodes in a project. Returns an allocated array; caller frees with
 * cbm_store_free_nodes. */
int cbm_store_find_nodes(cbm_store_t *s, const char *project, cbm_node_t **out, int *count);

int cbm_store_find_nodes_by_label(cbm_store_t *s, const char *project, const char *label,
                                  cbm_node_t **out, int *count);

/* Find nodes by file path. */
int cbm_store_find_nodes_by_file(cbm_store_t *s, const char *project, const char *file_path,
                                 cbm_node_t **out, int *count);

/* Streamed node scan: the rows of cbm_store_find_nodes (label NULL) or
 * cbm_store_find_nodes_by_label, in the same order, a batch at a time. Pages
 * are keyset queries along the eager query's index, and no read lock is held
 * between calls. open returns NULL on error. next fills out[0..max) and sets
 * *count; a count of 0 means the scan is exhausted. The caller frees each
 * returned node with cbm_node_free_fields. A failed read returns
 * CBM_STORE_ERR with no rows from that call and ends the scan;
 * cbm_store_error() names the failure. paged is false when the eager query's
 * plan is not the one the pages reproduce: the scan then hands out the eager
 * scan's rows (same order, no memory saving). Close the scan before closing
 * the store. */
typedef struct cbm_store_node_scan cbm_store_node_scan_t;
cbm_store_node_scan_t *cbm_store_node_scan_open(cbm_store_t *s, const char *project,
                                                const char *label);
int cbm_store_node_scan_next(cbm_store_node_scan_t *scan, cbm_node_t *out, int max, int *count);
bool cbm_store_node_scan_paged(const cbm_store_node_scan_t *scan);
void cbm_store_node_scan_close(cbm_store_node_scan_t *scan);
#ifdef CBM_ENABLE_TEST_SEAMS
/* One-shot fault: after this many successful pages (of any scan), the next
 * page fails like a SQLite step error; -1 disables the seam. */
void cbm_store_node_scan_test_fail_page_after(int successful_pages);
#endif

/* Batch lookup: map qualified names → node IDs.
 * qns[i] is resolved; out_ids[i] receives the ID or 0 if not found.
 * Returns number of QNs actually found, or CBM_STORE_ERR. */
int cbm_store_find_node_ids_by_qns(cbm_store_t *s, const char *project, const char **qns,
                                   int qn_count, int64_t *out_ids);

/* Count nodes in project. Returns count or CBM_STORE_ERR. */
int cbm_store_count_nodes(cbm_store_t *s, const char *project);

int cbm_store_count_nodes_scoped(cbm_store_t *s, const char *project, const char *path);

int cbm_store_count_edges_scoped(cbm_store_t *s, const char *project, const char *path);

/* True when path is a non-empty scope after normalization (issue #604). */
bool cbm_store_arch_path_scoped(const char *path);

/* When scoped, writes normalized directory prefix into norm_out. Returns false if unscoped. */
bool cbm_store_normalize_arch_path(const char *path, char *norm_out, size_t norm_sz);

/* True when architecture aspect `name` belongs to the "overview" subset:
 * every aspect EXCEPT the large per-file listing (file_tree). Shared by both
 * aspect gates — want_aspect (store.c) and aspect_wanted (mcp.c) — so the
 * two sites cannot drift. */
bool cbm_store_arch_aspect_in_overview(const char *name);

/* Delete all nodes for a project (cascade deletes edges). */
int cbm_store_delete_nodes_by_project(cbm_store_t *s, const char *project);

/* Delete nodes by file path. */
int cbm_store_delete_nodes_by_file(cbm_store_t *s, const char *project, const char *file_path);

/* Delete nodes by label. */
int cbm_store_delete_nodes_by_label(cbm_store_t *s, const char *project, const char *label);

/* ── Edge CRUD ──────────────────────────────────────────────────── */

/* Insert or update edge. Returns edge ID (>0) or CBM_STORE_ERR. */
int64_t cbm_store_insert_edge(cbm_store_t *s, const cbm_edge_t *e);

/* Insert edges in batch. */
int cbm_store_insert_edge_batch(cbm_store_t *s, const cbm_edge_t *edges, int count);

/* Fetch all CALLS edges among Function/Method nodes for a project as parallel
 * (source_id, target_id) arrays (caller frees both). For SCC / cycle analysis.
 * Stops at max_edges and sets *truncated — never a silent cap. Returns
 * CBM_STORE_OK (or _ERR); *count is the number returned. */
int cbm_store_fetch_call_edges(cbm_store_t *s, const char *project, int max_edges,
                               int64_t **out_src, int64_t **out_tgt, int *count, bool *truncated);

/* Find edges by source node. */
int cbm_store_find_edges_by_source(cbm_store_t *s, int64_t source_id, cbm_edge_t **out, int *count);

/* Find edges by target node. */
int cbm_store_find_edges_by_target(cbm_store_t *s, int64_t target_id, cbm_edge_t **out, int *count);

/* Find edges by source + type. */
int cbm_store_find_edges_by_source_type(cbm_store_t *s, int64_t source_id, const char *type,
                                        cbm_edge_t **out, int *count);

/* Find edges by target + type. */
int cbm_store_find_edges_by_target_type(cbm_store_t *s, int64_t target_id, const char *type,
                                        cbm_edge_t **out, int *count);

/* Find all edges of a type in project. */
int cbm_store_find_edges_by_type(cbm_store_t *s, const char *project, const char *type,
                                 cbm_edge_t **out, int *count);

/* Count all edges in project. */
int cbm_store_count_edges(cbm_store_t *s, const char *project);

/* Count edges of given type. */
int cbm_store_count_edges_by_type(cbm_store_t *s, const char *project, const char *type);

/* Delete all edges for a project. */
int cbm_store_delete_edges_by_project(cbm_store_t *s, const char *project);

/* Delete edges by type. */
int cbm_store_delete_edges_by_type(cbm_store_t *s, const char *project, const char *type);

/* ── File hash CRUD ─────────────────────────────────────────────── */

int cbm_store_upsert_file_hash(cbm_store_t *s, const char *project, const char *rel_path,
                               const char *sha256, int64_t mtime_ns, int64_t size);

int cbm_store_get_file_hashes(cbm_store_t *s, const char *project, cbm_file_hash_t **out,
                              int *count);

/* Read one persisted file identity without allocating the project-wide hash
 * table. `sha256_out` must have room for at least 65 bytes. Returns
 * CBM_STORE_NOT_FOUND when the exact (project, rel_path) row is absent. */
int cbm_store_get_file_hash(cbm_store_t *s, const char *project, const char *rel_path,
                            char *sha256_out, size_t sha256_out_size, int64_t *mtime_ns,
                            int64_t *size);

int cbm_store_delete_file_hash(cbm_store_t *s, const char *project, const char *rel_path);

int cbm_store_delete_file_hashes(cbm_store_t *s, const char *project);

/* ── Index coverage (#963) ──────────────────────────────────────── */

/* One best-effort coverage row: a file the indexer could not fully cover.
 * kind "parse_partial" = indexed but the parse tree had ERROR/MISSING regions
 * (detail = 1-based line ranges "12-40,88-90", optionally ending ",+<N>" when
 * the producer's cap dropped N ranges); "parse_unusable" = indexed, but one
 * range covers 80%+ of the file (same detail shape); skip kinds "read"/"extract"/
 * "oversized" = not indexed at all (detail = reason). Stored in the separate
 * index_coverage table — coverage is metadata ABOUT the graph, never mixed
 * into the graph itself. */
typedef struct {
    const char *rel_path;
    const char *kind;
    const char *detail;
} cbm_coverage_row_t;

/* Replace the project's coverage rows in one transaction, then prune rows for
 * files absent from file_hashes (deleted from the repo). Call AFTER hashes
 * were persisted for the run. */
int cbm_store_coverage_replace(cbm_store_t *s, const char *project, const cbm_coverage_row_t *rows,
                               int count);

/* Fetch all coverage rows (ordered by rel_path). Caller frees via
 * cbm_store_free_coverage. */
int cbm_store_coverage_get(cbm_store_t *s, const char *project, cbm_coverage_row_t **out,
                           int *count);

/* Name of the derived miss-graph shadow project ("<project>::missed").
 * cbm_store_coverage_replace materializes the coverage rows as a file-
 * structure graph (Project → Folder → File{kind, detail}) under this project
 * name — queryable via the normal cypher path without touching the real
 * project's graph. */
void cbm_store_coverage_shadow_project(char *dst, size_t dstsz, const char *project);

void cbm_store_free_coverage(cbm_coverage_row_t *rows, int count);

/* ── Stored definitions of a file ───────────────────────────────── */

/* One opaque record per file (src/pipeline/file_defs.h). `data` is borrowed. */
typedef struct {
    const char *rel_path;
    const void *data;
    int len;
    int raw_len; /* of the uncompressed record */
} cbm_file_defs_row_t;

/* Replace the project's records in one transaction. */
int cbm_store_file_defs_replace(cbm_store_t *s, const char *project,
                                const cbm_file_defs_row_t *rows, int count);

/* Call `fn` for each record, in rel_path order; what it gets is borrowed. */
typedef void (*cbm_file_defs_fn)(const char *rel_path, const void *data, int len, int raw_len,
                                 void *userdata);
int cbm_store_file_defs_each(cbm_store_t *s, const char *project, cbm_file_defs_fn fn,
                             void *userdata);

/* ── Search ─────────────────────────────────────────────────────── */

int cbm_store_search(cbm_store_t *s, const cbm_search_params_t *params, cbm_search_output_t *out);

/* Free a search output's allocated memory. */
void cbm_store_search_free(cbm_search_output_t *out);

/* ── Traversal ──────────────────────────────────────────────────── */

int cbm_store_bfs(cbm_store_t *s, int64_t start_id, const char *direction, const char **edge_types,
                  int edge_type_count, int max_depth, int max_results, cbm_traverse_result_t *out);

/* Apply an output-file predicate before the result cap. Reachability and hop
 * counts still include excluded transit nodes; the predicate does not prune
 * traversal. The callback borrows the path and must not mutate this store.
 * At most max_results accepted rows and max_examined candidate rows are
 * inspected. One extra proves either result or candidate-scan truncation.
 * max_examined must be positive and less than INT32_MAX; it also applies
 * when filter is null (which accepts every candidate). */
typedef bool (*cbm_bfs_file_filter_fn)(const char *file_path, void *context);
int cbm_store_bfs_filtered(cbm_store_t *s, int64_t start_id, const char *direction,
                           const char **edge_types, int edge_type_count, int max_depth,
                           int max_results, int max_examined, cbm_bfs_file_filter_fn filter,
                           void *context, cbm_traverse_result_t *out);

/* Variable-length Cypher traversal with relationship-trail semantics: a path
 * may not reuse the same edge id, so a self-loop cannot pad a walk out to an
 * arbitrary length. Bounds the recursive CTE and sets out->truncated when that
 * budget was hit. Shared BFS (above) keeps plain node-reachability semantics.
 *
 * min_depth is enforced in SQL, not by the caller: rows are DISTINCT
 * (node, hop), so filtering afterwards would let a wide shallow layer spend the
 * whole max_results budget on rows the caller then discards. */
int cbm_store_bfs_trail(cbm_store_t *s, int64_t start_id, const char *direction,
                        const char **edge_types, int edge_type_count, int min_depth, int max_depth,
                        int max_results, cbm_traverse_result_t *out);

/* Multi-source BFS from ALL seed ids at once (one CTE, temp-table anchored).
 * Seeds are EXCLUDED from the result (impact semantics); MIN(hop) across the
 * seed set; canonical (hop,id) order; *truncated set when the max_results
 * memory-safety ceiling was hit (counting is otherwise uncapped). */
int cbm_store_bfs_multi(cbm_store_t *s, const int64_t *seed_ids, int seed_count,
                        const char *direction, const char **edge_types, int edge_type_count,
                        int max_depth, int max_results, cbm_traverse_result_t *out,
                        bool *truncated);

/* Free a traverse result's allocated memory. */
void cbm_store_traverse_free(cbm_traverse_result_t *out);

/* ── Impact analysis ────────────────────────────────────────────── */

typedef enum {
    CBM_RISK_CRITICAL = 0,
    CBM_RISK_HIGH = 1,
    CBM_RISK_MEDIUM = 2,
    CBM_RISK_LOW = 3,
} cbm_risk_level_t;

/* Map BFS hop depth to risk level. */
cbm_risk_level_t cbm_hop_to_risk(int hop);

/* String representation of risk level. */
const char *cbm_risk_label(cbm_risk_level_t level);

typedef struct {
    int critical;
    int high;
    int medium;
    int low;
    int total;
    bool has_cross_service;
} cbm_impact_summary_t;

/* Build impact summary from visited hops and edges. */
cbm_impact_summary_t cbm_build_impact_summary(const cbm_node_hop_t *hops, int hop_count,
                                              const cbm_edge_info_t *edges, int edge_count);

/* Deduplicate BFS hops, keeping minimum hop per node ID.
 * Returns allocated array and count via out params. Caller frees result. */
int cbm_deduplicate_hops(const cbm_node_hop_t *hops, int hop_count, cbm_node_hop_t **out,
                         int *out_count);

/* ── Schema ─────────────────────────────────────────────────────── */

int cbm_store_get_schema(cbm_store_t *s, const char *project, cbm_schema_info_t *out);

/* Like cbm_store_get_schema but skips per-label/per-type JSON property-key
 * discovery (json_each scans over every row) — for callers that only need
 * label/type counts, e.g. get_architecture. */
int cbm_store_get_schema_counts(cbm_store_t *s, const char *project, cbm_schema_info_t *out);

int cbm_store_get_schema_counts_scoped(cbm_store_t *s, const char *project, const char *path,
                                       cbm_schema_info_t *out);

/* Free a schema info's allocated memory. */
void cbm_store_schema_free(cbm_schema_info_t *out);

/* ── Architecture ───────────────────────────────────────────────── */

typedef struct {
    const char *language;
    int file_count;
} cbm_language_count_t;

typedef struct {
    const char *name;
    int node_count;
    int fan_in;
    int fan_out;
} cbm_package_summary_t;

typedef struct {
    const char *name;
    const char *qualified_name;
    const char *file;
} cbm_entry_point_t;

typedef struct {
    const char *method;
    const char *path;
    const char *handler;
} cbm_route_info_t;

typedef struct {
    const char *name;
    const char *qualified_name;
    int fan_in;
} cbm_hotspot_t;

typedef struct {
    const char *from;
    const char *to;
    int call_count;
} cbm_cross_pkg_boundary_t;

typedef struct {
    const char *from;
    const char *to;
    const char *type;
    int count;
} cbm_service_link_t;

typedef struct {
    const char *name;
    const char *layer;
    const char *reason;
} cbm_package_layer_t;

typedef struct {
    int id;
    const char *label;
    int members;
    double cohesion;
    const char **top_nodes;
    int top_node_count;
    const char **packages;
    int package_count;
    const char **edge_types;
    int edge_type_count;
} cbm_cluster_info_t;

typedef struct {
    const char *path;
    const char *type; /* "dir" or "file" */
    int children;
} cbm_file_tree_entry_t;

typedef struct {
    /* Pointers first to minimize padding */
    cbm_language_count_t *languages;
    cbm_package_summary_t *packages;
    cbm_entry_point_t *entry_points;
    cbm_route_info_t *routes;
    cbm_hotspot_t *hotspots;
    cbm_cross_pkg_boundary_t *boundaries;
    cbm_service_link_t *services;
    cbm_package_layer_t *layers;
    cbm_cluster_info_t *clusters;
    cbm_file_tree_entry_t *file_tree;
    /* Counts after pointers */
    int language_count;
    int package_count;
    int entry_point_count;
    int route_count;
    int hotspot_count;
    int boundary_count;
    int service_count;
    int layer_count;
    int cluster_count;
    int file_tree_count;
} cbm_architecture_info_t;

int cbm_store_get_architecture(cbm_store_t *s, const char *project, const char *path,
                               const char **aspects, int aspect_count,
                               cbm_architecture_info_t *out);
void cbm_store_architecture_free(cbm_architecture_info_t *out);

/* ── Session brief inputs ──────────────────────────────────────────
 * JSON {nodes, edges, languages[], packages[], central[]} for the SessionStart
 * architecture brief, computed once per index run (seconds on multi-million-
 * node graphs) and read back by the hook with one row lookup. */
int cbm_store_session_brief_compute(cbm_store_t *s, const char *project, char **json_out);
int cbm_store_session_brief_put(cbm_store_t *s, const char *project, const char *json);
/* CBM_STORE_OK with *json_out (caller frees), or CBM_STORE_NOT_FOUND when no
 * brief is stored (including databases written before the table existed). */
int cbm_store_session_brief_get(cbm_store_t *s, const char *project, char **json_out);
/* max(nodes.id): an O(log n) upper bound on the node count, for size gates
 * that must not pay a COUNT(*) over millions of rows. */
int64_t cbm_store_node_id_ceiling(cbm_store_t *s);

/* ── ADR (Architecture Decision Record) ────────────────────────── */

#define CBM_ADR_MAX_LENGTH 8000

typedef struct {
    const char *project;
    const char *content;
    const char *created_at;
    const char *updated_at;
} cbm_adr_t;

int cbm_store_adr_store(cbm_store_t *s, const char *project, const char *content);
int cbm_store_adr_get(cbm_store_t *s, const char *project, cbm_adr_t *out);
int cbm_store_adr_delete(cbm_store_t *s, const char *project);
int cbm_store_adr_update_sections(cbm_store_t *s, const char *project, const char **keys,
                                  const char **values, int count, cbm_adr_t *out);
void cbm_store_adr_free(cbm_adr_t *adr);

/* ADR section parsing/rendering (pure functions, no store needed) */

enum { PROPS_MAX = 16 };

typedef struct {
    char *keys[PROPS_MAX];
    char *values[PROPS_MAX];
    int count;
} cbm_adr_sections_t;

cbm_adr_sections_t cbm_adr_parse_sections(const char *content);
char *cbm_adr_render(const cbm_adr_sections_t *sections);
int cbm_adr_validate_content(const char *content, char *errbuf, int errbuf_size);
int cbm_adr_validate_section_keys(const char **keys, int count, char *errbuf, int errbuf_size);
void cbm_adr_sections_free(cbm_adr_sections_t *s);

/* ── Search helpers (exposed for testing) ───────────────────────── */

/* Convert a glob pattern to SQL LIKE pattern. Caller must free result. */
char *cbm_glob_to_like(const char *pattern);

/* Extract literal substrings (>= 3 chars) from a regex pattern for LIKE pre-filtering.
 * Bails on alternation (|). Returns count of hints written to out[].
 * Each out[i] is malloc'd — caller must free each string. */
int cbm_extract_like_hints(const char *pattern, char **out, int max_out);

/* Literal prefix every match of an anchored POSIX ERE must begin with: the
 * plain printable-ASCII run after a leading '^', minus its last character when
 * a quantifier or escape follows it. Returns its length (written NUL-terminated
 * to out); 0 when the pattern is not anchored, contains '|', or starts with an
 * operator. Case is kept as written. */
int cbm_regex_anchored_prefix(const char *pattern, char *out, int out_sz);

/* Prepend (?i) to a regex pattern if not already present.
 * Returns a static buffer — do NOT free. */
const char *cbm_ensure_case_insensitive(const char *pattern);

/* Strip leading (?i) from a regex pattern.
 * Returns a static buffer — do NOT free. */
const char *cbm_strip_case_flag(const char *pattern);

/* ── Architecture helpers (exposed for testing) ────────────────── */

const char *cbm_qn_to_package(const char *qn);
const char *cbm_qn_to_top_package(const char *qn);
bool cbm_is_test_file_path(const char *fp);

/* Is a node test code: the path rule every consumer shares (cbm_is_test_path,
 * internal/cbm/helpers.h), or the is_test verdict extraction stored in its
 * properties, which also covers a test inside a production file (Rust's
 * `mod tests`). trace_path, inspect_symbol and semantic_query ask it. */
bool cbm_store_is_test_code(const char *file_path, const char *properties_json);
int cbm_store_find_architecture_docs(cbm_store_t *s, const char *project, char ***out, int *count);

/* ── Community detection (Leiden) ──────────────────────────────── */

typedef struct {
    int64_t src;
    int64_t dst;
} cbm_louvain_edge_t;

typedef struct {
    int64_t node_id;
    int community;
} cbm_louvain_result_t;

/* Multi-level Leiden community detection (Traag, Waltman & van Eck 2019,
 * arXiv:1810.08473): local moving + refinement + aggregation, repeated until
 * the partition can no longer be coarsened. Refinement guarantees every
 * reported community is internally connected. The resolution parameter
 * controls granularity (higher -> more, smaller communities); 1.0 is standard.
 * Allocates *out (length *out_count == node_count); the caller frees it. */
int cbm_leiden(const int64_t *nodes, int node_count, const cbm_louvain_edge_t *edges,
               int edge_count, double resolution, cbm_louvain_result_t **out, int *out_count);

/* Convenience wrapper: cbm_leiden with resolution 1.0. */
int cbm_louvain(const int64_t *nodes, int node_count, const cbm_louvain_edge_t *edges,
                int edge_count, cbm_louvain_result_t **out, int *out_count);

/* ── Memory management helpers ──────────────────────────────────── */

/* Free heap-allocated strings in a stack-allocated node (does NOT free the node itself). */
void cbm_node_free_fields(cbm_node_t *n);

/* Free heap-allocated strings in a stack-allocated project (does NOT free the project itself). */
void cbm_project_free_fields(cbm_project_t *p);

/* Free an array of nodes returned by find_nodes_by_* functions. */
void cbm_store_free_nodes(cbm_node_t *nodes, int count);

/* Free an array of edges returned by find_edges_by_* functions. */
void cbm_store_free_edges(cbm_edge_t *edges, int count);

/* Free an array of projects. */
void cbm_store_free_projects(cbm_project_t *projects, int count);

/* Free an array of file hashes. */
void cbm_store_free_file_hashes(cbm_file_hash_t *hashes, int count);

/* ── Vector search ───────────────────────────────────────────────── */

/* Result from vector similarity search. */
typedef struct {
    int64_t node_id;
    char *name;
    char *qualified_name;
    char *file_path;
    char *label;
    double score;
} cbm_vector_result_t;

/* Search callables and types for the query keywords (at most 32) with two
 * rankings fused by reciprocal rank: the stored vectors, by the minimum cosine
 * over the keywords, and BM25 over the keywords' own words. `score` is the
 * cosine when no word matched, the fused value otherwise; it orders the rows of
 * one answer and is not comparable between answers. Equal scores have a fixed
 * order that does not depend on node ids. Unless a keyword asks for tests, all
 * code comes before all tests.
 *
 * Bit k of *out_unmatched: neither ranking knows a word of keyword k, so it did
 * not take part; when that is every keyword the answer is empty.
 *
 * CBM_STORE_NOT_FOUND: the index carries no vectors (fast mode).
 * CBM_STORE_ERR: a table could not be read (cbm_store_error); never to be shown
 * as "no matches". Caller frees with cbm_store_free_vector_results. */
int cbm_store_vector_search(cbm_store_t *s, const char *project, const char **keywords,
                            int keyword_count, int limit, cbm_vector_result_t **out, int *out_count,
                            uint32_t *out_unmatched);

/* Free vector search results. */
void cbm_store_free_vector_results(cbm_vector_result_t *results, int count);

/* Count vectors for a project. */
int cbm_store_count_vectors(cbm_store_t *s, const char *project);

/* Execute an arbitrary SQL statement (pragmas, FTS5 maintenance, etc).
 * Returns CBM_STORE_OK on success. */
int cbm_store_exec(cbm_store_t *s, const char *sql);

/* Populate nodes_fts from the `nodes` table — the single writer for the BM25
 * index, so the column list (name, qualified_name, label, file_path, body) is
 * decided in exactly ONE place. A hand-written INSERT naming only the
 * identifier columns silently leaves `body` NULL for every node it writes.
 *
 * Always a wholesale rebuild: clears the index, then reindexes every node in
 * the database.
 *
 * Returns CBM_STORE_OK; CBM_STORE_NOT_FOUND when nodes_fts cannot be written at
 * all (FTS5 compiled out); CBM_STORE_ERR on a genuine write failure. */
int cbm_store_fts_rebuild(cbm_store_t *s);

#ifdef __cplusplus
}
#endif

#endif /* CBM_STORE_H */
