#include "pipeline/result_store.h"
#include <algorithm>
#include <atomic>
#include <iterator>
#include <vector>
/*
 * pipeline.c — Indexing pipeline orchestrator.
 *
 * Coordinates multi-pass indexing:
 *   1. Discover files
 *   2. Build structure (Project/Folder/Package/File nodes)
 *   3. Bulk load sources (read + LZ4 HC compress)
 *   4. Extract definitions (fused: extract + write nodes + build registry)
 *   5. Resolve imports, calls, usages, semantic edges
 *   6. Post-passes: tests, communities, HTTP links, git history
 *   7. Dump graph buffer to SQLite
 */
#include "foundation/constants.h"

enum { CBM_DIR_PERMS = 0755, PL_RING = 4, PL_RING_MASK = 3, PL_SEQ_PASSES = 6 };
#define PL_NSEC_PER_SEC 1000000000LL
#include "pipeline/pipeline.h"
#include "pipeline/artifact.h"
#include "pipeline/branch_slots.h"
#include "pipeline/pipeline_internal.h"
#include "pipeline/file_defs.h"
#include "pipeline/pass_lsp_cross.h"
#include "pipeline/worker_pool.h"
#include "graph_buffer/graph_buffer.h"
#include "git/git_context.h"
#include "store/store.h"
#include "discover/discover.h"
#include "discover/userconfig.h"
#include "foundation/platform.h"
#include "foundation/compat_fs.h"
#include "foundation/log.h"
#include "foundation/str_util.h"
#include "foundation/hash_table.h"
#include "foundation/compat.h"
#include "foundation/compat_thread.h"
#include "foundation/profile.h"
#include "foundation/mem.h"
#include "foundation/sha256.h"
#include "helpers.h" /* cbm_fqn_module_source_lang, cbm_fqn_module, cbm_fqn_folder */

#include <ctype.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "foundation/cbm_atomic.h"
#include <sys/stat.h>
#include <time.h>

static constexpr size_t PL_SOURCE_DIGEST_STRIDE = CBM_SHA256_HEX_LEN + 1;

static inline void *intptr_to_ptr(intptr_t v) {
    void *p;
    memcpy(&p, &v, sizeof(p));
    return p;
}

/* ── Global index lock ─────────────────────────────────────────── */
/* Serializes process-local extraction state. The separate DB lease below
 * excludes independent processes writing the same canonical database.
 * Atomic spinlock: 0 = free, 1 = locked. */
static atomic_int g_pipeline_busy = 0;

bool cbm_pipeline_try_lock(void) {
    return atomic_exchange(&g_pipeline_busy, 1) == 0;
}

#define LOCK_SPIN_NS 100000000 /* 100ms between lock retries */

void cbm_pipeline_lock(void) {
    while (atomic_exchange(&g_pipeline_busy, 1) != 0) {
        struct timespec ts = {0, LOCK_SPIN_NS};
        cbm_nanosleep(&ts, NULL);
    }
}

void cbm_pipeline_unlock(void) {
    atomic_store(&g_pipeline_busy, 0);
}

/* ── Internal state ──────────────────────────────────────────────── */

struct cbm_pipeline {
    char *repo_path;
    char *db_path;
    std::vector<cbm::FileDefs> *file_defs; /* what this full run stores; NULL before */
    /* Snapshot of the artifact export failure of THIS run (upstream #1665):
     * set only when the post-publish export fails, cleared at run start. The
     * MCP layer reads it to attribute a failed run to artifact export without
     * consulting cbm_artifact_export_last_error(), a global that can still
     * hold a PREVIOUS run's error. */
    char export_error[CBM_SZ_1K];
    /* The end-of-run branch stamp was needed and could not be written: the
     * database holds this checkout's graph under another branch's name, and
     * the run fails rather than let the next one park it as that branch. */
    bool stamp_failed;
    bool default_db_path;
    /* project_name comes from repo_path (no cbm_pipeline_set_project_name), so
     * the claim may replace it by the keyed name (cbm_project_name_for_root). */
    bool name_derived;
    char *name_collision_root; /* cbm_pipeline_name_collision_root */
    cbm_db_lease_t *index_lease;
    char *project_name;
    cbm_git_context_t git_ctx;
    char *branch_qn;
    cbm_index_mode_t mode;
    atomic_int cancelled;
    bool persistence; /* write .code-cortex/graph.db.zst after indexing */

    /* Indexing state (set during run) */
    cbm_gbuf_t *gbuf;
    cbm_registry_t *registry;

    /* Directory subtrees skipped during discovery (rel paths). Captured from
     * cbm_discover_ex so the MCP layer can report excluded subtrees (#411).
     * Owned by the pipeline; freed in cbm_pipeline_free. */
    char **excluded_dirs;
    int excluded_count;

    /* Individual files dropped by ignore rules during discovery (#963
     * "purposely not indexed" — by design, not failures). Stored entries are
     * capped in discovery; ignored_total keeps the uncapped count so
     * truncation stays explicit. Owned by the pipeline. */
    cbm_ignored_file_t *ignored_files;
    int ignored_count;
    int ignored_total;

    /* Per-file indexing failures (skipped files) surfaced via MCP/CLI/logfile
     * (Stage 2 / Track B). A skip is the expected handled outcome of a bad or
     * oversized file — the run still succeeds ("indexed"). Owned by the
     * pipeline; freed in cbm_pipeline_free. */
    cbm_file_error_t *file_errors;
    int file_errors_count;
    int file_errors_cap;

    /* User-defined extension overrides (loaded once per run) */
    cbm_userconfig_t *userconfig;

    /* Committed graph size at dump time (-1 = dump did not run). #334 gate axis. */
    int committed_nodes;
    int committed_edges;

    /* #769: set when a stale-format index was routed through the one-time
     * full rebuild, so the MCP response can surface the migration. */
    bool format_migration;

    /* ADR (project_summaries) captured before a full-reindex DB delete, so it
     * can be restored after the rebuild. NULL when no ADR existed. Issue #516. */
    char *saved_adr;
    /* Session brief of the database an incremental run is about to rebuild,
     * carried over when recomputing it would be too slow (see
     * pipeline_refresh_session_brief). */
    char *saved_brief;

    /* Per-branch databases (branch_slots.h). branch_keep < 1 disables
     * parking; the outcome of this run's switch is reported back. */
    int branch_keep;
    int64_t branch_budget;              /* bytes of parked slots per checkout; <= 0 no size cap */
    cbm_pipeline_indexed_fn on_indexed; /* run under the lease after success */
    void *on_indexed_ud;
    cbm_branch_switch_t branch_action;
    char *branch_from;  /* slug the database was built for; NULL unknown */
    int files_reparsed; /* source files extracted this run; -1 unknown */
    /* The database was recorded for another checkout than this run's: the
     * incremental pass must not trust size+mtime alone (see
     * pipeline_decide_content_check). */
    bool verify_content;
    /* The live database changed this run after the last artifact export of
     * the run (or with none): a restore, a dump, a stamp. Read at the end of
     * cbm_pipeline_run, which exports iff it is set. */
    bool artifact_stale;
    /* An export of this run succeeded and nothing changed the database
     * after it. The end-of-run check then trusts it instead of re-hashing
     * the whole payload it just wrote (cbm_artifact_is_current). */
    bool artifact_exported;
    /* The full rebuild's dump committed the database. A requested artifact
     * export after it can still fail the run, but the run did build the
     * database, so the on-indexed callback still runs. */
    bool db_committed;
    /* The database under this project's name was indexed from another
     * directory (possible under an explicit name or path only; a derived
     * name is settled by the claim): this checkout has no index, so the run
     * rebuilds in full and carries nothing over from it -- except the
     * ADR when it is another checkout of the same repository
     * (foreign_same_repo), as worktrees that share one project name do. */
    bool foreign_db;
    bool foreign_same_repo;
};

/* ── Global pkgmap (one active pipeline at a time) ─────────────── */

static CBMHashTable *g_pkgmap = NULL;

CBMHashTable *cbm_pipeline_get_pkgmap(void) {
    return g_pkgmap;
}

bool cbm_pipeline_had_format_migration(const cbm_pipeline_t *p) {
    return p && p->format_migration;
}

void cbm_pipeline_set_pkgmap(CBMHashTable *map) {
    g_pkgmap = map;
}

/* ── Global declared-package map (one active pipeline at a time) ── */

static CBMHashTable *g_nsmap = NULL;

CBMHashTable *cbm_pipeline_get_nsmap(void) {
    return g_nsmap;
}

void cbm_pipeline_set_nsmap(CBMHashTable *map) {
    g_nsmap = map;
}

void cbm_pipeline_clear_nsmap(void) {
    cbm_pipeline_namespace_map_free(g_nsmap);
    g_nsmap = NULL;
}

/* ── Timing helper ──────────────────────────────────────────────── */

static double elapsed_ms(struct timespec start) {
    struct timespec now;
    cbm_clock_gettime(CLOCK_MONOTONIC, &now);
    return ((double)(now.tv_sec - start.tv_sec) * CBM_MS_PER_SEC) +
           ((double)(now.tv_nsec - start.tv_nsec) / CBM_US_PER_SEC_F);
}

/* Format int to string for logging. Thread-safe via TLS rotating buffers. */
static const char *itoa_buf(int val) {
    static CBM_TLS char bufs[PL_RING][CBM_SZ_32];
    static CBM_TLS int idx = 0;
    int i = idx;
    idx = (idx + SKIP_ONE) & PL_RING_MASK;
    snprintf(bufs[i], sizeof(bufs[i]), "%d", val);
    return bufs[i];
}

/* ── Memory profile (CBM_MEM_PROFILE=1) ──────────────────────────── */

/* Long → string. The shared itoa_buf ring holds 4 entries; a profile line
 * passes more than that at once, so it needs its own. */
static const char *n_buf(long val) {
    enum { MP_NRING = 16, MP_NMASK = 15 };
    static CBM_TLS char bufs[MP_NRING][CBM_SZ_32];
    static CBM_TLS int idx = 0;
    int i = idx;
    idx = (idx + 1) & MP_NMASK;
    snprintf(bufs[i], sizeof(bufs[i]), "%ld", val);
    return bufs[i];
}

/* Bytes → whole MB, for log lines that only need the magnitude. */
static const char *mb_buf(size_t bytes) {
    enum { MP_RING = 12, MP_MASK = 11, MP_BYTES_PER_MB = 1024 * 1024 };
    static CBM_TLS char bufs[MP_RING][CBM_SZ_32];
    static CBM_TLS int idx = 0;
    int i = idx;
    idx = (idx + 1) % MP_RING;
    snprintf(bufs[i], sizeof(bufs[i]), "%llu", (unsigned long long)(bytes / MP_BYTES_PER_MB));
    return bufs[i];
}

/* Resident bytes of one extraction arena: every block, including the unused
 * tail each geometric grow abandons, plus the separately owned growable
 * buffers. (internal/cbm/arena.h is a shim onto foundation/arena.h now, so
 * the whole API is visible here whichever header a TU reaches first.) */
static size_t result_arena_resident(const CBMArena *a) {
    return cbm_arena_capacity(a);
}

static bool mem_profile_enabled(void) {
    char buf[CBM_SZ_16];
    return cbm_safe_getenv("CBM_MEM_PROFILE", buf, sizeof(buf), NULL) != NULL && buf[0] == '1';
}

void cbm_pipeline_mem_profile(const char *phase, const cbm_gbuf_t *gbuf,
                              CBMFileResult *const *cache, int file_count) {
    if (!mem_profile_enabled()) {
        return;
    }

    cbm_gbuf_mem_t g;
    cbm_gbuf_mem_stats(gbuf, &g);
    size_t gbuf_total = g.node_structs + g.node_strings + g.edge_structs + g.edge_strings +
                        g.intern_pool + g.indexes + g.vectors;
    cbm_log_info("mem.profile.gbuf", "phase", phase, "nodes", n_buf(g.nodes), "edges",
                 n_buf(g.edges), "total_mb", mb_buf(gbuf_total), "node_structs_mb",
                 mb_buf(g.node_structs), "node_strings_mb", mb_buf(g.node_strings),
                 "edge_structs_mb", mb_buf(g.edge_structs), "edge_strings_mb",
                 mb_buf(g.edge_strings), "intern_mb", mb_buf(g.intern_pool), "indexes_mb",
                 mb_buf(g.indexes), "vectors_mb", mb_buf(g.vectors));

    if (cache && file_count > 0) {
        size_t arena_cap = 0;
        size_t arena_used = 0;
        size_t sources = 0;
        size_t structs = 0;
        size_t records = 0; /* the fixed-size records; the rest of the arena is strings */
        long live = 0;
        long trees = 0;
        long n_defs = 0;
        long n_calls = 0;
        long n_usages = 0;
        long n_typerefs = 0;
        for (int i = 0; i < file_count; i++) {
            const CBMFileResult *r = cache[i];
            if (!r) {
                continue;
            }
            live++;
            arena_cap += result_arena_resident(&r->arena);
            arena_used += r->arena.total_alloc;
            sources += (size_t)r->source_len;
            structs += sizeof(*r);
            if (r->cached_tree) {
                trees++;
            }
            n_defs += r->defs.count;
            n_calls += r->calls.count;
            for (int ci = 0; ci < r->calls.count; ci++) {
                records += (size_t)r->calls.items[ci].arg_count * sizeof(CBMCallArg);
            }
            n_usages += r->usages.count;
            n_typerefs += r->type_refs.count;
            records += ((size_t)r->defs.cap * sizeof(*r->defs.items)) +
                       ((size_t)r->calls.cap * sizeof(*r->calls.items)) +
                       ((size_t)r->usages.cap * sizeof(*r->usages.items)) +
                       ((size_t)r->type_refs.cap * sizeof(*r->type_refs.items)) +
                       ((size_t)r->imports.cap * sizeof(*r->imports.items)) +
                       ((size_t)r->throws.cap * sizeof(*r->throws.items)) +
                       ((size_t)r->rw.cap * sizeof(*r->rw.items)) +
                       ((size_t)r->env_accesses.cap * sizeof(*r->env_accesses.items)) +
                       ((size_t)r->type_assigns.cap * sizeof(*r->type_assigns.items)) +
                       ((size_t)r->impl_traits.cap * sizeof(*r->impl_traits.items)) +
                       ((size_t)r->resolved_calls.cap * sizeof(*r->resolved_calls.items)) +
                       ((size_t)r->string_refs.cap * sizeof(*r->string_refs.items)) +
                       ((size_t)r->infra_bindings.cap * sizeof(*r->infra_bindings.items)) +
                       ((size_t)r->channels.cap * sizeof(*r->channels.items)) +
                       ((size_t)r->field_types.cap * sizeof(*r->field_types.items));
        }
        size_t strings = arena_used > (records + sources) ? arena_used - records - sources : 0;
        cbm_log_info("mem.profile.results", "phase", phase, "files", n_buf(live),
                     "arena_resident_mb", mb_buf(arena_cap), "arena_used_mb", mb_buf(arena_used),
                     "arena_untouched_mb", mb_buf(arena_cap - arena_used), "records_mb",
                     mb_buf(records), "strings_mb", mb_buf(strings), "retained_src_mb",
                     mb_buf(sources), "result_structs_mb", mb_buf(structs), "trees_live",
                     n_buf(trees));
        uint64_t a_parse = 0;
        uint64_t a_extract = 0;
        uint64_t a_lsp = 0;
        uint64_t a_lsp_kept = 0;
        uint64_t a_pp = 0;
        cbm_get_arena_stage_bytes(&a_parse, &a_extract, &a_lsp, &a_lsp_kept, &a_pp);
        cbm_log_info("mem.profile.stages", "phase", phase, "parse_mb", mb_buf(a_parse),
                     "extract_mb", mb_buf(a_extract), "lsp_scratch_mb", mb_buf(a_lsp),
                     "lsp_kept_mb", mb_buf(a_lsp_kept), "preprocessed_mb", mb_buf(a_pp));
        cbm_log_info("mem.profile.records", "phase", phase, "defs", n_buf(n_defs), "calls",
                     n_buf(n_calls), "usages", n_buf(n_usages), "type_refs", n_buf(n_typerefs),
                     "def_bytes", n_buf((long)sizeof(CBMDefinition)), "call_bytes",
                     n_buf((long)sizeof(CBMCall)), "usage_bytes", n_buf((long)sizeof(CBMUsage)),
                     "typeref_bytes", n_buf((long)sizeof(CBMTypeRef)));
    }

    cbm_log_info("mem.profile.rss", "phase", phase, "rss_mb", mb_buf(cbm_mem_rss()), "peak_mb",
                 mb_buf(cbm_mem_peak_rss()));
}

/* Canonical order for the per-file skip list: path, then phase, then reason. */
static int file_error_cmp(const void *a, const void *b) {
    const cbm_file_error_t *ea = (const cbm_file_error_t *)a;
    const cbm_file_error_t *eb = (const cbm_file_error_t *)b;
    int c = strcmp(ea->path ? ea->path : "", eb->path ? eb->path : "");
    if (c != 0) {
        return c;
    }
    /* cppcheck explores the path where every path/phase/reason pointer is NULL,
     * where all three strcmp("", "") calls do return 0 — and then reports the
     * second compare as redundant. It only reaches that path when its
     * valueflow budget allows, so the finding comes and goes between runs on
     * identical source. Suppressed rather than restructured: the comparator is
     * correct, and the members really are distinct. */
    // cppcheck-suppress redundantAssignment
    c = strcmp(ea->phase ? ea->phase : "", eb->phase ? eb->phase : "");
    // cppcheck-suppress knownConditionTrueFalse
    if (c != 0) {
        return c;
    }
    return strcmp(ea->reason ? ea->reason : "", eb->reason ? eb->reason : "");
}

/* Log current + peak RSS at a pipeline phase boundary (memory profiling). */
static void log_phase_mem(const char *phase) {
    enum { PL_BYTES_PER_MB = 1024 * 1024 };
    cbm_log_info("mem.phase", "phase", phase, "rss_mb",
                 itoa_buf((int)(cbm_mem_rss() / PL_BYTES_PER_MB)), "peak_mb",
                 itoa_buf((int)(cbm_mem_peak_rss() / PL_BYTES_PER_MB)));
}

/* ── Lifecycle ──────────────────────────────────────────────────── */

cbm_pipeline_t *cbm_pipeline_new(const char *repo_path, const char *db_path,
                                 cbm_index_mode_t mode) {
    if (!repo_path) {
        return NULL;
    }

    cbm_pipeline_t *p = (cbm_pipeline_t *)calloc(CBM_ALLOC_ONE, sizeof(cbm_pipeline_t));
    if (!p) {
        return NULL;
    }

    p->repo_path = strdup(repo_path);
    p->db_path = db_path ? strdup(db_path) : NULL;
    p->default_db_path = db_path == NULL;
    /* A caller with its own db_path is not in the shared cache, where names
     * can collide. */
    p->name_derived = p->default_db_path;
    p->project_name = p->name_derived ? cbm_project_name_for_root(repo_path)
                                      : cbm_project_name_from_path(repo_path);
    (void)cbm_git_context_resolve(repo_path, &p->git_ctx);
    p->branch_qn = cbm_git_context_branch_qn(p->project_name, &p->git_ctx);
    p->mode = mode;
    p->persistence = false;
    p->committed_nodes = -1;
    p->committed_edges = -1;
    p->files_reparsed = -1;
    /* Default on; CBM_BRANCH_INDEX=0 is the process-wide off switch for the
     * paths that never consult the config store (in-process fallbacks). */
    char bi_env[CBM_SZ_32] = "";
    cbm_safe_getenv("CBM_BRANCH_INDEX", bi_env, sizeof(bi_env), NULL);
    p->branch_keep = strcmp(bi_env, "0") == 0 ? 0 : CBM_BRANCH_SLOTS_DEFAULT_KEEP;
    /* CBM_BRANCH_INDEX_BUDGET (e.g. "4G") overrides the default size budget
     * for the same paths; the MCP server applies the config key over it. */
    p->branch_budget = CBM_BRANCH_SLOTS_DEFAULT_BUDGET;
    char budget_env[CBM_SZ_32] = "";
    if (cbm_safe_getenv("CBM_BRANCH_INDEX_BUDGET", budget_env, sizeof(budget_env), NULL) &&
        !cbm_branch_budget_parse(budget_env, &p->branch_budget)) {
        cbm_log_warn("branch.budget_invalid", "value", budget_env);
    }
    atomic_init(&p->cancelled, 0);

    return p;
}

void cbm_pipeline_set_persistence(cbm_pipeline_t *p, bool enabled) {
    if (p) {
        p->persistence = enabled;
    }
}

/* Takes name. */
static void pipeline_rename(cbm_pipeline_t *p, char *name) {
    free(p->project_name);
    p->project_name = name;
    free(p->branch_qn);
    p->branch_qn = cbm_git_context_branch_qn(p->project_name, &p->git_ctx);
}

const char *cbm_pipeline_name_collision_root(const cbm_pipeline_t *p) {
    return p ? p->name_collision_root : NULL;
}

bool cbm_pipeline_set_project_name(cbm_pipeline_t *p, const char *name) {
    if (!p || p->index_lease || !name || !name[0]) {
        return false;
    }

    char *normalized = cbm_project_name_from_path(name);
    if (!normalized) {
        return false;
    }
    if (!cbm_validate_project_name(normalized)) {
        free(normalized);
        return false;
    }

    pipeline_rename(p, normalized);
    p->name_derived = false;
    return true;
}

void cbm_pipeline_free(cbm_pipeline_t *p) {
    if (!p) {
        return;
    }
    cbm_db_lease_release(p->index_lease);
    delete p->file_defs;
    free(p->repo_path);
    free(p->db_path);
    free(p->name_collision_root);
    free(p->project_name);
    cbm_discover_free_excluded(p->excluded_dirs, p->excluded_count);
    p->excluded_dirs = NULL;
    p->excluded_count = 0;
    cbm_discover_free_ignored(p->ignored_files, p->ignored_count);
    p->ignored_files = NULL;
    p->ignored_count = 0;
    p->ignored_total = 0;
    for (int i = 0; i < p->file_errors_count; i++) {
        free(p->file_errors[i].path);
        free(p->file_errors[i].reason);
        free(p->file_errors[i].phase);
    }
    free(p->file_errors);
    p->file_errors = NULL;
    p->file_errors_count = 0;
    p->file_errors_cap = 0;
    free(p->branch_qn);
    free(p->branch_from);
    free(p->saved_brief);
    p->saved_brief = NULL;
    free(p->saved_adr); /* freed here too: error paths can exit before the
                         * restore in dump_and_persist_hashes runs. Issue #516. */
    p->saved_adr = NULL;
    cbm_git_context_free(&p->git_ctx);
    /* gbuf, store, registry freed during/after run */
    /* Defensively free userconfig in case run() was never called or panicked */
    if (p->userconfig) {
        cbm_set_user_lang_config(NULL);
        cbm_userconfig_free(p->userconfig);
        p->userconfig = NULL;
    }
    free(p);
}

void cbm_pipeline_cancel(cbm_pipeline_t *p) {
    if (p) {
        atomic_store(&p->cancelled, 1);
    }
}

const char *cbm_pipeline_project_name(const cbm_pipeline_t *p) {
    return p ? p->project_name : NULL;
}

const char *cbm_pipeline_repo_path(const cbm_pipeline_t *p) {
    return p ? p->repo_path : NULL;
}

atomic_int *cbm_pipeline_cancelled_ptr(cbm_pipeline_t *p) {
    return p ? &p->cancelled : NULL;
}

int cbm_pipeline_get_mode(const cbm_pipeline_t *p) {
    return p ? (int)p->mode : 0;
}

void cbm_pipeline_get_excluded(const cbm_pipeline_t *p, char ***out, int *count) {
    if (out) {
        *out = p ? p->excluded_dirs : NULL;
    }
    if (count) {
        *count = p ? p->excluded_count : 0;
    }
}

/* NULL-safe heap strdup (avoids a strdup dependency + guards NULL inputs). */
static char *fe_strdup(const char *s) {
    if (!s) {
        return NULL;
    }
    size_t n = strlen(s) + 1;
    char *d = (char *)malloc(n);
    if (d) {
        memcpy(d, s, n);
    }
    return d;
}

void cbm_pipeline_add_file_error(cbm_pipeline_t *p, const char *path, const char *reason,
                                 const char *phase) {
    if (!p) {
        return;
    }
    if (p->file_errors_count >= p->file_errors_cap) {
        int ncap = p->file_errors_cap ? p->file_errors_cap * 2 : 16;
        cbm_file_error_t *grown =
            (cbm_file_error_t *)realloc(p->file_errors, (size_t)ncap * sizeof(*grown));
        if (!grown) {
            /* Never abort indexing just to record a skip — drop this record. */
            return;
        }
        p->file_errors = grown;
        p->file_errors_cap = ncap;
    }
    cbm_file_error_t *e = &p->file_errors[p->file_errors_count];
    e->path = fe_strdup(path);
    e->reason = fe_strdup(reason);
    e->phase = fe_strdup(phase);
    p->file_errors_count++;
}

void cbm_pipeline_trim_file_errors(cbm_pipeline_t *p, int count) {
    while (p && p->file_errors_count > count) {
        cbm_file_error_t *e = &p->file_errors[--p->file_errors_count];
        free(e->path);
        free(e->reason);
        free(e->phase);
    }
}

void cbm_pipeline_get_file_errors(const cbm_pipeline_t *p, cbm_file_error_t **out, int *count) {
    if (out) {
        *out = p ? p->file_errors : NULL;
    }
    if (count) {
        *count = p ? p->file_errors_count : 0;
    }
}

void cbm_pipeline_get_ignored(const cbm_pipeline_t *p, cbm_ignored_file_t **out, int *count,
                              int *total) {
    if (out) {
        *out = p ? p->ignored_files : NULL;
    }
    if (count) {
        *count = p ? p->ignored_count : 0;
    }
    if (total) {
        *total = p ? p->ignored_total : 0;
    }
}

void cbm_pipeline_get_committed_counts(const cbm_pipeline_t *p, int *nodes, int *edges) {
    if (nodes) {
        *nodes = p ? p->committed_nodes : -1;
    }
    if (edges) {
        *edges = p ? p->committed_edges : -1;
    }
}

void cbm_pipeline_set_committed_counts(cbm_pipeline_t *p, int nodes, int edges) {
    if (p) {
        p->committed_nodes = nodes;
        p->committed_edges = edges;
    }
}

void cbm_pipeline_set_files_reparsed(cbm_pipeline_t *p, int count) {
    if (p) {
        p->files_reparsed = count;
    }
}

void cbm_pipeline_set_artifact_stale(cbm_pipeline_t *p, bool stale) {
    if (p) {
        p->artifact_stale = stale;
        p->artifact_exported = !stale;
    }
}

bool cbm_pipeline_verify_content(const cbm_pipeline_t *p) {
    return p && p->verify_content;
}

void cbm_pipeline_set_branch_keep(cbm_pipeline_t *p, int keep) {
    if (p) {
        p->branch_keep = keep;
    }
}

void cbm_pipeline_set_branch_budget(cbm_pipeline_t *p, int64_t budget) {
    if (p) {
        p->branch_budget = budget;
    }
}

void cbm_pipeline_set_on_indexed(cbm_pipeline_t *p, cbm_pipeline_indexed_fn fn, void *ud) {
    if (p) {
        p->on_indexed = fn;
        p->on_indexed_ud = ud;
    }
}

void cbm_pipeline_get_branch_switch(const cbm_pipeline_t *p, const char **action, const char **from,
                                    const char **to, int *files_reparsed) {
    if (action) {
        *action = cbm_branch_switch_str(p ? p->branch_action : CBM_BRANCH_SWITCH_NONE);
    }
    if (from) {
        *from = p ? p->branch_from : NULL;
    }
    if (to) {
        *to =
            p && p->git_ctx.is_git ? cbm_branch_slug_from_qn(p->branch_qn, p->project_name) : NULL;
    }
    if (files_reparsed) {
        *files_reparsed = p ? p->files_reparsed : -1;
    }
}

/* Effective worker count. The crash supervisor re-runs its worker single-
 * threaded (CBM_INDEX_SINGLE_THREAD=1) so a per-file marker can pin the EXACT
 * crasher; a parallel re-run would race the marker. Honour that override
 * everywhere the worker count drives the parallel/sequential decision, so the
 * whole extraction phase collapses to the deterministic sequential path. */
static int effective_worker_count(bool initial) {
    const char *st = getenv("CBM_INDEX_SINGLE_THREAD");
    if (st && st[0] == '1') {
        return 1;
    }
    return cbm_default_worker_count(initial);
}

/* Resolve the DB path for this pipeline. Caller must free(). */
static char *cache_db_path(const char *name);

static char *resolve_db_path(const cbm_pipeline_t *p) {
    if (p->db_path) {
        return strdup(p->db_path);
    }
    return cache_db_path(p->project_name);
}

cbm_db_owner_t cbm_project_db_owner(const char *db_path, const char *project, const char *root,
                                    char **owner_name, char **owner_root) {
    enum { OWNER_BUSY_MS = 2000 };
    if (owner_name) {
        *owner_name = NULL;
    }
    if (owner_root) {
        *owner_root = NULL;
    }
    if (!db_path || !db_path[0] || !project || !cbm_file_exists(db_path)) {
        return CBM_DB_OWNER_NONE;
    }
    bool busy = false;
    cbm_store_t *s = cbm_store_open_path_query_wait(db_path, OWNER_BUSY_MS, &busy);
    if (busy) {
        return CBM_DB_OWNER_BUSY;
    }
    cbm_project_t *projs = NULL;
    int count = 0;
    const cbm_project_t *owner = NULL;
    if (s && cbm_store_list_projects(s, &projs, &count) == CBM_STORE_OK) {
        for (int i = 0; i < count; i++) {
            const char *name = projs[i].name ? projs[i].name : "";
            if (strcmp(name, project) == 0) {
                owner = &projs[i];
                break;
            }
            if (!owner && name[0] && !strstr(name, "::")) {
                owner = &projs[i];
            }
        }
    }
    cbm_db_owner_t verdict = CBM_DB_OWNER_NONE;
    if (owner && owner->root_path && owner->root_path[0]) {
        verdict = cbm_root_matches(owner->root_path, root) ? CBM_DB_OWNER_THIS : CBM_DB_OWNER_OTHER;
        if (verdict == CBM_DB_OWNER_OTHER) {
            if (owner_name) {
                *owner_name = strdup(owner->name);
            }
            if (owner_root) {
                *owner_root = strdup(owner->root_path);
            }
        }
    }
    cbm_store_free_projects(projs, count);
    cbm_store_close(s);
    return verdict;
}

/* "<cache>/<name>.db"; NULL without a cache directory. Caller frees. */
static char *cache_db_path(const char *name) {
    const char *cache = cbm_resolve_cache_dir();
    if (!cache || !name) {
        return NULL;
    }
    size_t len = strlen(cache) + strlen(name) + sizeof("/.db");
    if (len > CBM_PATH_MAX) {
        return NULL;
    }
    char *path = (char *)malloc(len);
    if (path) {
        snprintf(path, len, "%s/%s.db", cache, name);
    }
    return path;
}

char *cbm_project_name_for_root(const char *dir) {
    char *plain = cbm_project_name_from_path(dir);
    char *keyed = cbm_project_name_keyed(plain, dir);
    char *keyed_db = cache_db_path(keyed);
    bool use_keyed = false;
    if (keyed_db && cbm_file_exists(keyed_db)) {
        char *plain_db = cache_db_path(plain);
        use_keyed = cbm_project_db_owner(plain_db, plain, dir, NULL, NULL) != CBM_DB_OWNER_THIS;
        free(plain_db);
    }
    free(keyed_db);
    free(use_keyed ? plain : keyed);
    return use_keyed ? keyed : plain;
}

/* Take the index lease of p's current name. */
static int pipeline_take_lease(const cbm_pipeline_t *p, cbm_db_lease_t **lease) {
    char *path = resolve_db_path(p);
    int rc = cbm_db_lease_try_acquire(path, lease);
    free(path);
    return rc;
}

/* Under *lease: whether the database belongs to another directory. If so and
 * the name is derived, move the claim to the keyed name (pipeline.h, "The
 * project of a directory"). The lease makes the answer final: nobody else
 * can publish this name before the run ends. */
static int pipeline_settle_name(cbm_pipeline_t *p, cbm_db_lease_t **lease) {
    if (!p->name_derived) {
        return 0;
    }
    char *keyed = NULL;
    for (;;) {
        char *path = resolve_db_path(p);
        char *owner_root = NULL;
        cbm_db_owner_t owner =
            cbm_project_db_owner(path, p->project_name, p->repo_path, NULL, &owner_root);
        free(path);
        if (owner != CBM_DB_OWNER_OTHER) {
            free(keyed);
            return owner == CBM_DB_OWNER_BUSY ? CBM_INDEX_BUSY : 0;
        }
        if (!keyed) {
            char *plain = cbm_project_name_from_path(p->repo_path);
            keyed = cbm_project_name_keyed(plain, p->repo_path);
            free(plain);
        }
        cbm_log_warn("pipeline.name_collision", "project", p->project_name, "owner_root",
                     owner_root ? owner_root : "", "root", p->repo_path, "keyed",
                     keyed ? keyed : "");
        if (!keyed || strcmp(keyed, p->project_name) == 0) {
            free(owner_root);
            free(keyed);
            return CBM_INDEX_NAME_TAKEN;
        }
        cbm_db_lease_release(*lease);
        *lease = NULL;
        pipeline_rename(p, strdup(keyed));
        free(p->name_collision_root);
        p->name_collision_root = owner_root;
        int rc = p->project_name ? pipeline_take_lease(p, lease) : CBM_NOT_FOUND;
        if (rc != 0) {
            free(keyed);
            return rc;
        }
    }
}

int cbm_pipeline_claim_index(cbm_pipeline_t *p) {
    if (!p) {
        return CBM_NOT_FOUND;
    }
    if (p->index_lease) {
        return 0;
    }
    cbm_db_lease_t *lease = NULL;
    int rc = pipeline_take_lease(p, &lease);
    if (rc == 0) {
        rc = pipeline_settle_name(p, &lease);
    }
    if (rc != 0) {
        cbm_db_lease_release(lease);
        return rc;
    }
    char *canonical = strdup(cbm_db_lease_target(lease));
    if (!canonical) {
        cbm_db_lease_release(lease);
        return CBM_NOT_FOUND;
    }
    free(p->db_path);
    p->db_path = canonical;
    p->index_lease = lease;
    return 0;
}

struct pipeline_lease_scope {
    cbm_pipeline_t *p;
    explicit pipeline_lease_scope(cbm_pipeline_t *pipeline) : p(pipeline) {}
    pipeline_lease_scope(const pipeline_lease_scope &) = delete;
    pipeline_lease_scope &operator=(const pipeline_lease_scope &) = delete;
    ~pipeline_lease_scope() {
        cbm_db_lease_release(p->index_lease);
        p->index_lease = NULL;
        if (p->default_db_path) {
            free(p->db_path);
            p->db_path = NULL;
        }
    }
};

static int check_cancel(const cbm_pipeline_t *p) {
    return atomic_load(&p->cancelled) ? CBM_NOT_FOUND : 0;
}

/* ── Hash table cleanup callback ─────────────────────────────────── */

static void free_seen_dir_key(const char *key, void *val, void *ud) {
    (void)val;
    (void)ud;
    free((void *)key);
}

/* ── Pass 1: Structure ──────────────────────────────────────────── */

/* True for languages whose module QN is the CONTAINING DIRECTORY (Java/Go
 * package). MUST match cbm_lang_module_is_dir() (internal/cbm/helpers.cpp). */
static bool stem_module_is_dir(CBMLanguage lang) {
    return lang == CBM_LANG_JAVA || lang == CBM_LANG_GO;
}

/* Each file's Module QN, computed as extraction computes it. */
void cbm_stem_marks_init(cbm_stem_marks_t *m, const char *project, const cbm_file_info_t *files,
                         int file_count) {
    cbm_arena_init(&m->arena);
    m->module_qns = cbm_ht_create(CBM_SZ_256);
    m->dir_module_qns = cbm_ht_create(CBM_SZ_64);
    for (int i = 0; i < file_count; i++) {
        if (!files[i].rel_path) {
            continue;
        }
        char *qn =
            cbm_fqn_module_source_lang(&m->arena, project, files[i].rel_path, files[i].language);
        if (qn) {
            cbm_ht_set(stem_module_is_dir(files[i].language) ? m->dir_module_qns : m->module_qns,
                       qn, qn);
        }
    }
}

void cbm_stem_marks_free(cbm_stem_marks_t *m) {
    cbm_ht_free(m->module_qns);
    cbm_ht_free(m->dir_module_qns);
    cbm_arena_destroy(&m->arena);
}

/* The extension names the yielding Module's file ("sh" for genproto.sh);
 * "file" when there is none. */
static const char *stem_mark_suffix(const char *rel_path) {
    const char *base = strrchr(rel_path, '/');
    base = base ? base + SKIP_ONE : rel_path;
    const char *dot = strrchr(base, '.');
    return dot && dot != base && dot[SKIP_ONE] ? dot + SKIP_ONE : "file";
}

const char *cbm_stem_marks_module_qn(const cbm_stem_marks_t *m, const char *qn,
                                     const char *rel_path, CBMLanguage lang, char *buf,
                                     size_t buf_size) {
    if (!m || !qn || !rel_path || stem_module_is_dir(lang) || !cbm_ht_get(m->dir_module_qns, qn)) {
        return qn;
    }
    int n = snprintf(buf, buf_size, "%s#%s", qn, stem_mark_suffix(rel_path));
    return n > 0 && (size_t)n < buf_size ? buf : qn;
}

const char *cbm_stem_marks_folder_qn(const cbm_stem_marks_t *m, const char *project,
                                     const char *rel_dir, char *buf, size_t buf_size) {
    char *qn = cbm_pipeline_fqn_folder(project, rel_dir);
    bool mark = qn && m && cbm_ht_get(m->module_qns, qn) && !cbm_ht_get(m->dir_module_qns, qn);
    int n = qn ? snprintf(buf, buf_size, "%s%s", qn, mark ? "/" : "") : CBM_NOT_FOUND;
    free(qn);
    return n >= 0 && (size_t)n < buf_size ? buf : NULL;
}

/* Record every directory prefix of rel as a plain Folder QN. */
static void stem_add_folder_prefixes(CBMArena *a, CBMHashTable *folders, const char *project,
                                     const char *rel) {
    for (const char *s = strchr(rel, '/'); s; s = strchr(s + SKIP_ONE, '/')) {
        char *dir = cbm_arena_strndup(a, rel, (size_t)(s - rel));
        char *fqn = dir ? cbm_fqn_folder(a, project, dir) : NULL;
        if (fqn) {
            cbm_ht_set(folders, fqn, fqn);
        }
    }
}

/* A file takes part in a collision when its own Module QN is some Folder's,
 * or one of its directories' Folder QN is some file's Module QN. */
static bool stem_path_collides(CBMArena *a, const char *project, const char *rel,
                               const char *module_qn, CBMHashTable *folders, CBMHashTable *stems) {
    if (module_qn && cbm_ht_get(folders, module_qn)) {
        return true;
    }
    for (const char *s = strchr(rel, '/'); s; s = strchr(s + SKIP_ONE, '/')) {
        char *dir = cbm_arena_strndup(a, rel, (size_t)(s - rel));
        char *fqn = dir ? cbm_fqn_folder(a, project, dir) : NULL;
        if (fqn && cbm_ht_get(stems, fqn)) {
            return true;
        }
    }
    return false;
}

bool cbm_stem_marks_set_changed(const char *project, const cbm_file_info_t *files, int file_count,
                                const char *const *old_paths, int old_count) {
    CBMArena a;
    cbm_arena_init(&a);
    CBMHashTable *old_set =
        cbm_ht_create(old_count > 0 ? (size_t)old_count * PAIR_LEN : (size_t)CBM_SZ_64);
    CBMHashTable *new_set =
        cbm_ht_create(file_count > 0 ? (size_t)file_count * PAIR_LEN : (size_t)CBM_SZ_64);
    CBMHashTable *folders = cbm_ht_create(CBM_SZ_256); /* plain Folder QNs, both sets */
    CBMHashTable *stems = cbm_ht_create(CBM_SZ_256);   /* Module QNs of any file, both sets */
    for (int i = 0; i < old_count; i++) {
        if (!old_paths[i]) {
            continue;
        }
        cbm_ht_set(old_set, old_paths[i], (void *)old_paths[i]);
        char *qn = cbm_fqn_module(&a, project, old_paths[i]);
        if (qn) {
            cbm_ht_set(stems, qn, qn);
        }
        stem_add_folder_prefixes(&a, folders, project, old_paths[i]);
    }
    for (int i = 0; i < file_count; i++) {
        const char *rel = files[i].rel_path;
        if (!rel) {
            continue;
        }
        cbm_ht_set(new_set, rel, (void *)rel);
        char *qn = cbm_fqn_module_source_lang(&a, project, rel, files[i].language);
        if (qn) {
            cbm_ht_set(stems, qn, qn);
        }
        stem_add_folder_prefixes(&a, folders, project, rel);
    }
    bool changed = false;
    for (int i = 0; i < file_count && !changed; i++) {
        const char *rel = files[i].rel_path;
        if (rel && !cbm_ht_get(old_set, rel)) {
            char *qn = cbm_fqn_module_source_lang(&a, project, rel, files[i].language);
            changed = stem_path_collides(&a, project, rel, qn, folders, stems);
        }
    }
    for (int i = 0; i < old_count && !changed; i++) {
        const char *rel = old_paths[i];
        if (rel && !cbm_ht_get(new_set, rel)) {
            char *qn = cbm_fqn_module(&a, project, rel);
            changed = stem_path_collides(&a, project, rel, qn, folders, stems);
        }
    }
    cbm_ht_free(old_set);
    cbm_ht_free(new_set);
    cbm_ht_free(folders);
    cbm_ht_free(stems);
    cbm_arena_destroy(&a);
    return changed;
}

/* Create the Folder nodes of `dir` and of the directories above it, each with
 * the CONTAINS_FOLDER edge from its parent. From the top down, because the edge
 * needs the parent's node. A directory in `seen_dirs` is done, and so is
 * everything above it. */
static void create_folder_chain(cbm_gbuf_t *gbuf, const char *project, const char *root_qn,
                                const cbm_stem_marks_t *marks, const char *dir,
                                CBMHashTable *seen_dirs) {
    if (dir[0] == '\0' || cbm_ht_get(seen_dirs, dir)) {
        return;
    }
    const cbm_gbuf_node_t *parent = cbm_gbuf_find_by_qn(gbuf, root_qn);
    char *walk = strdup(dir);
    char *base = walk;
    while (base) {
        char *slash = strchr(base, '/');
        if (slash) {
            *slash = '\0'; /* `walk` is now the directory at this depth */
        }
        char qn_buf[CBM_SZ_8K];
        const char *qn = cbm_stem_marks_folder_qn(marks, project, walk, qn_buf, sizeof(qn_buf));
        bool is_new = !cbm_ht_get(seen_dirs, walk);
        if (is_new) {
            cbm_ht_set(seen_dirs, strdup(walk), intptr_to_ptr(SKIP_ONE));
            if (qn) {
                cbm_gbuf_upsert_node(gbuf, "Folder", base, qn, walk, 0, 0, "{}");
            }
        }
        const cbm_gbuf_node_t *folder = qn ? cbm_gbuf_find_by_qn(gbuf, qn) : NULL;
        if (is_new && folder && parent) {
            cbm_gbuf_insert_edge(gbuf, parent->id, folder->id, "CONTAINS_FOLDER", "{}");
        }
        parent = folder;
        base = NULL;
        if (slash) {
            *slash = '/';
            base = slash + SKIP_ONE;
        }
    }
    free(walk);
}

/* See pipeline_internal.h. */
void cbm_pipeline_structure_files(cbm_gbuf_t *gbuf, const char *project, const char *root_qn,
                                  const cbm_stem_marks_t *marks, const cbm_file_info_t *files,
                                  int file_count) {
    /* Collect unique directories and create Folder/Package nodes */
    CBMHashTable *seen_dirs = cbm_ht_create(CBM_SZ_256);

    for (int i = 0; i < file_count; i++) {
        const char *rel = files[i].rel_path;
        if (!rel) {
            continue;
        }

        /* Create File node */
        char *file_qn = cbm_pipeline_fqn_compute(project, rel, "__file__");
        /* Extract basename */
        const char *slash = strrchr(rel, '/');
        const char *basename = slash ? slash + SKIP_ONE : rel;

        /* The extension is a filename slice, so it can hold a quote or a
         * backslash on any POSIX filesystem — escape it, as the githistory pass
         * already does when it rewrites the same property. */
        char props[CBM_SZ_256];
        const char *ext = strrchr(basename, '.');
        char ext_escaped[CBM_SZ_64];
        cbm_json_escape(ext_escaped, (int)sizeof(ext_escaped), ext ? ext : "");
        int pn = snprintf(props, sizeof(props), "{\"extension\":\"%s\"}", ext_escaped);

        const char *qualified_name = file_qn;
        const char *file_path = rel;
        cbm_gbuf_upsert_node(gbuf, "File", basename, qualified_name, file_path, 0, 0,
                             cbm_json_props_checked(props, pn, sizeof(props)));

        /* CONTAINS_FILE edge: parent dir -> file */
        char *dir = strdup(rel);
        char *last_slash = strrchr(dir, '/');
        if (last_slash) {
            {
                *last_slash = '\0';
            }
        } else {
            free(dir);
            dir = strdup("");
        }

        const char *parent_qn;
        char parent_buf[CBM_SZ_8K];
        if (dir[0] == '\0') {
            parent_qn = root_qn;
        } else {
            parent_qn =
                cbm_stem_marks_folder_qn(marks, project, dir, parent_buf, sizeof(parent_buf));
        }

        /* Walk up directory chain, creating Folder nodes */
        create_folder_chain(gbuf, project, root_qn, marks, dir, seen_dirs);

        /* Now create the CONTAINS_FILE edge */
        const cbm_gbuf_node_t *fnode = cbm_gbuf_find_by_qn(gbuf, file_qn);
        const cbm_gbuf_node_t *pnode = parent_qn ? cbm_gbuf_find_by_qn(gbuf, parent_qn) : NULL;
        if (fnode && pnode) {
            cbm_gbuf_insert_edge(gbuf, pnode->id, fnode->id, "CONTAINS_FILE", "{}");
        }

        free(file_qn);
        free(dir);
    }

    /* Free seen_dirs keys */
    cbm_ht_foreach(seen_dirs, free_seen_dir_key, NULL);
    cbm_ht_free(seen_dirs);
}

static int pass_structure(cbm_pipeline_t *p, const cbm_stem_marks_t *marks,
                          const cbm_file_info_t *files, int file_count) {
    cbm_log_info("pass.start", "pass", "structure", "files", itoa_buf(file_count));

    /* Project node */
    cbm_gbuf_upsert_node(p->gbuf, "Project", p->project_name, p->project_name, NULL, 0, 0, "{}");
    const char *branch_qn = p->branch_qn ? p->branch_qn : p->project_name;
    const char *branch_name = p->git_ctx.branch ? p->git_ctx.branch : "working-tree";
    /* Sized to fit, as the stamp writes it: a long branch name or path must
     * not degrade the identity to "{}". */
    char *branch_props = cbm_git_context_props_json_dup(&p->git_ctx);
    const char *branch_props_json = branch_props ? branch_props : "{}";
    if (p->branch_qn) {
        int64_t branch_id = cbm_gbuf_upsert_node(p->gbuf, "Branch", branch_name, branch_qn, NULL, 0,
                                                 0, branch_props_json);
        const cbm_gbuf_node_t *project_node = cbm_gbuf_find_by_qn(p->gbuf, p->project_name);
        if (project_node && branch_id > 0) {
            cbm_gbuf_insert_edge(p->gbuf, project_node->id, branch_id, "HAS_BRANCH",
                                 branch_props_json);
        }
    }
    free(branch_props);

    cbm_pipeline_structure_files(p->gbuf, p->project_name, branch_qn, marks, files, file_count);

    cbm_log_info("pass.done", "pass", "structure", "nodes", itoa_buf(cbm_gbuf_node_count(p->gbuf)),
                 "edges", itoa_buf(cbm_gbuf_edge_count(p->gbuf)));
    return 0;
}

/* ── Pass 2: Definitions ─────────────────────────────────────────── */

/* Implemented in pass_definitions.c via cbm_pipeline_pass_definitions() */

/* ── Githistory compute thread (for fused post-pass parallelism) ─── */

typedef struct {
    const char *repo_path;
    cbm_githistory_result_t *result;
} gh_compute_arg_t;

static void *gh_compute_thread_fn(void *arg) {
    gh_compute_arg_t *a = (gh_compute_arg_t *)arg;
    cbm_pipeline_githistory_compute(a->repo_path, a->result);
    return NULL;
}

/* ── Secret hygiene: config values that are secret material stay out ─── */

#define INFRA_SLEN(lit) (sizeof(lit) - SKIP_ONE)

/* A file of values, not declarations: .tfvars assigns Terraform variables,
 * .env the process environment -- where deployments keep their secrets. */
static bool infra_values_file(const char *fp) {
    const char *slash = strrchr(fp, '/');
    const char *base = slash ? slash + SKIP_ONE : fp;
    size_t n = strlen(base);
    static const char *const suffixes[] = {".tfvars", ".tfvars.json", ".env"};
    if (std::any_of(std::begin(suffixes), std::end(suffixes), [base, n](const char *suffix) {
            size_t sl = strlen(suffix);
            return n >= sl && strcmp(base + n - sl, suffix) == 0;
        })) {
        return true;
    }
    return strcmp(base, ".env") == 0 || strncmp(base, ".env.", INFRA_SLEN(".env.")) == 0;
}

/* A manifest's data / stringData / binaryData hold configuration payload
 * (a Secret keeps its values there); a value under them never declares an
 * endpoint the service exposes. */
static bool infra_payload_key(const char *key_path) {
    if (!key_path) {
        return false;
    }
    size_t first = strcspn(key_path, ".");
    return (first == INFRA_SLEN("data") && strncmp(key_path, "data", first) == 0) ||
           (first == INFRA_SLEN("stringData") && strncmp(key_path, "stringData", first) == 0) ||
           (first == INFRA_SLEN("binaryData") && strncmp(key_path, "binaryData", first) == 0);
}

/* `url` as a route: scheme, host and path. Userinfo (`user:pass@`), the query
 * and the fragment are where credentials and tokens ride; none is part of
 * the endpoint. */
static void infra_url_route_form(const char *url, char *out, size_t out_sz) {
    const char *scheme_end = strstr(url, "://");
    const char *host = scheme_end ? scheme_end + INFRA_SLEN("://") : url;
    const char *path = host + strcspn(host, "/?#");
    const char *at = static_cast<const char *>(memchr(host, '@', (size_t)(path - host)));
    const char *host_start = at ? at + SKIP_ONE : host;
    size_t path_len = strcspn(path, "?#");
    snprintf(out, out_sz, "%.*s%.*s%.*s", (int)(host - url), url, (int)(path - host_start),
             host_start, (int)path_len, path);
}

/* Extract Route nodes from URL strings found in config files (YAML, HCL, TOML).
 * These are infrastructure-defined endpoints (Cloud Scheduler, Terraform). */
/* Process infra bindings: topic→URL pairs from IaC configs.
 * Creates Route nodes for endpoints and HANDLES edges linking
 * topic Routes to endpoint Routes (bridging the gap). */
/* Process one infra binding: create Route node + INFRA_MAPS edge. */
static int process_one_infra_binding(cbm_gbuf_t *gbuf, const CBMInfraBinding *ib,
                                     const char *rel_path) {
    /* Secret hygiene, as for config routes: a values file or a token-shaped
     * URL mints nothing; a kept URL loses its credentials and query. */
    if (infra_values_file(rel_path) || cbm_is_secret_value(ib->target_url)) {
        return 0;
    }
    char url[CBM_ROUTE_QN_SIZE];
    infra_url_route_form(ib->target_url, url, sizeof(url));
    /* source_name/target_url are raw YAML/HCL scalars (only surrounding quotes
     * are stripped), so they can carry quotes, backslashes and — for a
     * multi-line scalar — raw newlines. The broker comes from a fixed table but
     * is escaped alongside them so the whole blob has one rule. */
    /* Sized against the 2 KB object below, not against a guessed value length.
     * At CBM_SZ_256 a signed callback URL — routinely longer than 255 bytes —
     * was silently shortened INSIDE a buffer with room to spare: the blob still
     * fit, so the validity guard accepted it, and the Route node kept the full
     * URL while the edge carried a clipped one. Escaping can expand a byte up
     * to 6x (\u00XX), so a pathological value can still clip; that degrades one
     * property rather than corrupting the object, and the guard covers the
     * case where the whole blob would not fit. */
    char esc_broker[CBM_SZ_64];
    char esc_topic[CBM_SZ_512];
    char esc_url[CBM_SZ_1K];
    cbm_json_escape(esc_broker, sizeof(esc_broker), ib->broker ? ib->broker : "async");
    cbm_json_escape(esc_topic, sizeof(esc_topic), ib->source_name);
    cbm_json_escape(esc_url, sizeof(esc_url), url);
    char url_route_qn[CBM_ROUTE_QN_SIZE];
    snprintf(url_route_qn, sizeof(url_route_qn), "__route__infra__%s", url);
    int64_t url_route_id = cbm_gbuf_upsert_node(gbuf, "Route", url, url_route_qn, rel_path, 0, 0,
                                                "{\"source\":\"infra\"}");
    char topic_route_qn[CBM_ROUTE_QN_SIZE];
    snprintf(topic_route_qn, sizeof(topic_route_qn), "__route__%s__%s",
             ib->broker ? ib->broker : "async", ib->source_name);
    const cbm_gbuf_node_t *topic_route = cbm_gbuf_find_by_qn(gbuf, topic_route_qn);
    int64_t topic_route_id;
    if (topic_route) {
        topic_route_id = topic_route->id;
    } else {
        /* The config file IS the declaration that the topic/queue/schedule exists;
         * upsert its Route node so the binding maps even when no code-side dispatch
         * call created the node first (e.g. a standalone scheduler/subscription
         * manifest). nodes.properties must be valid JSON (json_each/json_extract
         * consumers), not a bare broker token. */
        char topic_props[CBM_SZ_512];
        int tn = snprintf(topic_props, sizeof(topic_props), "{\"broker\":\"%s\",\"topic\":\"%s\"}",
                          esc_broker, esc_topic);
        topic_route_id =
            cbm_gbuf_upsert_node(gbuf, "Route", ib->source_name, topic_route_qn, rel_path, 0, 0,
                                 cbm_json_props_checked(topic_props, tn, sizeof(topic_props)));
        if (topic_route_id <= 0) {
            return 0;
        }
    }
    char props[CBM_SZ_2K];
    int pn =
        snprintf(props, sizeof(props), "{\"broker\":\"%s\",\"topic\":\"%s\",\"endpoint\":\"%s\"}",
                 esc_broker, esc_topic, esc_url);
    cbm_gbuf_insert_edge(gbuf, topic_route_id, url_route_id, "INFRA_MAPS",
                         cbm_json_props_checked(props, pn, sizeof(props)));
    return SKIP_ONE;
}

static void cbm_pipeline_process_infra_bindings(cbm_gbuf_t *gbuf, const cbm_file_info_t *files,
                                                CBMFileResult **result_cache, int file_count) {
    int bindings = 0;
    for (int i = 0; i < file_count; i++) {
        if (!result_cache[i]) {
            continue;
        }
        cbm_gbuf_set_edge_writer(gbuf, NULL, files[i].rel_path);
        for (int bi = 0; bi < result_cache[i]->infra_bindings.count; bi++) {
            const CBMInfraBinding *ib = &result_cache[i]->infra_bindings.items[bi];
            if (ib->source_name && ib->target_url) {
                bindings += process_one_infra_binding(gbuf, ib, files[i].rel_path);
            }
        }
        cbm_gbuf_set_edge_writer(gbuf, NULL, NULL);
    }
    if (bindings > 0) {
        char buf[CBM_SZ_16];
        snprintf(buf, sizeof(buf), "%d", bindings);
        cbm_log_info("pass.infra_bindings", "linked", buf);
    }
}

static bool is_infra_file(const char *fp) {
    return fp != NULL &&
           (strstr(fp, ".yaml") != NULL || strstr(fp, ".yml") != NULL ||
            strstr(fp, ".tf") != NULL || strstr(fp, ".hcl") != NULL || strstr(fp, ".toml") != NULL);
}

/* True when a config key names an endpoint THIS service exposes -- a URL other
 * systems call on it: a push subscription's endpoint, a post/callback/webhook
 * URL. Only such keys mint infra Route nodes. Every other config URL is a
 * reference: an upstream dependency, a registry or repository, a docs or
 * runbook link, a changelog's pull-request link, a kubeconfig server. A deny
 * list of those (#521) could not keep up: in 17 infra repositories almost
 * every infra Route came from such a key (deckhouse: 6,240 `pull_request`
 * links). The leaf key decides, compared ignoring case, `_` and `-`. */
static bool is_exposed_endpoint_key(const char *key_path) {
    if (!key_path) {
        return false;
    }
    const char *leaf = strrchr(key_path, '.');
    leaf = leaf ? leaf + SKIP_ONE : key_path;
    char norm[CBM_SZ_64];
    size_t n = 0;
    for (const char *p = leaf; *p && n + 1 < sizeof(norm); p++) {
        if (*p != '_' && *p != '-') {
            norm[n++] = (char)tolower((unsigned char)*p);
        }
    }
    norm[n] = '\0';
    static const char *const endpoints[] = {"pushendpoint", "posturl", "callback",
                                            "callbackurl",  "webhook", "webhookurl"};
    return std::any_of(std::begin(endpoints), std::end(endpoints),
                       [&norm](const char *endpoint) { return strcmp(norm, endpoint) == 0; });
}

/* Try to create an infra Route node from one string_ref. */
static void try_upsert_infra_route(cbm_gbuf_t *gbuf, const CBMStringRef *sr, const char *fp) {
    if (sr->kind != CBM_STRREF_URL || !sr->value || !strstr(sr->value, "://")) {
        return;
    }
    /* Only an endpoint this service exposes is a route it serves (#521). */
    if (!is_exposed_endpoint_key(sr->key_path)) {
        return;
    }
    char url[CBM_ROUTE_QN_SIZE];
    infra_url_route_form(sr->value, url, sizeof(url));
    char route_qn[CBM_ROUTE_QN_SIZE];
    snprintf(route_qn, sizeof(route_qn), "__route__infra__%s", url);
    /* key_path is joined from RAW YAML key node text — a quoted key ("log.level":)
     * keeps its quotes — so it must be escaped before it lands in properties. */
    char route_props[CBM_SZ_512];
    int rn;
    if (sr->key_path) {
        char esc_kp[CBM_SZ_256];
        cbm_json_escape(esc_kp, sizeof(esc_kp), sr->key_path);
        rn = snprintf(route_props, sizeof(route_props),
                      "{\"source\":\"infra\",\"key_path\":\"%s\"}", esc_kp);
    } else {
        rn = snprintf(route_props, sizeof(route_props), "{\"source\":\"infra\"}");
    }
    cbm_gbuf_upsert_node(gbuf, "Route", url, route_qn, fp, 0, 0,
                         cbm_json_props_checked(route_props, rn, sizeof(route_props)));
}

/* A URL string_ref that does NOT denote a route the service serves: a value
 * containing whitespace is a command/sentence with an embedded URL (e.g. a
 * Docker healthcheck `curl --fail http://... || exit 1`); a NULL key_path is a
 * context-less/duplicate ref; any key but an exposed-endpoint key is a
 * reference, not an exposed route. (#521) */
static bool route_sr_denied(const CBMStringRef *sr) {
    if (!sr->value || strchr(sr->value, ' ')) {
        return true;
    }
    if (!sr->key_path) {
        return true;
    }
    /* Secret hygiene: payload values and token-shaped values are denied by
     * value, so no sibling ref of the same URL mints it either. */
    if (infra_payload_key(sr->key_path) || cbm_is_secret_value(sr->value)) {
        return true;
    }
    return !is_exposed_endpoint_key(sr->key_path);
}

static void cbm_pipeline_extract_infra_routes(cbm_gbuf_t *gbuf, const cbm_file_info_t *files,
                                              CBMFileResult **result_cache, int file_count) {
    /* DENY-WINS-BY-VALUE: the same URL is often extracted as several string_refs
     * at different key_path granularities (full path, leaf key, flat). The Route
     * node is keyed by VALUE, so it would be minted if ANY granularity passed the
     * per-ref guard — e.g. a denied full path `registries.terraform-registry.url`
     * is defeated by a sibling leaf `url`. So pass 1 collects every URL value
     * denied under ANY of its refs; pass 2 mints only values never denied. (#521) */
    CBMHashTable *denied = cbm_ht_create(16);
    for (int pass = 0; pass < 2; pass++) {
        for (int i = 0; i < file_count; i++) {
            if (!result_cache[i] || !is_infra_file(files[i].rel_path) ||
                infra_values_file(files[i].rel_path)) {
                continue;
            }
            for (int si = 0; si < result_cache[i]->string_refs.count; si++) {
                const CBMStringRef *sr = &result_cache[i]->string_refs.items[si];
                if (sr->kind != CBM_STRREF_URL || !sr->value || !strstr(sr->value, "://")) {
                    continue;
                }
                if (pass == 0) {
                    if (denied && route_sr_denied(sr)) {
                        cbm_ht_set(denied, sr->value, (void *)1);
                    }
                } else if (!denied || !cbm_ht_has(denied, sr->value)) {
                    try_upsert_infra_route(gbuf, sr, files[i].rel_path);
                }
            }
        }
    }
    cbm_ht_free(denied);
}

void cbm_pipeline_infra_routes(cbm_gbuf_t *gbuf, const cbm_file_info_t *files,
                               CBMFileResult **result_cache, int file_count) {
    cbm_pipeline_extract_infra_routes(gbuf, files, result_cache, file_count);
    cbm_pipeline_process_infra_bindings(gbuf, files, result_cache, file_count);
}

/* Run decorator_tags, configlink, and route matching passes. */
typedef void (*predump_pass_fn)(cbm_pipeline_ctx_t *);
static void predump_deco(cbm_pipeline_ctx_t *ctx) {
    cbm_pipeline_pass_decorator_tags(ctx->gbuf, ctx->project_name);
}
static void predump_route(cbm_pipeline_ctx_t *ctx) {
    cbm_pipeline_create_route_nodes(ctx->gbuf);
}
static void predump_sim(cbm_pipeline_ctx_t *ctx) {
    cbm_pipeline_pass_similarity(ctx);
}
static void predump_sem(cbm_pipeline_ctx_t *ctx) {
    cbm_pipeline_pass_semantic_edges(ctx);
}
static void predump_cfg(cbm_pipeline_ctx_t *ctx) {
    cbm_pipeline_pass_configlink(ctx);
}
static void predump_complexity(cbm_pipeline_ctx_t *ctx) {
    cbm_pipeline_pass_complexity(ctx);
}
static void predump_importance(cbm_pipeline_ctx_t *ctx) {
    cbm_pipeline_pass_importance(ctx);
}

static void run_predump_passes(cbm_pipeline_t *p, cbm_pipeline_ctx_t *ctx) {
    static const struct {
        predump_pass_fn fn;
        const char *name;
        bool moderate_only; /* true = skip in fast mode */
    } passes[] = {
        {predump_deco, "decorator_tags", false},
        {predump_cfg, "configlink", false},
        {predump_route, "route_match", false},
        {predump_sim, "similarity", true},
        {predump_sem, "semantic_edges", true},
        {predump_complexity, "complexity", false},
        /* Importance runs LAST: it reads CALLS/USAGE (extraction) and TESTS
         * (pass_tests, which run_post_extraction runs before this loop), so
         * every edge type its score depends on already exists here. */
        {predump_importance, "importance", false},
    };
    /* Derived from the table, never hand-written: a count that lags a newly
     * appended entry silently skips the LAST pass while every test stays green. */
    enum { PREDUMP_PASS_COUNT = (int)(sizeof(passes) / sizeof(passes[0])) };
    struct timespec t;
    for (int i = 0; i < PREDUMP_PASS_COUNT && !check_cancel(p); i++) {
        /* "moderate_only" passes (similarity/semantic edges) run in FULL,
         * MODERATE and ADVANCED — they are skipped only in FAST. Compare
         * explicitly against FAST rather than `> MODERATE` so ADVANCED
         * (numerically 3) is not mistaken for a lighter mode than FULL. */
        if (passes[i].moderate_only && p->mode == CBM_MODE_FAST) {
            continue;
        }
        cbm_clock_gettime(CLOCK_MONOTONIC, &t);
        passes[i].fn(ctx);
        cbm_log_info("pass.timing", "pass", passes[i].name, "elapsed_ms",
                     itoa_buf((int)elapsed_ms(t)));
    }
}

/* Adapter that lets cbm_pipeline_pass_lsp_cross slot into the seq_passes
 * dispatch table. The cross-file LSP needs the per-file CBMFileResult cache
 * to read defs/imports without re-extracting; in the sequential path that
 * cache is ctx->result_cache (set up by run_sequential_pipeline before
 * launching the dispatch loop). When the cache is unavailable (e.g. if the
 * pipeline opted out of caching), the pass becomes a no-op since there are
 * no extracted results to feed cross-file resolution. */
static int seq_pass_lsp_cross_dispatch(cbm_pipeline_ctx_t *ctx, const cbm_file_info_t *files,
                                       int file_count) {
    if (!ctx || !ctx->result_cache)
        return 0;
    /* Cross-file LSP runs in every mode. */
    return cbm_pipeline_pass_lsp_cross(ctx, files, file_count, ctx->result_cache, NULL);
}

/* The files' definitions, for dump_and_persist_hashes to store. */
static void keep_file_defs(cbm_pipeline_t *p, const cbm_file_info_t *files, int file_count,
                           CBMFileResult *const *cache) {
    struct timespec t;
    cbm_clock_gettime(CLOCK_MONOTONIC, &t);
    delete p->file_defs;
    p->file_defs = new std::vector<cbm::FileDefs>(cbm::pack_file_defs(files, file_count, cache));
    cbm_log_info("pass.timing", "pass", "file_defs", "elapsed_ms", itoa_buf((int)elapsed_ms(t)));
}

void cbm_pipeline_release_seq_cross(cbm_pipeline_ctx_t *ctx) {
    if (ctx->seq_cross_arena_live) {
        cbm_arena_destroy(&ctx->seq_cross_arena);
        ctx->seq_cross_arena_live = false;
    }
    if (ctx->seq_cross_def_modules) {
        for (int i = 0; i < ctx->seq_cross_def_module_count; i++) {
            free(ctx->seq_cross_def_modules[i]);
        }
        free(ctx->seq_cross_def_modules);
        ctx->seq_cross_def_modules = NULL;
        ctx->seq_cross_def_module_count = 0;
    }
}

/* Run the sequential pipeline path: definitions, k8s, lsp_cross, calls, usages, semantic. */
static int run_sequential_pipeline(cbm_pipeline_t *p, cbm_pipeline_ctx_t *ctx,
                                   const cbm_file_info_t *files, int file_count,
                                   struct timespec *t) {
    cbm_log_info("pipeline.mode", "mode", "sequential", "files", itoa_buf(file_count));

    /* Build package map from manifest files (sequential: read manifests directly).
     * Use the repo-walking variant so manifests filtered out by the main
     * discoverer (package.json, composer.json) still feed pkgmap and let
     * workspace imports like `@my/pkg` resolve to their target Module. */
    cbm_pipeline_set_pkgmap(cbm_pkgmap_build_from_repo(ctx->repo_path, files, file_count,
                                                       ctx->project_name, ctx->excluded_dirs,
                                                       ctx->excluded_count));

    CBMFileResult **seq_cache = (CBMFileResult **)calloc(file_count, sizeof(CBMFileResult *));
    if (seq_cache) {
        ctx->result_cache = seq_cache;
    }
    typedef int (*seq_pass_fn)(cbm_pipeline_ctx_t *, const cbm_file_info_t *, int);
    static const struct {
        seq_pass_fn fn;
        const char *name;
        bool ignore_err;
    } seq_passes[] = {
        {cbm_pipeline_pass_definitions, "definitions", false},
        {cbm_pipeline_pass_k8s, "k8s", true},
        {seq_pass_lsp_cross_dispatch, "lsp_cross", true},
        {cbm_pipeline_pass_calls, "calls", false},
        {cbm_pipeline_pass_usages, "usages", false},
        {cbm_pipeline_pass_semantic, "semantic", false},
    };
    int rc = 0;
    for (int si = 0; si < PL_SEQ_PASSES && rc == 0; si++) {
        cbm_clock_gettime(CLOCK_MONOTONIC, t);
        int pr = seq_passes[si].fn(ctx, files, file_count);
        if (pr != 0 && !seq_passes[si].ignore_err) {
            rc = pr;
        }
        cbm_log_info("pass.timing", "pass", seq_passes[si].name, "elapsed_ms",
                     itoa_buf((int)elapsed_ms(*t)));
        if (check_cancel(p)) {
            rc = CBM_NOT_FOUND;
        }
    }
    /* Consume infra bindings (YAML/HCL topic/queue/scheduler → endpoint) so
     * INFRA_MAPS edges also form on the sequential path, not just the parallel
     * one. process_one_infra_binding self-creates the topic Route node when no
     * code-side dispatch created it (e.g. a standalone scheduler manifest). */
    if (seq_cache && rc == 0) {
        cbm_pipeline_infra_routes(p->gbuf, files, seq_cache, file_count);
    }
    if (seq_cache) {
        if (rc == 0) {
            keep_file_defs(p, files, file_count, seq_cache);
        }
        for (int i = 0; i < file_count; i++) {
            if (seq_cache[i]) {
                cbm_free_result(seq_cache[i]);
            }
        }
        free(seq_cache);
        ctx->result_cache = NULL;
    }
    /* Release the lsp_cross pass's shared registries only now: resolved_calls
     * borrowed registry-owned strings that the calls pass read above. The
     * module-QN strings the registries borrow (parked on the ctx by the pass
     * for exactly this lifetime) go with them. */
    cbm_pipeline_release_seq_cross(ctx);
    /* Destroy this thread's TLS parser: the sequential path parses on the
     * CALLING thread (usually main), and a parser left alive here was
     * allocated in the current tree-sitter allocator epoch. A later
     * parallel run switches the global ts allocator to the slab
     * (cbm_slab_install); destroying the stale parser then frees
     * mimalloc-epoch memory through slab_free -> plain free() and libmalloc
     * aborts — the #773 second-index SIGABRT. */
    cbm_destroy_thread_parser();
    return rc;
}

/* Run the parallel pipeline path: extract, registry, resolve, infra, k8s. */
static int run_parallel_pipeline(cbm_pipeline_t *p, cbm_pipeline_ctx_t *ctx,
                                 const cbm_file_info_t *files, int file_count, int worker_count,
                                 struct timespec *t) {
    cbm_log_info("pipeline.mode", "mode", "parallel", "workers", itoa_buf(worker_count), "files",
                 itoa_buf(file_count));
    std::atomic<int64_t> shared_ids;
    atomic_init(&shared_ids, cbm_gbuf_next_id(p->gbuf));
    CBMFileResult **cache = (CBMFileResult **)calloc(file_count, sizeof(CBMFileResult *));
    if (!cache) {
        cbm_log_error("pipeline.err", "phase", "cache_alloc");
        return CBM_NOT_FOUND;
    }
    std::unique_ptr<cbm::ResultStore> result_store;
    char store_env[16];
    const char *store_setting =
        cbm_safe_getenv("CBM_RESULT_STORE", store_env, sizeof(store_env), nullptr);
    if (store_setting && strcmp(store_setting, "1") == 0) {
        std::string error;
        result_store = cbm::ResultStore::create({256ULL * 1024 * 1024, 512ULL * 1024 * 1024,
                                                 (size_t)worker_count, 64ULL * 1024 * 1024 * 1024},
                                                error);
        if (!result_store) {
            cbm_log_error("result_store.create_failed", "reason", error.c_str());
            free(cache);
            return CBM_NOT_FOUND;
        }
        cbm_log_info("result_store.enabled", "mode", "owned_registry_summaries");
    }
    ctx->result_store = result_store.get();
    struct StoreContextReset {
        cbm_pipeline_ctx_t *ctx;
        ~StoreContextReset() {
            ctx->result_store = nullptr;
        }
    } reset_store_context{ctx};
    cbm_clock_gettime(CLOCK_MONOTONIC, t);
    int rc = cbm_parallel_extract(ctx, files, file_count, cache, &shared_ids, worker_count);
    cbm_log_info("pass.timing", "pass", "parallel_extract", "elapsed_ms",
                 itoa_buf((int)elapsed_ms(*t)));
    if (rc != 0 || check_cancel(p)) {
        for (int i = 0; i < file_count; ++i)
            cbm_free_result(cache[i]);
        free(cache);
        return rc != 0 ? rc : CBM_NOT_FOUND;
    }
    cbm_pipeline_sync_next_id(p->gbuf, &shared_ids);
    /* extract -> registry handoff: return the extract phase's freed-but-retained
     * allocator pages to the OS before registry_build allocates. On a 2x Linux
     * index the extract peak holds ~13 GB of reclaimable pages (peak_mb 20.7 vs
     * live rss_mb 7); not returning them pushed the process over the system
     * memory-pressure threshold and got it SIGKILLed at registry entry. */
    cbm_mem_collect();
    cbm_log_info("mem.collect", "phase", "post_extract", "rss_mb",
                 itoa_buf((int)(cbm_mem_rss() / (1024 * 1024))));
    cbm_pipeline_mem_profile("post_extract", p->gbuf, cache, file_count);
    cbm_clock_gettime(CLOCK_MONOTONIC, t);
    rc = cbm_build_registry_from_cache(ctx, files, file_count, cache);
    cbm_log_info("pass.timing", "pass", "registry_build", "elapsed_ms",
                 itoa_buf((int)elapsed_ms(*t)));
    /* The registry build allocated node and edge IDs from the MAIN buffer's own
     * counter while the shared atomic stood still. Resolve workers draw from
     * that atomic, so without this store they hand out IDs the registry phase
     * already used: two different nodes end up with one temp ID, and at dump
     * time every edge that pointed at the first is silently retargeted to
     * whichever node won the temp→final mapping. */
    atomic_store(&shared_ids, cbm_gbuf_next_id(p->gbuf));
    log_phase_mem("registry_build");
    cbm_pipeline_mem_profile("post_registry", p->gbuf, cache, file_count);
    if (rc != 0 || check_cancel(p)) {
        for (int i = 0; i < file_count; i++) {
            if (cache[i]) {
                cbm_free_result(cache[i]);
            }
        }
        free(cache);
        return rc != 0 ? rc : CBM_NOT_FOUND;
    }
    /* Cross-file LSP precondition: build a project-wide CBMLSPDef[]
     * once. The fused resolve_worker invokes cbm_pxc_run_one(_ts) per
     * file using these defs + the file's IMPORTS map, so cross-file
     * type-resolved CALLS land in result->resolved_calls before the
     * CALLS-edge emission. This replaces the old sequential
     * cbm_pipeline_pass_lsp_cross pass which re-read every source from
     * disk and re-parsed every tree on a single thread (~520s on
     * kubernetes). Soft-failure: NULL all_defs / NULL def_modules just
     * mean cross-file LSP no-ops; per-file LSP already ran during
     * extract. */
    cbm_clock_gettime(CLOCK_MONOTONIC, t);
    /* Cross-file LSP (type-aware call/usage resolution across files) — the
     * most expensive phase. CBM_DISABLE_LSP_CROSS=1 opts out (it can SIGSEGV
     * on large TS projects — see #340/#344); with cross-LSP off, all_defs
     * stays NULL and the fused resolver simply no-ops cross-file resolution
     * (per-file LSP already ran during extract). */
    cbm_pxc_project_t cross;
    cbm_pxc_project_build(&cross, ctx, files, file_count, cache);
    cbm_log_info("pass.timing", "pass", "lsp_cross_prepare", "elapsed_ms",
                 itoa_buf((int)elapsed_ms(*t)));
    log_phase_mem("lsp_cross_prepare");
    cbm_pipeline_mem_profile("lsp_cross_prepare", p->gbuf, cache, file_count);
    cbm_clock_gettime(CLOCK_MONOTONIC, t);
    rc = cbm_parallel_resolve(ctx, files, file_count, cache, &shared_ids, worker_count, cross.defs,
                              cross.def_count, cross.def_modules, cross.index, &cross.registries);
    cbm_log_info("pass.timing", "pass", "parallel_resolve", "elapsed_ms",
                 itoa_buf((int)elapsed_ms(*t)));
    log_phase_mem("parallel_resolve");
    cbm_pipeline_mem_profile("post_resolve", p->gbuf, cache, file_count);
    cbm_pxc_project_free(&cross);
    cbm_pipeline_sync_next_id(p->gbuf, &shared_ids);
    /* The sequential calls pass ends with the FastAPI Depends() pass; the
     * parallel resolve does not, so run it here while the results (or the
     * result store's leases) are still held (#2945). */
    if (rc == 0) {
        ctx->result_cache = cache;
        cbm_pipeline_pass_fastapi_depends(ctx, files, file_count);
        ctx->result_cache = NULL;
    }
    cbm_pipeline_infra_routes(p->gbuf, files, cache, file_count);
    if (rc == 0 && !check_cancel(p)) {
        keep_file_defs(p, files, file_count, cache);
    }
    for (int i = 0; i < file_count; i++) {
        if (cache[i]) {
            cbm_free_result(cache[i]);
        }
    }
    free(cache);
    if (result_store) {
        auto stats = result_store->stats();
        cbm_log_info("result_store.released", "records", n_buf(stats.records), "published_bytes",
                     n_buf(stats.published_bytes), "live_leases", n_buf(stats.live_leases));
    }
    /* The extraction results are the bulk of the process (rocksdb: 2.5 GB of a
     * 3.0 GB peak). Freeing them only returns the pages to the allocator, so
     * without this collect the dump's transient arrays are allocated on top of
     * the whole retained-result footprint rather than in place of it. */
    cbm_mem_collect();
    cbm_pipeline_mem_profile("post_free_results", p->gbuf, NULL, 0);
    if (rc != 0) {
        return rc;
    }
    cbm_clock_gettime(CLOCK_MONOTONIC, t);
    cbm_pipeline_pass_k8s(ctx, files, file_count);
    cbm_log_info("pass.timing", "pass", "k8s", "elapsed_ms", itoa_buf((int)elapsed_ms(*t)));
    return check_cancel(p) ? CBM_NOT_FOUND : 0;
}

/* Try the incremental route. True when it ran, with its result in *out_rc;
 * false to proceed with the full one, which replaces the database. */
static bool try_incremental(cbm_pipeline_t *p, cbm_file_info_t *files, int file_count,
                            int *out_rc) {
    char *db_path = resolve_db_path(p);
    if (!db_path) {
        return false;
    }
    struct stat db_st;
    if (stat(db_path, &db_st) != 0) {
        free(db_path);
        return false;
    }
    /* Another directory's database (pipeline_check_foreign_db): nothing in
     * it is this checkout's -- not its file hashes, not its ADR. */
    cbm_store_t *check_store = p->foreign_db ? NULL : cbm_store_open_path(db_path);
    if (p->foreign_db) {
        cbm_log_info("pipeline.route", "path", "foreign_db_reindex");
    }
    if (check_store && cbm_store_check_integrity(check_store)) {
        /* #769: an index written under an older format identity encodes a
         * different QN/node-identity scheme. Patching it incrementally would
         * leave a MIXED graph, so route it through the one-time full rebuild
         * below. A DB written before this mechanism existed reads back 0. */
        int stored_format = 0;
        cbm_store_get_format_version(check_store, &stored_format);
        cbm_file_hash_t *hashes = NULL;
        int hash_count = 0;
        cbm_store_get_file_hashes(check_store, p->project_name, &hashes, &hash_count);
        /* A file added or deleted next to a same-stem directory changes which
         * side of the collision carries the mark (cbm_stem_marks_t). The
         * incremental route never rebuilds Folder nodes, so only a full run
         * re-spells them. Only added/deleted paths are checked. */
        bool stem_changed = false;
        if (hash_count > 0) {
            std::vector<const char *> old_paths((size_t)hash_count);
            for (int i = 0; i < hash_count; i++) {
                old_paths[(size_t)i] = hashes[i].rel_path;
            }
            stem_changed = cbm_stem_marks_set_changed(p->project_name, files, file_count,
                                                      old_paths.data(), hash_count);
        }
        cbm_store_free_file_hashes(hashes, hash_count);
        free(p->saved_brief);
        p->saved_brief = NULL;
        (void)cbm_store_session_brief_get(check_store, p->project_name, &p->saved_brief);
        cbm_store_close(check_store);
        if (stored_format != CBM_INDEX_FORMAT_VERSION) {
            cbm_log_info("pipeline.route", "path", "format_change_reindex", "stored_format",
                         itoa_buf(stored_format));
            p->format_migration = true;
        } else if (stem_changed) {
            cbm_log_info("pipeline.route", "path", "stem_mark_reindex", "stored_hashes",
                         itoa_buf(hash_count));
        } else if (hash_count > 0 && file_count <= hash_count + (hash_count / PAIR_LEN)) {
            cbm_log_info("pipeline.route", "path", "incremental", "stored_hashes",
                         itoa_buf(hash_count));
            int rc = cbm_pipeline_run_incremental(p, db_path, files, file_count);
            if (rc != CBM_INCREMENTAL_NEEDS_FULL) {
                free(db_path);
                *out_rc = rc;
                return true;
            }
            cbm_log_info("pipeline.route", "path", "file_defs_reindex");
        } else if (hash_count > 0) {
            cbm_log_info("pipeline.route", "path", "mode_change_reindex", "stored_hashes",
                         itoa_buf(hash_count), "discovered", itoa_buf(file_count));
        }
    } else if (check_store) {
        cbm_store_close(check_store);
    }
    cbm_log_info("pipeline.route", "path", "reindex", "action", "replacing old db");
    free(db_path);
    return false;
}

/* Take the ADR out of the database the dump is about to replace
 * (project_summaries is otherwise lost, #516). Right before the dump: that
 * database stays in use while the full route runs, and an ADR can be written
 * to it. */
static void pipeline_capture_adr(cbm_pipeline_t *p, const char *db_path) {
    if ((p->foreign_db && !p->foreign_same_repo) || !cbm_file_exists(db_path)) {
        return;
    }
    cbm_store_t *store = cbm_store_open_path(db_path);
    cbm_adr_t existing = {0};
    if (store && cbm_store_adr_get(store, p->project_name, &existing) == CBM_STORE_OK) {
        free(p->saved_adr);
        p->saved_adr = existing.content ? strdup(existing.content) : NULL;
        cbm_store_adr_free(&existing);
    }
    cbm_store_close(store);
}

/* Get platform-specific mtime in nanoseconds. */
/* Test seams (set only under CBM_ENABLE_TEST_SEAMS; see pipeline_internal.h). */
static thread_local void (*g_id_sync_hook)(cbm_gbuf_t *, void *);
static thread_local void *g_id_sync_hook_ctx;
static thread_local void (*g_before_dump_hook)(const cbm_gbuf_t *, void *);
static thread_local void *g_before_dump_hook_ctx;

static int64_t stat_mtime_ns(const struct stat *fst) {
#ifdef __APPLE__
    return ((int64_t)fst->st_mtimespec.tv_sec * PL_NSEC_PER_SEC) +
           (int64_t)fst->st_mtimespec.tv_nsec;
#elif defined(_WIN32)
    return (int64_t)fst->st_mtime * 1000000000LL;
#else
    return ((int64_t)fst->st_mtim.tv_sec * PL_NSEC_PER_SEC) + (int64_t)fst->st_mtim.tv_nsec;
#endif
}

/* Dump graph to SQLite and persist file hashes for incremental indexing. */
static int dump_and_persist_hashes(cbm_pipeline_t *p, const cbm_file_info_t *files, int file_count,
                                   struct timespec *t, const cbm_file_hash_t *versions) {
    cbm_clock_gettime(CLOCK_MONOTONIC, t);
    char db_path[CBM_SZ_1K];
    if (p->db_path) {
        snprintf(db_path, sizeof(db_path), "%s", p->db_path);
    } else {
        const char *cdir = cbm_resolve_cache_dir();
        if (!cdir) {
            cdir = cbm_tmpdir();
        }
        snprintf(db_path, sizeof(db_path), "%s/%s.db", cdir, p->project_name);
    }
    char db_dir[CBM_SZ_1K];
    snprintf(db_dir, sizeof(db_dir), "%s", db_path);
    char *last_slash = strrchr(db_dir, '/');
    if (last_slash) {
        *last_slash = '\0';
        cbm_mkdir_p(db_dir, CBM_DIR_PERMS);
    }
    /* Capture committed counts BEFORE the dump. cbm_gbuf_dump_to_sqlite calls
     * release_gbuf_indexes(), which frees node_by_qn (graph_buffer.c), after
     * which cbm_gbuf_node_count() returns 0. Reading these post-dump left
     * committed_nodes at 0, so the #334 plausibility gate never fired. */
    if (g_before_dump_hook) {
        g_before_dump_hook(p->gbuf, g_before_dump_hook_ctx);
    }
    const int nodes = cbm_gbuf_node_count(p->gbuf);
    const int edges = cbm_gbuf_edge_count(p->gbuf);
    pipeline_capture_adr(p, db_path);
    cbm_pipeline_mem_profile("pre_dump", p->gbuf, NULL, 0);
    int rc = cbm_gbuf_dump_to_sqlite(p->gbuf, db_path);
    if (rc != 0) {
        /* The database of the last run, if any, is still in place. */
        cbm_log_error("pipeline.err", "phase", "dump");
        free(p->saved_adr);
        p->saved_adr = NULL;
        return rc;
    }
    p->committed_nodes = nodes;
    p->committed_edges = edges;
    p->db_committed = true;
    cbm_log_info("pass.timing", "pass", "dump", "elapsed_ms", itoa_buf((int)elapsed_ms(*t)));
    /* Persist-tail spans (phase "persist"): attribute the ~60s that lands here
     * AFTER cbm_gbuf_dump_to_sqlite returns. Active only under CBM_PROFILE. */
    CBM_PROF_START(t_reopen);
    cbm_store_t *hash_store = cbm_store_open_path(db_path);
    CBM_PROF_END("persist", "1_reopen", t_reopen);
    if (hash_store) {
        /* #769: stamp the format identity the graph we just dumped was written
         * under, so a later run can tell a compatible index from a stale one. */
        if (cbm_store_set_format_version(hash_store, CBM_INDEX_FORMAT_VERSION) != CBM_STORE_OK) {
            cbm_log_error("pipeline.err", "phase", "format_version", "project", p->project_name);
        }

        CBM_PROF_START(t_delhash);
        cbm_store_delete_file_hashes(hash_store, p->project_name);
        CBM_PROF_END("persist", "2_delete_file_hashes", t_delhash);

        /* Restore the ADR captured before the dump. Surface a failed restore
         * rather than silently dropping the ADR (the original #516 symptom). */
        CBM_PROF_START(t_adr);
        if (p->saved_adr) {
            if (cbm_store_adr_store(hash_store, p->project_name, p->saved_adr) != CBM_STORE_OK) {
                cbm_log_error("pipeline.err", "phase", "adr_restore", "project", p->project_name);
            }
        }
        CBM_PROF_END("persist", "3_adr_restore", t_adr);

        /* Batch the per-file hash upserts into ONE transaction. The per-file
         * cbm_store_upsert_file_hash path autocommits, i.e. file_count fsyncs
         * (~89k on the kernel); cbm_store_upsert_file_hash_batch wraps the same
         * cached INSERT ... ON CONFLICT upsert in a single begin/commit. Same
         * (project, rel_path, extracted-source sha256, mtime_ns, size) tuples,
         * same replace semantics — only the transaction boundary changes. */
        CBM_PROF_START(t_fh);
        if (cbm_store_upsert_file_hash_batch(hash_store, versions, file_count) != CBM_STORE_OK) {
            cbm_log_error("pipeline.err", "phase", "persist_file_hashes", "project",
                          p->project_name);
        }
        CBM_PROF_END_N("persist", "4_file_hashes", t_fh, file_count);

        if (p->file_defs && !cbm::save_file_defs(hash_store, p->project_name, *p->file_defs)) {
            /* The next update finds them missing and takes the full route. */
            cbm_log_error("pipeline.err", "phase", "persist_file_defs", "project", p->project_name);
        }

        /* Coverage rows (#963): a full run's file_errors plus the by-design
         * discovery exclusions are the complete coverage truth for the
         * project. The dump recreated the DB file, so the separate
         * index_coverage table starts empty — write only when there is
         * something to record (AFTER hashes, so the deleted-file prune inside
         * replace sees the live file set; not_indexed_* kinds are exempt from
         * that prune — deliberately-unindexed paths have no hash rows). */
        /* Per-file skips arrive from the parallel extract merge in worker
         * order, which varies run to run; sort them so the coverage rows (and
         * the MCP skipped[] list built from the same array) do not. */
        if (p->file_errors_count > 1) {
            qsort(p->file_errors, (size_t)p->file_errors_count, sizeof(*p->file_errors),
                  file_error_cmp);
        }

        int cov_total = p->file_errors_count + p->excluded_count + p->ignored_count;
        if (cov_total > 0) {
            cbm_coverage_row_t *cov =
                (cbm_coverage_row_t *)malloc((size_t)cov_total * sizeof(*cov));
            if (cov) {
                int cn = 0;
                for (int i = 0; i < p->file_errors_count; i++) {
                    cov[cn].rel_path = p->file_errors[i].path;
                    cov[cn].kind = p->file_errors[i].phase;
                    cov[cn].detail = p->file_errors[i].reason;
                    cn++;
                }
                for (int i = 0; i < p->excluded_count; i++) {
                    cov[cn].rel_path = p->excluded_dirs[i];
                    cov[cn].kind = "not_indexed_dir";
                    cov[cn].detail = "excluded subtree";
                    cn++;
                }
                for (int i = 0; i < p->ignored_count; i++) {
                    cov[cn].rel_path = p->ignored_files[i].rel_path;
                    cov[cn].kind = "not_indexed_file";
                    cov[cn].detail = p->ignored_files[i].reason;
                    cn++;
                }
                if (cbm_store_coverage_replace(hash_store, p->project_name, cov, cn) !=
                    CBM_STORE_OK) {
                    cbm_log_error("pipeline.err", "phase", "persist_coverage", "project",
                                  p->project_name);
                }
                free(cov);
            }
        }
        if (p->ignored_total > p->ignored_count) {
            cbm_log_warn("index.ignored_capped", "stored", itoa_buf(p->ignored_count), "total",
                         itoa_buf(p->ignored_total));
        }

        /* FTS5 backfill (camelCase-split names + docstring prose in `body`).
         * The column list lives in cbm_store_fts_rebuild() alone, shared with
         * the incremental dump, so the two routes cannot index different
         * columns. It degrades on its own (no body column, no camel splitter). */
        CBM_PROF_START(t_fts);
        (void)cbm_store_fts_rebuild(hash_store);
        CBM_PROF_END("persist", "5_fts_backfill", t_fts);

        cbm_store_close(hash_store);
        cbm_log_info("pass.timing", "pass", "persist_hashes", "files", itoa_buf(file_count));
    }
    free(p->saved_adr);
    p->saved_adr = NULL;
    if (!hash_store) {
        /* No format version either: the next run rebuilds. */
        cbm_log_error("pipeline.err", "phase", "reopen", "project", p->project_name);
        return CBM_STORE_ERR;
    }

    /* Export persistent artifact if enabled */
    cbm_pipeline_set_artifact_stale(p, true);
    if (p->persistence) {
        CBM_PROF_START(t_art);
        int arc = cbm_artifact_export(db_path, p->repo_path, p->project_name, CBM_ARTIFACT_BEST);
        CBM_PROF_END("persist", "6_artifact_export", t_art);
        if (arc != 0) {
            const char *err = cbm_artifact_export_last_error();
            cbm_log_error("pipeline.err", "phase", "artifact_export", "err", err ? err : "unknown");
            /* #1665: snapshot the error of THIS run so the MCP layer names the
             * artifact phase instead of blaming repo_path. */
            (void)snprintf(p->export_error, sizeof(p->export_error), "%s", err ? err : "unknown");
            /* A failed persistence export intentionally fails the run; this used to be ignored. */
            return arc;
        }
        cbm_pipeline_set_artifact_stale(p, false);
    }

    return 0;
}

/* Run githistory pass. */
static int run_githistory(cbm_pipeline_t *p, cbm_pipeline_ctx_t *ctx) {
    struct timespec t_gh;
    cbm_clock_gettime(CLOCK_MONOTONIC, &t_gh);

    cbm_githistory_result_t gh_result = {0};
    cbm_thread_t gh_thread;
    bool gh_threaded = false;
    gh_compute_arg_t gh_arg = {.repo_path = ctx->repo_path, .result = &gh_result};

    if (p->mode != CBM_MODE_FAST) {
        if (effective_worker_count(true) > SKIP_ONE) {
            if (cbm_thread_create(&gh_thread, 0, gh_compute_thread_fn, &gh_arg) == 0) {
                gh_threaded = true;
            }
        }
        if (!gh_threaded) {
            cbm_pipeline_githistory_compute(ctx->repo_path, &gh_result);
            cbm_log_info("pass.timing", "pass", "githistory_compute", "elapsed_ms",
                         itoa_buf((int)elapsed_ms(t_gh)));
        }
    } else {
        cbm_log_info("pass.skip", "pass", "githistory", "reason", "fast_mode");
    }

    if (gh_threaded) {
        cbm_thread_join(&gh_thread);
        cbm_log_info("pass.timing", "pass", "githistory_compute", "elapsed_ms",
                     itoa_buf((int)elapsed_ms(t_gh)));
    }

    int gh_edges = 0;
    if (gh_result.count > 0 || gh_result.file_temporal_count > 0) {
        gh_edges = cbm_pipeline_githistory_apply(ctx, &gh_result);
    }
    cbm_log_info("pass.done", "pass", "githistory", "commits", itoa_buf(gh_result.commit_count),
                 "edges", itoa_buf(gh_edges));
    free(gh_result.couplings);
    free(gh_result.file_temporal);
    return 0;
}

/* ── Pipeline run ────────────────────────────────────────────────── */

/* Run tests + git history. Returns 0 on success. */
static int run_tests_and_history(cbm_pipeline_t *p, cbm_pipeline_ctx_t *ctx,
                                 const cbm_file_info_t *files, int file_count) {
    struct timespec t;
    cbm_clock_gettime(CLOCK_MONOTONIC, &t);
    CBM_PROF_START(t_tests);
    int rc = cbm_pipeline_pass_tests(ctx, files, file_count);
    CBM_PROF_END_N("pipeline", "pass_tests", t_tests, file_count);
    cbm_log_info("pass.timing", "pass", "tests", "elapsed_ms", itoa_buf((int)elapsed_ms(t)));
    if (rc == 0 && !check_cancel(p)) {
        CBM_PROF_START(t_gh);
        rc = run_githistory(p, ctx);
        CBM_PROF_END("pipeline", "pass_githistory", t_gh);
    }
    if (check_cancel(p)) {
        return CBM_NOT_FOUND;
    }
    return rc;
}

#ifdef CBM_ENABLE_TEST_SEAMS
void cbm_pipeline_set_id_sync_hook_for_tests(void (*hook)(cbm_gbuf_t *, void *), void *ctx) {
    g_id_sync_hook = hook;
    g_id_sync_hook_ctx = ctx;
}

void cbm_pipeline_set_before_dump_hook_for_tests(void (*hook)(const cbm_gbuf_t *, void *),
                                                 void *ctx) {
    g_before_dump_hook = hook;
    g_before_dump_hook_ctx = ctx;
}
#endif

void cbm_pipeline_sync_next_id(cbm_gbuf_t *gb, cbm_atomic_int64 *shared_ids) {
    if (g_id_sync_hook) {
        g_id_sync_hook(gb, g_id_sync_hook_ctx);
    }
    /* Raise only: merged worker nodes keep their shared ids, and merged edges
     * take fresh ids from the main counter after the highest of them, so the
     * main counter can end above the shared one. Lowering it to the shared
     * value handed the merged edges' ids out a second time. */
    cbm_gbuf_raise_next_id(gb, atomic_load(shared_ids));
}

#ifdef CBM_ENABLE_TEST_SEAMS
static thread_local void (*after_extract_callback)(void *);
static thread_local void *after_extract_data;
void cbm_pipeline_test_after_extract(void (*callback)(void *), void *data) {
    after_extract_callback = callback;
    after_extract_data = data;
}
#endif

/* Run tests, git history, predump passes, and dump+persist. */
static int run_post_extraction(cbm_pipeline_t *p, cbm_pipeline_ctx_t *ctx,
                               const cbm_file_info_t *files, int file_count,
                               const cbm_file_hash_t *versions) {
    int rc = run_tests_and_history(p, ctx, files, file_count);
    if (rc != 0) {
        return rc;
    }

    CBM_PROF_START(t_predump);
    run_predump_passes(p, ctx);
    CBM_PROF_END("pipeline", "3_predump_passes_total", t_predump);

    if (!check_cancel(p)) {
        struct timespec t;
        CBM_PROF_START(t_dump);
        rc = dump_and_persist_hashes(p, files, file_count, &t, versions);
        CBM_PROF_END("pipeline", "4_dump_and_persist", t_dump);
    }
    return rc;
}

/* Run structure + extraction passes (parallel or sequential). */
static int run_structure_and_extraction(cbm_pipeline_t *p, cbm_pipeline_ctx_t *ctx,
                                        const cbm_file_info_t *files, int file_count) {
    struct timespec t;
    cbm_clock_gettime(CLOCK_MONOTONIC, &t);
    CBM_PROF_START(t_struct);
    pass_structure(p, ctx->stem_marks, files, file_count);
    CBM_PROF_END_N("pipeline", "pass_structure", t_struct, file_count);
    cbm_log_info("pass.timing", "pass", "structure", "elapsed_ms", itoa_buf((int)elapsed_ms(t)));
    if (check_cancel(p)) {
        return CBM_NOT_FOUND;
    }

    int worker_count = effective_worker_count(true);
    CBM_PROF_START(t_extract_total);
    int rc = (worker_count > SKIP_ONE && file_count > CBM_PIPELINE_MIN_FILES_FOR_PARALLEL)
                 ? run_parallel_pipeline(p, ctx, files, file_count, worker_count, &t)
                 : run_sequential_pipeline(p, ctx, files, file_count, &t);
    CBM_PROF_END_N("pipeline", "2_extraction_total", t_extract_total, file_count);
    if (check_cancel(p)) {
        return CBM_NOT_FOUND;
    }
    return rc;
}

/* The stem collisions decide Folder QNs (structure) and Module QNs
 * (extraction); both phases read the one set (upstream f96001f4). */
static int run_extraction_phase(cbm_pipeline_t *p, cbm_pipeline_ctx_t *ctx,
                                const cbm_file_info_t *files, int file_count) {
    cbm_stem_marks_t marks;
    cbm_stem_marks_init(&marks, p->project_name, files, file_count);
    ctx->stem_marks = &marks;
    int rc = run_structure_and_extraction(p, ctx, files, file_count);
    ctx->stem_marks = NULL;
    cbm_stem_marks_free(&marks);
    return rc;
}

/* Above this many nodes a session brief is not recomputed on an incremental
 * run (its queries take seconds there); the previous one is carried over.
 * The SessionStart hook uses the same bound for its live fallback. */
#define PL_BRIEF_RECOMPUTE_MAX_NODES 200000

static int64_t brief_recompute_max_nodes = PL_BRIEF_RECOMPUTE_MAX_NODES;

#ifdef CBM_ENABLE_TEST_SEAMS
void cbm_pipeline_test_set_brief_recompute_max(int64_t nodes) {
    brief_recompute_max_nodes = nodes > 0 ? nodes : PL_BRIEF_RECOMPUTE_MAX_NODES;
}
#endif

/* Store the SessionStart brief inputs in the freshly written database, so the
 * hook reads one row instead of running architecture queries per session.
 * Full runs always recompute. Incremental runs keep a brief that survived
 * (a no-op run leaves the file untouched, so the graph it describes is the
 * same), recompute on small graphs, and otherwise carry the previous brief
 * over (counts as of the last full run) -- unless the stored graph was built
 * from another checkout (verify_content): the previous brief then describes
 * another branch or commit, so it is recomputed whatever the size. That puts
 * the seconds-long queries on switch, pull and commit runs of very large
 * graphs, which already pay for the identity change. Best-effort: a failure
 * leaves no brief, and the hook degrades. */
static void pipeline_refresh_session_brief(cbm_pipeline_t *p, bool full) {
    struct timespec t;
    cbm_clock_gettime(CLOCK_MONOTONIC, &t);
    char *db_path = resolve_db_path(p);
    cbm_store_t *store = db_path ? cbm_store_open_path(db_path) : NULL;
    free(db_path);
    if (!store) {
        return;
    }
    const char *how = "recomputed";
    char *brief = NULL;
    if (!full && cbm_store_session_brief_get(store, p->project_name, &brief) == CBM_STORE_OK) {
        how = "kept";
    } else if (!full && p->saved_brief && !p->verify_content &&
               cbm_store_node_id_ceiling(store) >= brief_recompute_max_nodes) {
        how = "carried";
        if (cbm_store_session_brief_put(store, p->project_name, p->saved_brief) != CBM_STORE_OK) {
            how = "failed";
        }
    } else if (cbm_store_session_brief_compute(store, p->project_name, &brief) != CBM_STORE_OK ||
               cbm_store_session_brief_put(store, p->project_name, brief) != CBM_STORE_OK) {
        how = "failed";
    }
    free(brief);
    cbm_store_close(store);
    cbm_log_info("pass.timing", "pass", "session_brief", "action", how, "elapsed_ms",
                 itoa_buf((int)elapsed_ms(t)));
}

const char *cbm_pipeline_export_error(const cbm_pipeline_t *p) {
    return p ? p->export_error : "";
}

bool cbm_pipeline_branch_stamp_failed(const cbm_pipeline_t *p) {
    return p && p->stamp_failed;
}

/* Park/restore the cache database when the checkout's branch differs from
 * the one it was built for (branch_slots.h). Runs under the index lease,
 * before routing, so the incremental pass sees the restored or seeded graph.
 * Only the default cache database takes part: an explicit db_path is a file
 * the caller owns, and outside git there is no branch to key on. */
/* <db>.stamp-pending: an end-of-run branch stamp was needed and failed, so
 * the database holds a graph under another branch's name. While it exists
 * the database is never parked: its label cannot be trusted. */
static bool stamp_marker_path(const char *db_path, char *out, size_t out_sz) {
    int n = snprintf(out, out_sz, "%s.stamp-pending", db_path ? db_path : "");
    return db_path && n > 0 && (size_t)n < out_sz;
}

static void pipeline_branch_switch(cbm_pipeline_t *p) {
    p->branch_action = CBM_BRANCH_SWITCH_NONE;
    free(p->branch_from);
    p->branch_from = NULL;
    if (!p->default_db_path || !p->db_path || !p->git_ctx.is_git || p->branch_keep < 1) {
        return;
    }
    p->artifact_stale = false;
    char marker[CBM_SZ_4K];
    if (stamp_marker_path(p->db_path, marker, sizeof(marker)) && cbm_file_exists(marker)) {
        /* The run indexes this checkout over the live database and its
         * stamp names it; nothing is parked under the stale label. */
        cbm_log_warn("branch.park_skipped", "project", p->project_name, "reason", "stamp_pending");
        return;
    }
    p->branch_action = cbm_branch_slots_switch(
        p->db_path, p->project_name, cbm_branch_slug_from_qn(p->branch_qn, p->project_name),
        p->repo_path, p->branch_keep, p->branch_budget, &p->branch_from);
    /* A restore replaced the live content; nothing has exported it yet. */
    p->artifact_stale = p->branch_action == CBM_BRANCH_SWITCH_RESTORED;
}

/* Record the checkout this run indexed on the Branch node: the QN (the slot
 * the next run's park step reads) and the properties (branch name, HEAD
 * commit -- the identity session start and index_status compare), with the
 * HAS_BRANCH edge and the node's full-text entry (cbm_store_set_branch). A
 * full run builds the node from the current checkout already; an incremental
 * (or no-op) run keeps the stored structure, which names whichever checkout
 * last ran a full rebuild. Written only when the node or an edge differs, so
 * a no-op run on an unmoved HEAD leaves the file untouched and a torn earlier
 * stamp is repaired. s is open read-write. True when it wrote. */
#ifdef CBM_ENABLE_TEST_SEAMS
static std::atomic<bool> g_fail_stamp{false};
void cbm_pipeline_test_fail_stamp(bool fail) {
    g_fail_stamp = fail;
}
#endif

int cbm_pipeline_stamp_branch_store(cbm_pipeline_t *p, cbm_store_t *s) {
    if (!p || !p->branch_qn) {
        return 0;
    }
    if (!s) {
        return -1;
    }
    char *props = cbm_git_context_props_json_dup(&p->git_ctx);
    const char *props_json = props ? props : "{}";
    const char *name = p->git_ctx.branch ? p->git_ctx.branch : "working-tree";
    int rc = 0;
    if (cbm_store_get_branch(s, p->project_name, NULL, 0, NULL, 0) == CBM_STORE_OK &&
        !cbm_store_branch_is(s, p->project_name, p->branch_qn, name, props_json)) {
        bool skip = false;
#ifdef CBM_ENABLE_TEST_SEAMS
        skip = g_fail_stamp; /* as if the write had failed */
#endif
        bool wrote = !skip && cbm_store_set_branch(s, p->project_name, p->branch_qn, name,
                                                   props_json) == CBM_STORE_OK;
        rc = wrote ? 1 : -1;
        if (!wrote) {
            cbm_log_warn("pipeline.err", "phase", "branch_stamp", "project", p->project_name, "err",
                         cbm_store_error(s));
        }
    }
    free(props);
    return rc;
}

int cbm_pipeline_stamp_branch(cbm_pipeline_t *p, const char *db_path) {
    if (!p || !p->branch_qn || !db_path) {
        return 0;
    }
    /* Check on a read-only connection first: opening read-write is itself a
     * write (WAL setup), which a no-op run must not do. */
    char *props = cbm_git_context_props_json_dup(&p->git_ctx);
    const char *props_json = props ? props : "{}";
    const char *name = p->git_ctx.branch ? p->git_ctx.branch : "working-tree";
    cbm_store_t *s = cbm_store_open_path_query(db_path);
    bool needed = s && cbm_store_get_branch(s, p->project_name, NULL, 0, NULL, 0) == CBM_STORE_OK &&
                  !cbm_store_branch_is(s, p->project_name, p->branch_qn, name, props_json);
    cbm_store_close(s);
    free(props);
    if (!needed) {
        return 0;
    }
    s = cbm_store_open_path(db_path);
    if (!s) {
        cbm_log_warn("pipeline.err", "phase", "branch_stamp", "project", p->project_name);
    }
    int rc = cbm_pipeline_stamp_branch_store(p, s);
    cbm_store_close(s);
    return rc;
}

static int pipeline_run_claimed(cbm_pipeline_t *p);

/* Whether the database this run would write was indexed from another
 * directory: the root it records (projects.root_path) is not this run's.
 * Checked before anything compares branches -- the same branch, commit and
 * bytes in another checkout must not pass for this checkout's index. One
 * small query per run; a database without a recorded root is accepted. */
static void pipeline_check_foreign_db(cbm_pipeline_t *p) {
    p->foreign_db = false;
    p->foreign_same_repo = false;
    char *db_path = resolve_db_path(p);
    cbm_store_t *s =
        db_path && cbm_file_exists(db_path) ? cbm_store_open_path_query(db_path) : NULL;
    cbm_project_t proj = {0};
    if (s && cbm_store_get_project(s, p->project_name, &proj) == CBM_STORE_OK) {
        p->foreign_db = !cbm_root_matches(proj.root_path, p->repo_path);
        if (p->foreign_db) {
            p->foreign_same_repo =
                cbm_branch_db_same_repository(s, p->project_name, proj.root_path, p->repo_path);
            cbm_log_warn("pipeline.foreign_db", "project", p->project_name, "indexed_root",
                         proj.root_path ? proj.root_path : "", "root", p->repo_path);
        }
        cbm_project_free_fields(&proj);
    }
    cbm_store_close(s);
    free(db_path);
}

/* Re-resolve the checkout once the run owns the index. cbm_pipeline_new
 * captured it, but the caller may have waited on the lease or the pipeline
 * lock since, and the slot choice, the Branch node and the stamp must all
 * name the checkout whose files discovery is about to read. */
static void pipeline_refresh_checkout(cbm_pipeline_t *p) {
    cbm_git_context_t fresh;
    (void)cbm_git_context_resolve(p->repo_path, &fresh);
    cbm_git_context_free(&p->git_ctx);
    p->git_ctx = fresh;
    free(p->branch_qn);
    p->branch_qn = cbm_git_context_branch_qn(p->project_name, &p->git_ctx);
}

/* The checkout moved WHILE the run read files, so the graph may mix both
 * states. The run still stamps the identity it started with (the Branch
 * node of a full run already carries it): that is what the graph is mostly
 * built from, and it guarantees a mismatch with the checkout now -- the next
 * session start or index_status sees the difference, and the watcher, which
 * baselines on the HEAD it saw before the run, polls a moved HEAD again. The
 * next incremental pass then re-extracts every file whose bytes changed. */
static void pipeline_note_checkout_moved(const cbm_pipeline_t *p) {
    cbm_branch_id_t start;
    cbm_branch_id_t now;
    cbm_branch_id_from_context(&p->git_ctx, &start);
    if (cbm_branch_id_from_head(p->repo_path, &now) && !cbm_branch_id_same(&start, &now)) {
        cbm_log_warn("pipeline.checkout_moved", "project", p->project_name, "indexed", start.slug,
                     "indexed_head", start.head_sha, "checkout", now.slug, "checkout_head",
                     now.head_sha);
    }
    cbm_branch_id_free(&start);
    cbm_branch_id_free(&now);
}

/* Whether this run's incremental pass must verify same-size files by content.
 * A file can differ in bytes yet keep the stored size and mtime (whole-second
 * timestamps, tools that preserve mtimes, two branches written in the same
 * second), and the mtime shortcut would then keep another checkout's symbols
 * for good. That can only happen when the graph was built from another
 * checkout: a seeded or failed switch, two branches sharing a slot, a parked
 * graph older than its branch, a pull. So compare the identity the database
 * records -- read after the switch, so a restored graph is judged by its own
 * stamp, and before this run stamps anything -- with the checkout now. An
 * unrecorded identity or commit counts as different; a non-git checkout has
 * none. */
static void pipeline_decide_content_check(cbm_pipeline_t *p) {
    p->verify_content = false;
    cbm_branch_id_t current;
    cbm_branch_id_from_context(&p->git_ctx, &current);
    char *db_path = current.known ? resolve_db_path(p) : NULL;
    cbm_store_t *s = db_path ? cbm_store_open_path_query(db_path) : NULL;
    if (s) {
        cbm_branch_id_t indexed;
        /* Strict: the lenient comparison calls a side without a commit a
         * match, which here would accept a graph of unknown age on the same
         * branch (a legacy node with no properties, after a pull) and let the
         * stamp vouch for it. This side comes from git itself
         * (cbm_git_context_resolve), which has a commit on any born branch,
         * reftable included; only an unborn branch has none, and there both
         * sides are empty and nothing can have moved -- so no repository is
         * verified on every run. */
        (void)cbm_branch_id_indexed(s, p->project_name, &indexed);
        p->verify_content = !cbm_branch_id_same_strict(&indexed, &current);
        cbm_branch_id_free(&indexed);
        cbm_store_close(s);
    }
    cbm_branch_id_free(&current);
    free(db_path);
    if (p->verify_content) {
        cbm_log_info("pipeline.verify_content", "project", p->project_name, "reason",
                     "checkout_changed");
    }
}

int cbm_pipeline_run(cbm_pipeline_t *p) {
    if (!p) {
        return CBM_NOT_FOUND;
    }
    p->export_error[0] = '\0';
    p->stamp_failed = false;
    p->db_committed = false;
    p->committed_nodes = -1;
    p->committed_edges = -1;
    int claim_rc = cbm_pipeline_claim_index(p);
    if (claim_rc != 0) {
        return claim_rc;
    }
    // Includes incremental/no-op exits, destructive full rebuild, and artifact
    // export. MCP may already own this lease before artifact bootstrap.
    pipeline_lease_scope lease_scope{p};

    p->artifact_exported = false;
    pipeline_refresh_checkout(p);
    pipeline_check_foreign_db(p);
    if (!p->foreign_db) {
        pipeline_branch_switch(p);
    }
    pipeline_decide_content_check(p);
    int rc = pipeline_run_claimed(p);
    /* The run built or kept a database: a requested export that fails after
     * the commit (here or in the full rebuild) fails the run, but the
     * database is in place and its use must still be recorded. */
    bool indexed = rc == 0 || p->db_committed;
    if (rc == 0 && !check_cancel(p)) {
        char *db_path = resolve_db_path(p);
        /* A stamp alone does not make the artifact stale: when it renames
         * the branch, cbm_artifact_is_current sees the new QN and name below;
         * when it only records a new HEAD commit or checkout path (the commit
         * that added the artifact, another clone), the graph the artifact
         * holds is still this one, and re-exporting it would dirty the tree
         * after every commit. */
        int stamp_rc = cbm_pipeline_stamp_branch(p, db_path);
        bool stamped = stamp_rc != 0;
        if (stamp_rc < 0) {
            /* The database holds this checkout's graph under the branch it
             * names; left so, the next run on another branch would park it
             * as that branch's slot. Fail the run (nothing is exported) and
             * leave the marker that stops the park until a stamp succeeds. */
            cbm_log_error("pipeline.err", "phase", "branch_stamp", "project", p->project_name);
            p->stamp_failed = true;
            rc = CBM_NOT_FOUND;
        }
        char marker[CBM_SZ_4K];
        if (stamp_marker_path(db_path, marker, sizeof(marker))) {
            if (stamp_rc < 0) {
                FILE *mf = cbm_fopen(marker, "wb");
                bool marked = mf != NULL;
                if (mf && fclose(mf) != 0) {
                    marked = false;
                }
                if (!marked) {
                    /* Without the marker nothing would stop the park, and the
                     * failure that stopped the stamp (a full disk, a
                     * read-only cache) may stop this too. A mislabeled graph
                     * must not outlive the run: remove the database (under
                     * the lease); the next run rebuilds it. Unlinking frees
                     * space, so it works where the write did not. */
                    cbm_log_error("pipeline.err", "phase", "stamp_marker", "path", marker, "action",
                                  "remove_db");
                    (void)cbm_unlink(marker);
                    if (cbm_unlink(db_path) == 0) {
                        cbm_remove_db_sidecars(db_path);
                    }
                }
            } else if (cbm_file_exists(marker)) {
                (void)cbm_unlink(marker); /* the label is right again */
            }
        }
        /* Export iff the artifact is behind the live database: a restore
         * with nothing re-extracted, a stamp-only switch, a full rebuild
         * without the persistence flag while an artifact exists, an earlier
         * run's failed export. The dump paths clear artifact_stale when they
         * export themselves, so no run exports twice, and a run right after
         * a successful export finds the metadata current and exports
         * nothing. The artifact directory is not indexed, so an export
         * changes nothing the next run reads: no loop. */
        /* Behind: changed this run after its last export, or -- durable
         * across runs, so a failed export is repaired by any later run --
         * the artifact's metadata no longer matches the live database, or
         * the run asked for an artifact that does not exist yet. */
        /* An export this run made, with no stamp written after it, is
         * current by construction: skip re-hashing the payload it just
         * wrote. A stamp that wrote may have renamed the branch, so the
         * metadata check decides then. */
        bool exists = cbm_artifact_exists(p->repo_path);
        bool trusted = p->artifact_exported && !stamped && exists;
        bool behind = p->artifact_stale || (p->persistence && !exists) ||
                      (exists && !trusted &&
                       !cbm_artifact_is_current(db_path, p->repo_path, p->project_name));
        if (rc == 0 && behind && (p->persistence || exists)) {
            int arc = cbm_artifact_export(db_path, p->repo_path, p->project_name,
                                          p->persistence ? CBM_ARTIFACT_BEST : CBM_ARTIFACT_FAST);
            if (arc != 0) {
                const char *err = cbm_artifact_export_last_error();
                cbm_log_error("pipeline.err", "phase", "artifact_export", "err",
                              err ? err : "unknown");
                /* As the full-index path: an export the caller asked for
                 * fails the run. Refreshing an artifact nobody asked for this
                 * run (persistence off) stays best-effort, like the
                 * incremental path's. */
                if (p->persistence) {
                    rc = arc;
                }
            }
        }
        free(db_path);
        pipeline_note_checkout_moved(p);
    }
    /* Still under the lease (lease_scope releases it on return). */
    if (indexed && p->on_indexed) {
        p->on_indexed(p, p->on_indexed_ud);
    }
    return rc;
}

static int pipeline_run_claimed(cbm_pipeline_t *p) {
    CBM_PROF_START(t_pipeline_total);
    struct timespec t0;
    cbm_clock_gettime(CLOCK_MONOTONIC, &t0);
    cbm_path_alias_collection_t *path_aliases = NULL;
    cbm_cc_index_t *cc_index = NULL;
    /* Hoisted: under C++23 a `goto cleanup` cannot cross an initialized
     * declaration, but it CAN cross an uninitialized declaration of a
     * trivial POD struct. The earlier `goto cleanup` at the discover
     * step would otherwise jump past ctx's init below. */
    cbm_pipeline_ctx_t ctx;
    std::vector<cbm_file_hash_t> file_versions;
    std::vector<char> file_digests;

    /* C/C++ #define Macro nodes (#375) dominate extraction on macro-dense repos
     * (≈49% of nodes on the Linux kernel), so gate them to full mode — moderate
     * and fast skip them entirely. Set before any extraction dispatch. */
    cbm_set_macro_extraction(p->mode == CBM_MODE_FULL);

    /* Load user-defined extension overrides (fail-open: NULL on error) */
    CBM_PROF_START(t_userconfig);
    p->userconfig = cbm_userconfig_load(p->repo_path);
    cbm_set_user_lang_config(p->userconfig);
    CBM_PROF_END("pipeline", "0_userconfig_load", t_userconfig);

    /* Phase 1: Discover files */
    CBM_PROF_START(t_discover);
    /* Cap the size of files handed to the parser (see CBM_DEFAULT_MAX_FILE_SIZE):
     * giant data/generated files under a code extension otherwise wedge the
     * tree-sitter usage walk for minutes. CBM_MAX_FILE_SIZE (bytes, 0=unlimited)
     * overrides the default. */
    int64_t max_file_size = CBM_DEFAULT_MAX_FILE_SIZE;
    char fsz_env[CBM_SZ_32];
    if (cbm_safe_getenv("CBM_MAX_FILE_SIZE", fsz_env, sizeof(fsz_env), NULL) != NULL) {
        char *fsz_end = NULL;
        long long fsz_n = strtoll(fsz_env, &fsz_end, CBM_DECIMAL_BASE);
        if (fsz_end != fsz_env && fsz_n >= 0) {
            max_file_size = (int64_t)fsz_n;
        } else {
            cbm_log_warn("discover.maxfilesize.env.invalid", "value", fsz_env);
        }
    }
    cbm_discover_opts_t opts = {
        .mode = p->mode,
        .ignore_file = NULL,
        .max_file_size = max_file_size,
    };
    cbm_file_info_t *files = NULL;
    int file_count = 0;
    /* Capture skipped subtrees on the pipeline so the MCP layer can report
     * which directories were excluded (#411), plus the individually-ignored
     * files (#963 "purposely not indexed"). Replace any prior lists (e.g. a
     * re-run on the same pipeline) to avoid leaking the previous ones. */
    cbm_discover_free_excluded(p->excluded_dirs, p->excluded_count);
    p->excluded_dirs = NULL;
    p->excluded_count = 0;
    cbm_discover_free_ignored(p->ignored_files, p->ignored_count);
    p->ignored_files = NULL;
    p->ignored_count = 0;
    p->ignored_total = 0;
    int rc = cbm_discover_ex2(p->repo_path, &opts, &files, &file_count, &p->excluded_dirs,
                              &p->excluded_count, &p->ignored_files, &p->ignored_count,
                              &p->ignored_total);
    if (rc != 0) {
        cbm_log_error("pipeline.err", "phase", "discover", "rc", itoa_buf(rc));
    }
    CBM_PROF_END_N("pipeline", "1_discover", t_discover, file_count);
    cbm_log_info("pipeline.discover", "files", itoa_buf(file_count), "elapsed_ms",
                 itoa_buf((int)elapsed_ms(t0)));
    if (rc != 0 || check_cancel(p)) {
        rc = CBM_NOT_FOUND;
        goto cleanup;
    }

    /* Check for existing DB → try incremental */
    if (try_incremental(p, files, file_count, &rc)) {
        cbm_discover_free(files, file_count);
        if (rc == 0 && !check_cancel(p)) {
            pipeline_refresh_session_brief(p, false);
        }
        return rc;
    }
    cbm_log_info("pipeline.route", "path", "full");
    p->files_reparsed = file_count;

    /* Capture source versions before extraction. Changes after this snapshot
     * must remain visible to the next incremental run, even if extraction
     * happens to read a newer version of a file. */
    file_versions.resize((size_t)file_count);
    if (file_count > 0 && (size_t)file_count <= SIZE_MAX / PL_SOURCE_DIGEST_STRIDE) {
        file_digests.assign((size_t)file_count * PL_SOURCE_DIGEST_STRIDE, '\0');
    } else if (file_count > 0) {
        cbm_log_error("pipeline.err", "phase", "source_digest_alloc", "reason", "size_overflow");
    }
    for (int i = 0; i < file_count; i++) {
        auto &version = file_versions[(size_t)i];
        version.project = p->project_name;
        version.rel_path = files[i].rel_path;
        version.sha256 = "";
        version.size = -1;
        struct stat st;
        if (stat(files[i].path, &st) == 0) {
            version.mtime_ns = stat_mtime_ns(&st);
            version.size = st.st_size;
        }
    }

    /* Phase 2: Create graph buffer and registry */
    p->gbuf = cbm_gbuf_new(p->project_name, p->repo_path);
    p->registry = cbm_registry_new();

    /* Phase 2b: Load build-tool path aliases (tsconfig/jsconfig today). NULL
     * when no usable configs are found — non-TS projects pay nothing. */
    path_aliases =
        cbm_load_path_aliases_excluded(p->repo_path, p->excluded_dirs, p->excluded_count);

    /* Phase 2c: Parse compile_commands.json (C/C++ defines + include paths fed
     * to the preprocessor). NULL when absent — non-C/C++ projects pay nothing. */
    cc_index = cbm_cc_index_build(p->repo_path);

    /* Build shared context for pass functions (ctx hoisted above for goto). */
    ctx = (cbm_pipeline_ctx_t){
        .project_name = p->project_name,
        .repo_path = p->repo_path,
        .gbuf = p->gbuf,
        .registry = p->registry,
        .cancelled = &p->cancelled,
        .pipeline = p, /* so passes can record per-file skips (Track B) */
        .mode = (int)p->mode,
        .source_sha256 = file_digests.empty() ? nullptr : file_digests.data(),
        .path_aliases = path_aliases,
        .cc_index = cc_index,
        .excluded_dirs = p->excluded_dirs,
        .excluded_count = p->excluded_count,
    };

    rc = run_extraction_phase(p, &ctx, files, file_count);
    if (rc != 0) {
        goto cleanup;
    }
    for (int i = 0; i < file_count; ++i) {
        char *digest = file_digests.empty()
                           ? nullptr
                           : file_digests.data() + (size_t)i * PL_SOURCE_DIGEST_STRIDE;
        if (digest && digest[0] != '\0') {
            file_versions[(size_t)i].sha256 = digest;
        }
    }

#ifdef CBM_ENABLE_TEST_SEAMS
    if (after_extract_callback) {
        auto callback = after_extract_callback;
        after_extract_callback = nullptr;
        callback(after_extract_data);
    }
#endif

    rc = run_post_extraction(p, &ctx, files, file_count, file_versions.data());
    if (rc != 0) {
        goto cleanup;
    }

    pipeline_refresh_session_brief(p, true);
    cbm_log_info("pipeline.done", "nodes", itoa_buf(cbm_gbuf_node_count(p->gbuf)), "edges",
                 itoa_buf(cbm_gbuf_edge_count(p->gbuf)), "elapsed_ms",
                 itoa_buf((int)elapsed_ms(t0)));
    CBM_PROF_END("pipeline", "TOTAL", t_pipeline_total);

cleanup:
    cbm_pkgmap_free(cbm_pipeline_get_pkgmap());
    cbm_pipeline_set_pkgmap(NULL);
    cbm_pipeline_clear_nsmap();
    cbm_discover_free(files, file_count);
    cbm_gbuf_free(p->gbuf);
    p->gbuf = NULL;
    cbm_registry_free(p->registry);
    p->registry = NULL;
    cbm_path_alias_collection_free(path_aliases);
    cbm_cc_index_free(cc_index);
    /* Clear and free user extension config */
    cbm_set_user_lang_config(NULL);
    cbm_userconfig_free(p->userconfig);
    p->userconfig = NULL;
    return rc;
}
