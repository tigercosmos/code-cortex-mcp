/*
 * pipeline_incremental.c — Disk-based incremental re-indexing.
 *
 * Operates on the existing SQLite DB directly (not RAM-first graph buffer).
 * Compares file mtime+size against stored hashes to classify changed/unchanged.
 * Deletes changed files' nodes (edges cascade via ON DELETE CASCADE),
 * re-parses only changed files through passes into a temp graph buffer,
 * then merges new nodes/edges into the disk DB. Persists updated hashes.
 *
 * Called from pipeline.c when a DB with stored hashes already exists.
 */
#include "foundation/constants.h"

enum { INCR_RING_BUF = 4, INCR_RING_MASK = 3, INCR_TS_BUF = 24, INCR_WAL_BUF = 1040 };
#include "pipeline/pipeline.h"
#include "pipeline/artifact.h"
#include <stdio.h>
#include <time.h>
#include "pipeline/pipeline_internal.h"
#include "store/store.h"
#include "graph_buffer/graph_buffer.h"
#include "discover/discover.h"
#include "foundation/log.h"
#include "foundation/hash_table.h"
#include "foundation/compat.h"
#include "foundation/compat_fs.h"
#include "foundation/platform.h"
#include "foundation/sha256.h"
#include "foundation/str_util.h" // cbm_json_escape, cbm_json_props_checked
#include "helpers.h"             /* cbm_is_test_file */

#include <errno.h>
#include <cctype>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include "foundation/cbm_atomic.h"
#include <stdint.h>
#include <memory>
#include <vector>

static constexpr size_t INCR_SOURCE_DIGEST_STRIDE = CBM_SHA256_HEX_LEN + 1;

#ifdef CBM_ENABLE_TEST_SEAMS
static thread_local void (*after_classify_callback)(void *);
static thread_local void *after_classify_data;
void cbm_pipeline_test_after_classify(void (*callback)(void *), void *data) {
    after_classify_callback = callback;
    after_classify_data = data;
}
#endif

/* ── Constants ───────────────────────────────────────────────────── */

#define CBM_MS_PER_SEC 1000.0
#define CBM_NS_PER_MS 1000000.0
#define CBM_NS_PER_SEC 1000000000LL

/* ── Timing helper (same as pipeline.c) ──────────────────────────── */

static double elapsed_ms(struct timespec start) {
    struct timespec now;
    cbm_clock_gettime(CLOCK_MONOTONIC, &now);
    double s = (double)(now.tv_sec - start.tv_sec);
    double ns = (double)(now.tv_nsec - start.tv_nsec);
    return (s * CBM_MS_PER_SEC) + (ns / CBM_NS_PER_MS);
}

/* itoa into static buffer — matches pipeline.c helper */
static const char *itoa_buf(int v) {
    static thread_local char buf[INCR_RING_BUF][INCR_TS_BUF];
    static thread_local int idx = 0;
    idx = (idx + SKIP_ONE) & INCR_RING_MASK;
    snprintf(buf[idx], sizeof(buf[idx]), "%d", v);
    return buf[idx];
}

/* Upstream #1300: the purge of stale per-file nodes can run for a long time on
 * a large persisted graph, and it logged nothing until it finished — a stall
 * there and a clean worker exit left no trace of where the run was. Progress
 * is counts only: a ceiling stride keeps it to at most
 * INCR_PURGE_PROGRESS_STEPS lines plus the final one, never one per file. */
enum { INCR_PURGE_PROGRESS_STEPS = 20 };

static void incr_purge_progress(int done, int total, struct timespec start) {
    int stride = (total + INCR_PURGE_PROGRESS_STEPS - SKIP_ONE) / INCR_PURGE_PROGRESS_STEPS;
    if (stride < SKIP_ONE) {
        stride = SKIP_ONE;
    }
    if (done % stride == 0 || done == total) {
        cbm_log_info("incremental.purge.progress", "files_done", itoa_buf(done), "files_total",
                     itoa_buf(total), "elapsed_ms", itoa_buf((int)elapsed_ms(start)));
    }
}

/* ── Platform-portable mtime_ns ──────────────────────────────────── */

static int64_t stat_mtime_ns(const struct stat *st) {
#ifdef __APPLE__
    return ((int64_t)st->st_mtimespec.tv_sec * CBM_NS_PER_SEC) + (int64_t)st->st_mtimespec.tv_nsec;
#elif defined(_WIN32)
    return (int64_t)st->st_mtime * CBM_NS_PER_SEC;
#else
    return ((int64_t)st->st_mtim.tv_sec * CBM_NS_PER_SEC) + (int64_t)st->st_mtim.tv_nsec;
#endif
}

/* ── File classification ─────────────────────────────────────────── */

struct classified_version {
    int64_t mtime_ns = 0;
    int64_t size = -1; /* A failed stat must force another parse. */
    char sha256[CBM_SHA256_HEX_LEN + 1] = {0};
};

static bool stored_sha_valid(const cbm_file_hash_t *h) {
    bool valid = h->sha256 && strlen(h->sha256) == CBM_SHA256_HEX_LEN;
    for (size_t j = 0; valid && j < CBM_SHA256_HEX_LEN; ++j) {
        valid = isxdigit((unsigned char)h->sha256[j]) != 0;
    }
    return valid;
}

/* An empty file on disk where the stored row is an empty file too: the same
 * bytes, whatever the mtime. Extraction records no digest for an empty file
 * (its row's sha256 is ""), so the content check below cannot settle it; a
 * checkout that deletes and recreates an empty __init__.py would otherwise
 * re-extract it, and with it run the whole incremental pass, on every switch
 * back to a parked branch. */
static bool empty_both(const cbm_file_hash_t *h, const struct stat *st) {
    return h->size == 0 && st->st_size == 0;
}

/* SHA-256 of a file's bytes, the same digest extraction records over the
 * buffer it parses. False when the file cannot be read in full. */
static bool file_sha256_hex(const char *path, char out[CBM_SHA256_HEX_LEN + 1]) {
    FILE *f = cbm_fopen(path, "rb");
    if (!f) {
        return false;
    }
    cbm_sha256_ctx c;
    cbm_sha256_init(&c);
    enum { CHUNK = 64 * 1024 };
    std::vector<unsigned char> buf(CHUNK);
    size_t n;
    while ((n = fread(buf.data(), 1, buf.size(), f)) > 0) {
        cbm_sha256_update(&c, buf.data(), n);
    }
    bool ok = ferror(f) == 0;
    (void)fclose(f);
    if (!ok) {
        return false;
    }
    uint8_t digest[CBM_SHA256_DIGEST_LEN];
    cbm_sha256_final(&c, digest);
    static const char hex[] = "0123456789abcdef";
    for (int i = 0; i < CBM_SHA256_DIGEST_LEN; i++) {
        out[i * 2] = hex[digest[i] >> 4];
        out[(i * 2) + 1] = hex[digest[i] & 0xF];
    }
    out[CBM_SHA256_HEX_LEN] = '\0';
    return true;
}

/* Classify discovered files against stored hashes using mtime+size.
 * Returns a boolean array: changed[i] = true if files[i] needs re-parsing.
 * Caller must free the returned array.
 *
 * Same size under a new mtime is settled by content: `git checkout` rewrites
 * every file that differs between two branches, so after switching back to a
 * branch whose database was parked (branch_slots.h) those files carry new
 * mtimes over the very bytes the stored graph was built from. Hashing them is
 * a read; re-extracting them is a parse. Such files are unchanged, and
 * refreshed[i] marks that their stored row needs the new mtime.
 *
 * verify_content (the stored graph was built from another checkout) settles
 * same size AND same mtime by content too: there the pair proves nothing. */
static bool *classify_files(cbm_file_info_t *files, int file_count, cbm_file_hash_t *stored,
                            int stored_count, int *out_changed, int *out_unchanged,
                            classified_version *versions, bool *refreshed, bool verify_content) {
    bool *changed = (bool *)calloc((size_t)file_count, sizeof(bool));
    if (!changed) {
        return NULL;
    }

    int n_changed = 0;
    int n_unchanged = 0;

    /* Build lookup: rel_path -> stored hash */
    CBMHashTable *ht =
        cbm_ht_create(stored_count > 0 ? (size_t)stored_count * PAIR_LEN : (size_t)CBM_SZ_64);
    for (int i = 0; i < stored_count; i++) {
        cbm_ht_set(ht, stored[i].rel_path, &stored[i]);
    }

    for (int i = 0; i < file_count; i++) {
        struct stat st;
        if (stat(files[i].path, &st) != 0) {
            changed[i] = true;
            n_changed++;
            continue;
        }
        versions[i] = {stat_mtime_ns(&st), st.st_size};
        cbm_file_hash_t *h = (cbm_file_hash_t *)cbm_ht_get(ht, files[i].rel_path);
        if (!h) {
            changed[i] = true;
            n_changed++;
            continue;
        }

        if (st.st_size != h->size) {
            changed[i] = true;
            n_changed++;
        } else if (stat_mtime_ns(&st) != h->mtime_ns || verify_content) {
            char digest[CBM_SHA256_HEX_LEN + 1] = "";
            if (empty_both(h, &st) ||
                (stored_sha_valid(h) && file_sha256_hex(files[i].path, digest) &&
                 strcmp(digest, h->sha256) == 0)) {
                snprintf(versions[i].sha256, sizeof(versions[i].sha256), "%s", digest);
                if (refreshed && stat_mtime_ns(&st) != h->mtime_ns) {
                    refreshed[i] = true;
                }
                n_unchanged++;
            } else {
                changed[i] = true;
                n_changed++;
            }
        } else {
            if (stored_sha_valid(h)) {
                snprintf(versions[i].sha256, sizeof(versions[i].sha256), "%s", h->sha256);
            }
            n_unchanged++;
        }
    }

    cbm_ht_free(ht);
    *out_changed = n_changed;
    *out_unchanged = n_unchanged;
    return changed;
}

/* Classify stored files that are absent from current discovery. Returns the
 * count of truly-deleted files (output via out_deleted) and ALSO collects
 * mode-skipped files into out_mode_skipped (caller frees both).
 *
 * A stored file is classified as:
 *   - "deleted"      — `stat()` returns ENOENT or ENOTDIR. Its nodes will
 *                       be purged and its hash row dropped.
 *   - "deleted"      — also any file under CBM_ARTIFACT_DIR, which no mode
 *                       discovers (an older build indexed it).
 *   - "mode-skipped" — `stat()` succeeds. The file exists on disk but the
 *                       current discovery pass didn't visit it (e.g. excluded
 *                       by FAST_SKIP_DIRS in fast/moderate mode). Its nodes
 *                       must be preserved AND its hash row must be carried
 *                       forward into the new DB so subsequent reindexes can
 *                       still see it as "known" rather than treating it as
 *                       new-or-deleted.
 *
 * Without this distinction, a fast-mode reindex after a full-mode index
 * would silently purge every file under `tools/`, `scripts/`, `bin/`,
 * `build/`, `docs/`, `__tests__/`, etc. — see task
 * claude-connectors/codebase-memory-index-repository-is-destructive-...
 * and the 2026-04-13 Skyline incident (packages/mcp/src/tools/ vanished
 * from a live graph mid-session).
 *
 * Mode-skipped hash preservation is the second half of the additive-merge
 * contract: dump_and_persist re-upserts these hash rows so the next reindex
 * can correctly detect a real on-disk deletion of a mode-skipped file (as
 * opposed to seeing it as "never existed" → noop → orphaned graph nodes).
 *
 * Fail-safe rules (preserve nodes on uncertainty):
 *   - repo_path NULL → log error and preserve everything (return 0
 *     deletions, empty mode_skipped). The caller contract is that
 *     repo_path is required; a NULL means a misconfigured pipeline,
 *     not a deletion signal.
 *   - snprintf truncation (combined path ≥ CBM_SZ_4K) → preserve. We can't
 *     reliably stat a truncated path. Treat as mode-skipped.
 *   - stat() errno != ENOENT/ENOTDIR (EACCES, EIO, ELOOP, transient NFS,
 *     etc.) → preserve. The file may exist; we just can't see it right now.
 *     Treat as mode-skipped.
 *
 * Note: we use stat() (not lstat()) on purpose. A symlink whose target was
 * deleted should be classified as deleted from the indexer's perspective
 * because the indexer follows symlinks during discovery — a stale symlink
 * has no source to parse. */
/* Whether rel_path lies under the indexer's own artifact directory
 * (CBM_ARTIFACT_DIR, at any depth, as discovery skips it). */
static bool in_artifact_dir(const char *rel_path) {
    static const size_t n = sizeof(CBM_ARTIFACT_DIR) - 1;
    for (const char *s = rel_path; s && *s;) {
        if (strncmp(s, CBM_ARTIFACT_DIR, n) == 0 && (s[n] == '/' || s[n] == '\\')) {
            return true;
        }
        const char *sep = strpbrk(s, "/\\");
        s = sep ? sep + 1 : NULL;
    }
    return false;
}

static int find_deleted_files(const char *repo_path, cbm_file_info_t *files, int file_count,
                              cbm_file_hash_t *stored, int stored_count, bool verify_content,
                              char ***out_deleted, cbm_file_hash_t **out_mode_skipped,
                              int *out_mode_skipped_count) {
    *out_deleted = NULL;
    *out_mode_skipped = NULL;
    *out_mode_skipped_count = 0;

    if (!repo_path) {
        /* Misconfigured pipeline. Preserve everything rather than risk
         * silently re-introducing the destructive overwrite this function
         * was rewritten to prevent. */
        cbm_log_error("incremental.err", "msg", "find_deleted_files_null_repo_path");
        return 0;
    }

    CBMHashTable *current = cbm_ht_create((size_t)file_count * PAIR_LEN);
    for (int i = 0; i < file_count; i++) {
        cbm_ht_set(current, files[i].rel_path, &files[i]);
    }

    int del_count = 0;
    int del_cap = CBM_SZ_64;
    char **deleted = (char **)malloc((size_t)del_cap * sizeof(char *));
    if (!deleted) {
        cbm_log_error("incremental.err", "msg", "find_deleted_files_oom");
        cbm_ht_free(current);
        return 0;
    }

    int ms_count = 0;
    int ms_cap = CBM_SZ_64;
    cbm_file_hash_t *mode_skipped =
        (cbm_file_hash_t *)malloc((size_t)ms_cap * sizeof(cbm_file_hash_t));
    if (!mode_skipped) {
        cbm_log_error("incremental.err", "msg", "find_deleted_files_oom_ms");
        free(deleted);
        cbm_ht_free(current);
        return 0;
    }

    for (int i = 0; i < stored_count; i++) {
        if (cbm_ht_get(current, stored[i].rel_path)) {
            continue; /* still visited by current pass */
        }
        /* Not in current discovery — check if it's truly deleted or just
         * mode-skipped (excluded by FAST_SKIP_DIRS etc.). */
        bool preserve = false;
        char abs_path[CBM_SZ_4K];
        int n = snprintf(abs_path, sizeof(abs_path), "%s/%s", repo_path, stored[i].rel_path);
        if (in_artifact_dir(stored[i].rel_path)) {
            /* Discovery never visits the artifact directory in any mode; a
             * row for it is left from a build that indexed it, so purge it
             * whether or not the file is still there. */
        } else if (n < 0 || n >= (int)sizeof(abs_path)) {
            /* Truncation or encoding error — can't reliably stat. Preserve. */
            cbm_log_warn("incremental.path_truncated", "rel_path", stored[i].rel_path);
            preserve = true;
        } else {
            struct stat st;
            if (stat(abs_path, &st) == 0) {
                /* File exists on disk — mode-skipped, not deleted. When the
                 * stored graph was built from another checkout
                 * (verify_content), that holds only for the same bytes: this
                 * mode will not re-extract the file, so a changed one is
                 * purged rather than kept with the other checkout's symbols
                 * (the next run that discovers it extracts it afresh). A file
                 * that stats but cannot be read has unknown bytes, not other
                 * ones: kept, as a failed stat keeps it below, since this
                 * mode would never re-extract it once purged. */
                char digest[CBM_SHA256_HEX_LEN + 1];
                preserve = !verify_content || empty_both(&stored[i], &st);
                if (!preserve && !stored_sha_valid(&stored[i])) {
                    /* No digest to compare against (a row from before
                     * digests were stored, or a malformed one): the bytes
                     * are unknown, not known to differ. Kept, like an
                     * unreadable file; purged, this mode could never
                     * re-extract it. */
                    cbm_log_warn("incremental.digest_unknown", "rel_path", stored[i].rel_path);
                    preserve = true;
                } else if (!preserve) {
                    errno = 0;
                    if (!file_sha256_hex(abs_path, digest)) {
                        cbm_log_warn("incremental.stat_uncertain", "rel_path", stored[i].rel_path,
                                     "errno", itoa_buf(errno));
                        preserve = true;
                    } else {
                        preserve = strcmp(digest, stored[i].sha256) == 0;
                    }
                }
            } else if (errno != ENOENT && errno != ENOTDIR) {
                /* Transient or permission error — fail safe by preserving.
                 * EACCES, EIO, ELOOP, ENAMETOOLONG, etc. */
                cbm_log_warn("incremental.stat_uncertain", "rel_path", stored[i].rel_path, "errno",
                             itoa_buf(errno));
                preserve = true;
            }
        }

        if (preserve) {
            /* Carry forward the existing hash row so subsequent reindexes
             * can correctly classify this file. */
            if (ms_count >= ms_cap) {
                ms_cap *= PAIR_LEN;
                cbm_file_hash_t *tmp =
                    (cbm_file_hash_t *)realloc(mode_skipped, (size_t)ms_cap * sizeof(*tmp));
                if (!tmp) {
                    cbm_log_error("incremental.err", "msg", "find_deleted_files_realloc_oom_ms");
                    break;
                }
                mode_skipped = tmp;
            }
            char *rp = strdup(stored[i].rel_path);
            char *sh = stored[i].sha256 ? strdup(stored[i].sha256) : NULL;
            if (!rp || (stored[i].sha256 && !sh)) {
                /* OOM mid-record. Drop this entry rather than persist a
                 * row with a NULL rel_path that would silently fail the
                 * NOT NULL constraint in upsert and reintroduce the
                 * orphaned-node bug. */
                cbm_log_error("incremental.err", "msg", "find_deleted_files_strdup_oom", "rel_path",
                              stored[i].rel_path);
                free(rp);
                free(sh);
                break;
            }
            mode_skipped[ms_count].project = NULL; /* unused by upsert API */
            mode_skipped[ms_count].rel_path = rp;
            mode_skipped[ms_count].sha256 = sh;
            mode_skipped[ms_count].mtime_ns = stored[i].mtime_ns;
            mode_skipped[ms_count].size = stored[i].size;
            ms_count++;
            continue;
        }

        /* File is truly gone — record for purge. */
        if (del_count >= del_cap) {
            del_cap *= PAIR_LEN;
            char **tmp = (char **)realloc(deleted, (size_t)del_cap * sizeof(char *));
            if (!tmp) {
                cbm_log_error("incremental.err", "msg", "find_deleted_files_realloc_oom");
                break;
            }
            deleted = tmp;
        }
        deleted[del_count++] = strdup(stored[i].rel_path);
    }

    cbm_ht_free(current);
    *out_deleted = deleted;
    *out_mode_skipped = mode_skipped;
    *out_mode_skipped_count = ms_count;
    return del_count;
}

/* Free a mode_skipped array allocated by find_deleted_files. */
static void free_mode_skipped(cbm_file_hash_t *ms, int count) {
    if (!ms) {
        return;
    }
    for (int i = 0; i < count; i++) {
        free((void *)ms[i].rel_path);
        free((void *)ms[i].sha256);
    }
    free(ms);
}

/* ── Inbound cross-file edge preservation (incremental correctness) ──
 *
 * The purge step (cbm_gbuf_delete_by_file) removes a changed file's nodes,
 * and the cascade then drops every edge referencing them — INCLUDING inbound
 * edges whose source lives in an UNCHANGED file (e.g. StudyService.grade ->
 * SM2.review, or a Folder -> File containment edge). Because incremental only
 * re-parses the changed files, the resolution passes never regenerate those
 * inbound edges, so the graph silently loses cross-file CALLS / USAGE /
 * CONTAINS_FILE / INHERITS / ... edges on every edit and diverges from a
 * clean full reindex (which resolves every file).
 *
 * Fix: snapshot the inbound cross-file edges into changed files BEFORE the
 * purge, keyed by endpoint qualified_name (stable across re-parse), then
 * re-link them AFTER re-resolution + post-passes. Notes:
 *   - Only edges whose target is in a changed file and whose source is NOT
 *     are snapshotted; edges out of a changed file are regenerated when that
 *     file is re-resolved.
 *   - Edge types recomputed wholesale by post-passes (SIMILAR_TO,
 *     SEMANTICALLY_RELATED) are skipped — re-linking a stale snapshot could
 *     add edges a full reindex would not produce.
 *   - cbm_gbuf_insert_edge dedups, so re-linking an edge the resolver already
 *     recreated is a harmless no-op.
 *   - A target whose qualified_name no longer exists (symbol deleted or
 *     renamed by the edit) is dropped — matching full-reindex semantics. */

typedef struct {
    char *source_qn;
    char *target_qn;
    char *type;
    char *props;
} cbm_saved_edge_t;

typedef struct {
    cbm_gbuf_t *gbuf;
    CBMHashTable *changed_paths; /* rel_path -> non-NULL sentinel (membership set) */
    cbm_saved_edge_t *items;
    int count;
    int cap;
} cbm_edge_capture_t;

/* Edge types that must NOT be re-linked from the pre-purge snapshot, because a
 * full reindex (re)computes them via a pass whose result can differ from the
 * snapshot — restoring a stale copy could leave wrong properties or even an
 * edge a full reindex would not produce:
 *   - SIMILAR_TO / SEMANTICALLY_RELATED: rebuilt wholesale by the incremental
 *     post-passes (similarity / semantic_edges) over a drifting corpus.
 *   - FILE_CHANGES_WITH (git-history coupling) and DATA_FLOWS (route data flow):
 *     produced only by full-pipeline post-passes (githistory / route_nodes)
 *     that do NOT run during incremental; they remain a known incremental
 *     limitation rather than something to restore stale.
 * Every other edge type IS safe to re-link, by one of two routes that both
 * match a full reindex: edges re-emitted by the per-file resolution passes that
 * run incrementally (CALLS, USAGE, DEFINES, DEFINES_METHOD, INHERITS,
 * IMPLEMENTS) are deduped on re-link, while structural containment edges
 * (CONTAINS_FILE, CONTAINS_FOLDER) — which the full-only structure pass does
 * NOT regenerate incrementally — are preserved precisely by this snapshot. */
static bool incr_edge_type_is_recomputed(const char *type) {
    return type && (strcmp(type, "SIMILAR_TO") == 0 || strcmp(type, "SEMANTICALLY_RELATED") == 0 ||
                    strcmp(type, "FILE_CHANGES_WITH") == 0 || strcmp(type, "DATA_FLOWS") == 0);
}

/* cbm_gbuf_foreach_edge visitor: snapshot inbound cross-file edges into
 * changed files so they survive the purge and can be re-linked afterward. */
static void incr_capture_inbound_edge(const cbm_gbuf_edge_t *edge, void *userdata) {
    cbm_edge_capture_t *cap = (cbm_edge_capture_t *)userdata;
    if (incr_edge_type_is_recomputed(edge->type)) {
        return;
    }
    const cbm_gbuf_node_t *src = cbm_gbuf_find_by_id(cap->gbuf, edge->source_id);
    const cbm_gbuf_node_t *tgt = cbm_gbuf_find_by_id(cap->gbuf, edge->target_id);
    if (!src || !tgt || !src->qualified_name || !tgt->qualified_name || !src->file_path ||
        !tgt->file_path) {
        return;
    }
    /* Keep only edges that the purge would orphan permanently: target is in a
     * changed file (its node is deleted + re-created), source is NOT (its file
     * is never re-parsed, so the resolver won't regenerate the edge). */
    if (!cbm_ht_get(cap->changed_paths, tgt->file_path) ||
        cbm_ht_get(cap->changed_paths, src->file_path)) {
        return;
    }
    if (cap->count >= cap->cap) {
        int ncap = (cap->cap > 0) ? cap->cap * PAIR_LEN : CBM_SZ_64;
        cbm_saved_edge_t *tmp =
            (cbm_saved_edge_t *)realloc(cap->items, (size_t)ncap * sizeof(*tmp));
        if (!tmp) {
            cbm_log_warn("incremental.edge_snapshot_oom", "captured", itoa_buf(cap->count));
            return; /* best-effort: stop capturing, keep what we have */
        }
        cap->items = tmp;
        cap->cap = ncap;
    }
    cbm_saved_edge_t *s = &cap->items[cap->count];
    s->source_qn = strdup(src->qualified_name);
    s->target_qn = strdup(tgt->qualified_name);
    s->type = strdup(edge->type);
    s->props = strdup(edge->properties_json ? edge->properties_json : "{}");
    if (!s->source_qn || !s->target_qn || !s->type || !s->props) {
        free(s->source_qn);
        free(s->target_qn);
        free(s->type);
        free(s->props);
        return;
    }
    cap->count++;
}

/* Re-link snapshotted inbound edges to the freshly re-created target nodes.
 * Returns the number of edges re-linked. */
static int incr_restore_inbound_edges(cbm_gbuf_t *gbuf, cbm_edge_capture_t *cap) {
    int restored = 0;
    for (int i = 0; i < cap->count; i++) {
        cbm_saved_edge_t *s = &cap->items[i];
        const cbm_gbuf_node_t *src = cbm_gbuf_find_by_qn(gbuf, s->source_qn);
        const cbm_gbuf_node_t *tgt = cbm_gbuf_find_by_qn(gbuf, s->target_qn);
        if (src && tgt) {
            cbm_gbuf_insert_edge(gbuf, src->id, tgt->id, s->type, s->props);
            restored++;
        }
    }
    return restored;
}

static void incr_free_edge_capture(cbm_edge_capture_t *cap) {
    for (int i = 0; i < cap->count; i++) {
        free(cap->items[i].source_qn);
        free(cap->items[i].target_qn);
        free(cap->items[i].type);
        free(cap->items[i].props);
    }
    free(cap->items);
    cap->items = NULL;
    cap->count = 0;
    cap->cap = 0;
}

/* ── Persist file hashes ─────────────────────────────────────────── */

/* Persist file hash rows for the current discovery and any mode-skipped
 * files preserved from the previous DB.
 *
 * Partial-failure policy: an `upsert` failure on any single row is logged
 * as a warning and the loop continues. We deliberately do NOT abort the
 * whole reindex on a single bad row — partial preservation is better than
 * total loss, and a transient failure on one file should not invalidate
 * the entire incremental update. The trade-off is that a silently-failed
 * row produces the same downstream effect as if the file were never
 * indexed at all (forced re-parse on the next run for current-files,
 * potential orphaned-node revival for mode_skipped). The warning surface
 * is the only signal that something went wrong. */
static void persist_hashes(cbm_store_t *store, const char *project, cbm_file_info_t *files,
                           int file_count, const cbm_file_hash_t *mode_skipped,
                           int mode_skipped_count, const classified_version *versions) {
    int current_failed = 0;
    int ms_failed = 0;

    /* Preserve the classified source version. A later edit must remain
     * different from this row so the next run discovers it. Re-statting here
     * would incorrectly acknowledge source that was never parsed. */
    for (int i = 0; i < file_count; i++) {
        int rc = cbm_store_upsert_file_hash(store, project, files[i].rel_path, versions[i].sha256,
                                            versions[i].mtime_ns, versions[i].size);
        if (rc != CBM_STORE_OK) {
            cbm_log_warn("incremental.persist_hash_failed", "scope", "current", "rel_path",
                         files[i].rel_path, "rc", itoa_buf(rc));
            current_failed++;
        }
    }

    /* Mode-skipped (preserved): re-upsert hash rows from the previous DB
     * so the next reindex can still classify these files correctly. Without
     * this, an orphaned-node bug emerges where:
     *   - full mode indexes everything
     *   - fast mode runs and drops mode-skipped hash rows
     *   - file is then deleted on disk
     *   - next reindex's stored hashes don't include the file → noop or
     *     can't detect the deletion → graph nodes for the deleted file
     *     remain forever (or until a destructive rebuild).
     *
     * A failure here is more serious than a current-files failure because
     * it can revive the orphaned-node bug for that specific file. Logged
     * with scope=mode_skipped so the warning is searchable. */
    if (mode_skipped) {
        for (int i = 0; i < mode_skipped_count; i++) {
            int rc =
                cbm_store_upsert_file_hash(store, project, mode_skipped[i].rel_path,
                                           mode_skipped[i].sha256 ? mode_skipped[i].sha256 : "",
                                           mode_skipped[i].mtime_ns, mode_skipped[i].size);
            if (rc != CBM_STORE_OK) {
                cbm_log_warn("incremental.persist_hash_failed", "scope", "mode_skipped", "rel_path",
                             mode_skipped[i].rel_path, "rc", itoa_buf(rc));
                ms_failed++;
            }
        }
    }

    if (current_failed > 0 || ms_failed > 0) {
        cbm_log_warn("incremental.persist_summary", "current_failed", itoa_buf(current_failed),
                     "mode_skipped_failed", itoa_buf(ms_failed));
    }
}

/* ── Registry seed visitor ────────────────────────────────────────── */

/* Labels the full-index definition pass seeds into the registry
 * (pass_definitions.c — KEEP IN SYNC). Incremental re-resolution must see the
 * SAME symbol set, or it diverges from a clean full reindex: seeding extra
 * container nodes (File / Module / Folder / ...) lets a type usage like `Word`
 * resolve to the same-named Module node instead of the Class node. Membership is
 * defined once by cbm_label_is_registry_symbol (helpers.cpp) — the same
 * predicate pass_definitions.cpp / pass_parallel.cpp seed through, so
 * divergence is impossible by construction. */
static bool incr_label_is_registry_symbol(const char *label) {
    return cbm_label_is_registry_symbol(label);
}

/* Callback for cbm_gbuf_foreach_node: seed the registry with the existing
 * project's definition symbols so the resolver can match cross-file symbols
 * during incremental. Mirrors the full-index registry contents exactly so an
 * incremental re-resolve picks the same nodes a full reindex would. */
typedef struct {
    cbm_registry_t *registry;
    const char *project;        /* bounds Python function-local detection per file */
    CBMHashTable *lang_by_path; /* rel_path -> (CBMLanguage + 1) of every discovered file;
                                 * keys borrowed */
} registry_seed_t;

/* The language discovery gave a stored node's file (user extension mappings
 * included), as the full index extracted it with; CBM_LANG_COUNT when the file
 * is not in the current discovery. */
static CBMLanguage incr_node_language(const registry_seed_t *seed, const cbm_gbuf_node_t *node) {
    void *v = seed->lang_by_path && node->file_path
                  ? cbm_ht_get(seed->lang_by_path, node->file_path)
                  : NULL;
    return v ? (CBMLanguage)((uintptr_t)v - SKIP_ONE) : CBM_LANG_COUNT;
}

static void registry_visitor(const cbm_gbuf_node_t *node, void *userdata) {
    const registry_seed_t *seed = (const registry_seed_t *)userdata;
    cbm_registry_t *r = seed->registry;
    if (!incr_label_is_registry_symbol(node->label)) {
        return;
    }
    /* A generated member stays out of the short-name index here as in the
     * full index (pass_definitions.cpp); its stored node carries the mark
     * (the incremental gbuf is loaded with full properties). */
    if (cbm_node_props_generated(node->properties_json)) {
        cbm_registry_add_qn_only(r, node->qualified_name, node->label);
        return;
    }
    /* The registry records each entry's language: a C# reference-assembly
     * stub (a `.ref.` QN) and a Python def's function-local detection (#1548)
     * depend on it, and a test caller's ranking skips other languages. A
     * `.ref.` QN takes its language from the file name. */
    CBMLanguage file_lang = incr_node_language(seed, node);
    CBMLanguage lang = CBM_LANG_COUNT;
    if (node->qualified_name && strstr(node->qualified_name, ".ref.") && node->file_path) {
        const char *slash = strrchr(node->file_path, '/');
        lang = cbm_language_for_filename(slash ? slash + 1 : node->file_path);
    } else {
        /* Every entry carries its file's language, as the full index
         * registers it (the registry ranks a test caller's candidates by it). */
        lang = file_lang;
    }
    /* Same per-file bound as the full index (pass_definitions.cpp). Nodes load
     * in id order and a file's defs are inserted parent first, so the enclosing
     * function is seeded before its locals. */
    size_t prefix_len = lang == CBM_LANG_PYTHON
                            ? cbm_pipeline_fqn_symbol_prefix_len(seed->project, node->file_path)
                            : 0;
    /* The full index's test verdict (pass_definitions.cpp): the extractor's
     * (stored as is_test) OR its file rule on the node's file and the language
     * the full index extracted it with OR the test-double path rule. */
    bool is_test = cbm_node_is_test(node) || cbm_is_test_file(node->file_path, file_lang) ||
                   cbm_registry_test_double_path(node->file_path);
    cbm_registry_add_lang_in_module(r, node->name, node->qualified_name, node->label, lang,
                                    prefix_len, is_test);
}

/* Run parallel or sequential extract+resolve for changed files. */
static void run_extract_resolve(cbm_pipeline_ctx_t *ctx, cbm_file_info_t *changed_files, int ci) {
    struct timespec t;

    /* Per-file LSP always runs (every mode). Cross-file LSP stays disabled in
     * incremental regardless (cbm_parallel_resolve is called with NULL
     * cross_registries below). */

#define MIN_FILES_FOR_PARALLEL_INCR 50
    int worker_count = cbm_default_worker_count(true);
    bool use_parallel = (worker_count > SKIP_ONE && ci > MIN_FILES_FOR_PARALLEL_INCR);

    if (use_parallel) {
        cbm_log_info("incremental.mode", "mode", "parallel", "workers", itoa_buf(worker_count),
                     "changed", itoa_buf(ci));

        std::atomic<int64_t> shared_ids;
        atomic_init(&shared_ids, cbm_gbuf_next_id(ctx->gbuf));

        CBMFileResult **cache = (CBMFileResult **)calloc(ci, sizeof(CBMFileResult *));
        if (cache) {
            cbm_clock_gettime(CLOCK_MONOTONIC, &t);
            cbm_parallel_extract(ctx, changed_files, ci, cache, &shared_ids, worker_count);
            cbm_pipeline_sync_next_id(ctx->gbuf, &shared_ids);
            cbm_log_info("pass.timing", "pass", "incr_extract", "elapsed_ms",
                         itoa_buf((int)elapsed_ms(t)));

            cbm_clock_gettime(CLOCK_MONOTONIC, &t);
            cbm_build_registry_from_cache(ctx, changed_files, ci, cache);
            cbm_log_info("pass.timing", "pass", "incr_registry", "elapsed_ms",
                         itoa_buf((int)elapsed_ms(t)));

            /* Incremental skips cross-file LSP precondition build — it would need
             * all_defs from the full project, not just the changed slice. Per-file
             * LSP (run inside cbm_extract_file) still fires; cross-file resolution
             * is deferred to the next full re-index. Pass NULL/0/NULL to make the
             * fused step in resolve_worker a no-op. (Correct incremental cross-file
             * resolution requires the full-project def set — plan.md WS1B/WS1C.) */
            cbm_clock_gettime(CLOCK_MONOTONIC, &t);
            cbm_parallel_resolve(ctx, changed_files, ci, cache, &shared_ids, worker_count, NULL, 0,
                                 NULL, NULL /* module_def_index */,
                                 NULL /* cross_registries — incremental skips Tier 2 prebuild */);
            cbm_pipeline_sync_next_id(ctx->gbuf, &shared_ids);
            cbm_log_info("pass.timing", "pass", "incr_resolve", "elapsed_ms",
                         itoa_buf((int)elapsed_ms(t)));

            /* FastAPI Depends() edges: the sequential calls pass runs this
             * itself; the parallel resolve does not (#2945). */
            CBMFileResult **saved_cache = ctx->result_cache;
            ctx->result_cache = cache;
            cbm_pipeline_pass_fastapi_depends(ctx, changed_files, ci);
            ctx->result_cache = saved_cache;

            for (int j = 0; j < ci; j++) {
                if (cache[j]) {
                    cbm_free_result(cache[j]);
                }
            }
            free(cache);
        }
    } else {
        cbm_log_info("incremental.mode", "mode", "sequential", "changed", itoa_buf(ci));
        cbm_pipeline_pass_definitions(ctx, changed_files, ci);
        cbm_pipeline_pass_calls(ctx, changed_files, ci);
        cbm_pipeline_pass_usages(ctx, changed_files, ci);
        cbm_pipeline_pass_semantic(ctx, changed_files, ci);
    }
}

/* Run post-extraction passes (tests, decorator tags, configlink). */
static void run_postpasses(cbm_pipeline_ctx_t *ctx, cbm_file_info_t *changed_files, int ci,
                           const char *project) {
    struct timespec t;

    cbm_clock_gettime(CLOCK_MONOTONIC, &t);
    cbm_pipeline_pass_tests(ctx, changed_files, ci);
    cbm_log_info("pass.timing", "pass", "incr_tests", "elapsed_ms", itoa_buf((int)elapsed_ms(t)));

    cbm_clock_gettime(CLOCK_MONOTONIC, &t);
    cbm_pipeline_pass_decorator_tags(ctx->gbuf, project);
    cbm_log_info("pass.timing", "pass", "incr_decorator_tags", "elapsed_ms",
                 itoa_buf((int)elapsed_ms(t)));

    cbm_clock_gettime(CLOCK_MONOTONIC, &t);
    cbm_pipeline_pass_configlink(ctx);
    cbm_log_info("pass.timing", "pass", "incr_configlink", "elapsed_ms",
                 itoa_buf((int)elapsed_ms(t)));

    /* SIMILAR_TO + SEMANTICALLY_RELATED edges only in moderate/full modes */
    if (ctx->mode <= CBM_MODE_MODERATE) {
        cbm_clock_gettime(CLOCK_MONOTONIC, &t);
        cbm_pipeline_pass_similarity(ctx);
        cbm_log_info("pass.timing", "pass", "incr_similarity", "elapsed_ms",
                     itoa_buf((int)elapsed_ms(t)));

        cbm_clock_gettime(CLOCK_MONOTONIC, &t);
        cbm_pipeline_pass_semantic_edges(ctx);
        cbm_log_info("pass.timing", "pass", "incr_semantic_edges", "elapsed_ms",
                     itoa_buf((int)elapsed_ms(t)));
    }
}
/* Delete old DB and dump merged graph + hashes to disk.
 * Mode-skipped hash rows are preserved across the rebuild so subsequent
 * reindexes can correctly distinguish "never indexed" from "indexed but
 * not visited this pass". */
static void dump_and_persist(cbm_pipeline_t *p, cbm_gbuf_t *gbuf, const char *db_path,
                             const char *project, cbm_file_info_t *files, int file_count,
                             const cbm_file_hash_t *mode_skipped, int mode_skipped_count,
                             const char *repo_path, const cbm_coverage_row_t *cov, int cov_count,
                             const classified_version *versions) {
    struct timespec t;
    cbm_clock_gettime(CLOCK_MONOTONIC, &t);

    /* The re-dump below starts project_summaries empty: carry the ADR over,
     * as the full rebuild does (#516). No ADR needs nothing; one that cannot
     * be read is lost with the old file, so say so -- and wait for a writer as
     * long as the writes of this run do. */
    enum { ADR_BUSY_MS = 10000 };
    char *saved_adr = NULL;
    cbm_store_t *adr_store = cbm_store_open_path_query_wait(db_path, ADR_BUSY_MS, NULL);
    cbm_adr_t adr = {0};
    int adr_rc = adr_store ? cbm_store_adr_get(adr_store, project, &adr) : CBM_STORE_ERR;
    if (adr_rc == CBM_STORE_OK) {
        saved_adr = adr.content ? strdup(adr.content) : NULL;
    } else if (adr_rc != CBM_STORE_NOT_FOUND) {
        cbm_log_error("incremental.err", "msg", "adr_unreadable", "project", project);
    }
    cbm_store_adr_free(&adr);
    cbm_store_close(adr_store);

    cbm_unlink(db_path);
    char wal[INCR_WAL_BUF];
    char shm[INCR_WAL_BUF];
    snprintf(wal, sizeof(wal), "%s-wal", db_path);
    snprintf(shm, sizeof(shm), "%s-shm", db_path);
    cbm_unlink(wal);
    cbm_unlink(shm);

    int dump_rc = cbm_gbuf_dump_to_sqlite(gbuf, db_path);
    cbm_log_info("incremental.dump", "rc", itoa_buf(dump_rc), "elapsed_ms",
                 itoa_buf((int)elapsed_ms(t)));

    bool stamp_failed = false;
    cbm_store_t *hash_store = cbm_store_open_path(db_path);
    if (hash_store) {
        /* #769: this path DELETES and re-dumps the DB, so the format stamp has
         * to be re-applied here as well as on the full-index dump. Without it
         * every run after an incremental reads user_version 0 and is forced
         * through a needless full rebuild. */
        if (cbm_store_set_format_version(hash_store, CBM_INDEX_FORMAT_VERSION) != CBM_STORE_OK) {
            cbm_log_error("incremental.err", "msg", "format_version", "project", project);
        }

        persist_hashes(hash_store, project, files, file_count, mode_skipped, mode_skipped_count,
                       versions);

        if (saved_adr && cbm_store_adr_store(hash_store, project, saved_adr) != CBM_STORE_OK) {
            cbm_log_error("incremental.err", "msg", "adr_restore", "project", project);
        }

        /* Coverage rows (#963): re-write the merged set into the rebuilt DB
         * (AFTER hashes, so the deleted-file prune sees the live file set). */
        if (cov_count > 0 &&
            cbm_store_coverage_replace(hash_store, project, cov, cov_count) != CBM_STORE_OK) {
            cbm_log_error("incremental.err", "msg", "persist_coverage", "project", project);
        }

        /* FTS5 rebuild after incremental dump.  The btree dump path bypasses
         * any triggers that could have kept nodes_fts synchronized, so we
         * rebuild from the nodes table here.  See the full-dump path in
         * pipeline.cpp for the matching logic — both route through the one
         * writer, so a node re-dumped here keeps its prose `body` column. */
        (void)cbm_store_fts_rebuild(hash_store);

        /* The stored structure names the checkout of the last full rebuild;
         * name this one before the artifact below copies the database. After
         * the FTS rebuild, so the stamp finds the Branch node's entry and
         * replaces it (cbm_store_set_branch). */
        if (dump_rc == 0 && !atomic_load(cbm_pipeline_cancelled_ptr(p))) {
            stamp_failed = cbm_pipeline_stamp_branch_store(p, hash_store) < 0;
        }

        cbm_store_close(hash_store);
    }
    free(saved_adr);

    /* Auto-update artifact if one already exists (persistence was enabled
     * previously). Not after a failed stamp: the copy would carry the new
     * graph under the old branch; the end-of-run stamp retries, and exports
     * only once it holds. */
    cbm_pipeline_set_artifact_stale(p, true);
    if (!stamp_failed && repo_path && cbm_artifact_exists(repo_path) &&
        cbm_artifact_export(db_path, repo_path, project, CBM_ARTIFACT_FAST) == 0) {
        cbm_pipeline_set_artifact_stale(p, false);
    }
}

/* ── Incremental pipeline entry point ────────────────────────────── */

int cbm_pipeline_run_incremental(cbm_pipeline_t *p, const char *db_path, cbm_file_info_t *files,
                                 int file_count) {
    struct timespec t0;
    cbm_clock_gettime(CLOCK_MONOTONIC, &t0);

    const char *project = cbm_pipeline_project_name(p);

    /* Open existing disk DB */
    cbm_store_t *store = cbm_store_open_path(db_path);
    if (!store) {
        cbm_log_error("incremental.err", "msg", "open_db_failed", "path", db_path);
        return CBM_NOT_FOUND;
    }

    /* Load stored file hashes */
    cbm_file_hash_t *stored = NULL;
    int stored_count = 0;
    cbm_store_get_file_hashes(store, project, &stored, &stored_count);

    /* Classify files */
    int n_changed = 0;
    int n_unchanged = 0;
    std::vector<classified_version> versions((size_t)file_count);
    std::unique_ptr<bool[]> refreshed(new bool[(size_t)file_count + 1]());
    bool *is_changed =
        classify_files(files, file_count, stored, stored_count, &n_changed, &n_unchanged,
                       versions.data(), refreshed.get(), cbm_pipeline_verify_content(p));

    /* Classify stored files absent from current discovery: truly-deleted
     * (purge) vs mode-skipped (preserve nodes AND hash rows). */
    char **deleted = NULL;
    cbm_file_hash_t *mode_skipped = NULL;
    int mode_skipped_count = 0;
    int deleted_count = find_deleted_files(cbm_pipeline_repo_path(p), files, file_count, stored,
                                           stored_count, cbm_pipeline_verify_content(p), &deleted,
                                           &mode_skipped, &mode_skipped_count);

    cbm_log_info("incremental.classify", "changed", itoa_buf(n_changed), "unchanged",
                 itoa_buf(n_unchanged), "deleted", itoa_buf(deleted_count), "mode_skipped",
                 itoa_buf(mode_skipped_count));

#ifdef CBM_ENABLE_TEST_SEAMS
    if (after_classify_callback) {
        auto callback = after_classify_callback;
        after_classify_callback = nullptr;
        callback(after_classify_data);
    }
#endif

    /* Fast path: nothing changed → skip. The on-disk DB is left untouched,
     * which means existing hash rows (including for any mode-skipped files
     * that were already preserved by an earlier run) remain intact. */
    if (n_changed == 0 && deleted_count == 0) {
        cbm_log_info("incremental.noop", "reason", "no_changes");
        cbm_pipeline_set_files_reparsed(p, 0);
        /* Content matched under a new mtime (classify_files): record the new
         * mtime, or every later run would hash those files again. */
        for (int i = 0; i < file_count; i++) {
            if (refreshed[i] && cbm_store_upsert_file_hash(store, project, files[i].rel_path,
                                                           versions[i].sha256, versions[i].mtime_ns,
                                                           versions[i].size) != CBM_STORE_OK) {
                cbm_log_warn("incremental.persist_hash_failed", "scope", "refresh", "rel_path",
                             files[i].rel_path);
            }
        }
        free(is_changed);
        free(deleted);
        free_mode_skipped(mode_skipped, mode_skipped_count);
        cbm_store_free_file_hashes(stored, stored_count);
        cbm_store_close(store);
        return 0;
    }

    cbm_store_free_file_hashes(stored, stored_count);

    /* Coverage rows (#963): the dump below rebuilds the DB file, wiping the
     * separate index_coverage table — capture the previous rows now (store
     * still open) so entries for files NOT re-extracted this run survive. */
    cbm_coverage_row_t *old_cov = NULL;
    int old_cov_count = 0;
    (void)cbm_store_coverage_get(store, project, &old_cov, &old_cov_count);

    /* Build list of changed files */
    cbm_file_info_t *changed_files =
        (n_changed > 0) ? (cbm_file_info_t *)malloc((size_t)n_changed * sizeof(cbm_file_info_t))
                        : NULL;
    std::vector<classified_version *> changed_versions((size_t)n_changed);
    std::vector<char> changed_digests;
    if (n_changed > 0 && (size_t)n_changed <= SIZE_MAX / INCR_SOURCE_DIGEST_STRIDE) {
        changed_digests.assign((size_t)n_changed * INCR_SOURCE_DIGEST_STRIDE, '\0');
    } else if (n_changed > 0) {
        cbm_log_error("incremental.err", "phase", "source_digest_alloc", "reason", "size_overflow");
    }
    int ci = 0;
    for (int i = 0; i < file_count; i++) {
        if (is_changed[i]) {
            changed_files[ci] = files[i];
            changed_versions[(size_t)ci] = &versions[(size_t)i];
            ci++;
        }
    }
    free(is_changed);

    cbm_log_info("incremental.reparse", "files", itoa_buf(ci));
    cbm_pipeline_set_files_reparsed(p, ci);

    struct timespec t;

    /* Step 1: Load existing graph into RAM */
    cbm_clock_gettime(CLOCK_MONOTONIC, &t);
    cbm_gbuf_t *existing = cbm_gbuf_new(project, cbm_pipeline_repo_path(p));
    int load_rc = cbm_gbuf_load_from_db(existing, db_path, project);
    cbm_log_info("incremental.load_db", "rc", itoa_buf(load_rc), "nodes",
                 itoa_buf(cbm_gbuf_node_count(existing)), "edges",
                 itoa_buf(cbm_gbuf_edge_count(existing)), "elapsed_ms",
                 itoa_buf((int)elapsed_ms(t)));

    if (load_rc != 0) {
        cbm_log_error("incremental.err", "msg", "load_db_failed");
        cbm_gbuf_free(existing);
        free(changed_files);
        for (int i = 0; i < deleted_count; i++) {
            free(deleted[i]);
        }
        free(deleted);
        free_mode_skipped(mode_skipped, mode_skipped_count);
        cbm_store_free_coverage(old_cov, old_cov_count);
        cbm_store_close(store);
        return CBM_NOT_FOUND;
    }

    cbm_store_close(store);

    /* Snapshot inbound cross-file edges into changed files BEFORE purging, so
     * the cascade delete doesn't permanently drop edges whose source lives in
     * an unchanged (never-re-parsed) file. Re-linked after re-resolution. */
    cbm_edge_capture_t edge_cap = {0};
    edge_cap.gbuf = existing;
    {
        CBMHashTable *changed_paths =
            cbm_ht_create(ci > 0 ? (size_t)ci * PAIR_LEN : (size_t)CBM_SZ_64);
        for (int i = 0; i < ci; i++) {
            cbm_ht_set(changed_paths, changed_files[i].rel_path, &changed_files[i]);
        }
        edge_cap.changed_paths = changed_paths;
        cbm_clock_gettime(CLOCK_MONOTONIC, &t);
        cbm_gbuf_foreach_edge(existing, incr_capture_inbound_edge, &edge_cap);
        edge_cap.changed_paths = NULL;
        cbm_ht_free(changed_paths); /* keys borrowed from changed_files; not freed here */
    }
    cbm_log_info("incremental.edge_snapshot", "captured", itoa_buf(edge_cap.count), "elapsed_ms",
                 itoa_buf((int)elapsed_ms(t)));

    /* Step 2: Purge stale nodes */
    cbm_clock_gettime(CLOCK_MONOTONIC, &t);
    int purge_total = ci + deleted_count;
    cbm_log_info("incremental.purge.start", "changed", itoa_buf(ci), "deleted",
                 itoa_buf(deleted_count));
    for (int i = 0; i < ci; i++) {
        cbm_gbuf_delete_by_file(existing, changed_files[i].rel_path);
        incr_purge_progress(i + SKIP_ONE, purge_total, t);
    }
    for (int i = 0; i < deleted_count; i++) {
        cbm_gbuf_delete_by_file(existing, deleted[i]);
        free(deleted[i]);
        incr_purge_progress(ci + i + SKIP_ONE, purge_total, t);
    }
    free(deleted);
    cbm_log_info("incremental.purge", "elapsed_ms", itoa_buf((int)elapsed_ms(t)));

    /* Step 3-5: Registry + extract + resolve */
    cbm_registry_t *registry = cbm_registry_new();
    cbm_clock_gettime(CLOCK_MONOTONIC, &t);
    registry_seed_t seed = {registry, project, cbm_ht_create((uint32_t)file_count * PAIR_LEN)};
    for (int i = 0; seed.lang_by_path && i < file_count; i++) {
        if (files[i].rel_path) {
            cbm_ht_set(seed.lang_by_path, files[i].rel_path,
                       (void *)((uintptr_t)files[i].language + SKIP_ONE));
        }
    }
    cbm_gbuf_foreach_node(existing, registry_visitor, &seed);
    if (seed.lang_by_path) {
        cbm_ht_free(seed.lang_by_path);
    }
    cbm_log_info("incremental.registry_seed", "symbols", itoa_buf(cbm_registry_size(registry)),
                 "elapsed_ms", itoa_buf((int)elapsed_ms(t)));

    /* Discovery exclusions (gitignore + skip dirs) captured by the run that
     * routed here. Borrowed from the pipeline so the auxiliary repo walks
     * (pkgmap via merge_pkg_entries, path aliases) skip excluded subtrees on
     * incremental runs too — same borrow as the full path (#792/#804). */
    char **excluded_dirs = NULL;
    int excluded_count = 0;
    cbm_pipeline_get_excluded(p, &excluded_dirs, &excluded_count);

    cbm_stem_marks_t stem_marks;
    cbm_stem_marks_init(&stem_marks, project, files, file_count);
    cbm_path_alias_collection_t *path_aliases =
        cbm_load_path_aliases_excluded(cbm_pipeline_repo_path(p), excluded_dirs, excluded_count);
    cbm_cc_index_t *cc_index = cbm_cc_index_build(cbm_pipeline_repo_path(p));

    cbm_pipeline_ctx_t ctx = {
        .project_name = project,
        .repo_path = cbm_pipeline_repo_path(p),
        .gbuf = existing,
        .registry = registry,
        .cancelled = cbm_pipeline_cancelled_ptr(p),
        .pipeline = p, /* so passes can record per-file skips (Track B) */
        .mode = cbm_pipeline_get_mode(p),
        .source_sha256 = changed_digests.empty() ? nullptr : changed_digests.data(),
        .path_aliases = path_aliases,
        .cc_index = cc_index,
        .excluded_dirs = excluded_dirs,
        .excluded_count = excluded_count,
        /* Re-extracted files spell their Module QNs from the stem collisions
         * of the whole discovered set, as in a full run. */
        .stem_marks = &stem_marks,
        .namespace_map_partial = true, /* maps are built from changed files only */
    };

    for (int i = 0; i < ci; i++) {
        char *file_qn = cbm_pipeline_fqn_compute(project, changed_files[i].rel_path, "__file__");
        if (file_qn) {
            /* #994: the name must be the BASENAME with extension props,
             * mirroring the full build's File node (pipeline.cpp) — upserts
             * match by QN, so any other name here renames the node in place
             * and the incremental graph diverges from a full build. */
            const char *rel = changed_files[i].rel_path;
            const char *slash = strrchr(rel, '/');
            const char *basename = slash ? slash + SKIP_ONE : rel;
            char props[CBM_SZ_256];
            const char *ext = strrchr(basename, '.');
            char ext_escaped[CBM_SZ_64]; /* filename slice: may hold a quote */
            cbm_json_escape(ext_escaped, (int)sizeof(ext_escaped), ext ? ext : "");
            int pn = snprintf(props, sizeof(props), "{\"extension\":\"%s\"}", ext_escaped);
            cbm_gbuf_upsert_node(existing, "File", basename, file_qn, rel, 0, 0,
                                 cbm_json_props_checked(props, pn, sizeof(props)));
            free(file_qn);
        }
    }

    run_extract_resolve(&ctx, changed_files, ci);
    for (int i = 0; i < ci; ++i) {
        const char *digest = changed_digests.empty()
                                 ? nullptr
                                 : changed_digests.data() + (size_t)i * INCR_SOURCE_DIGEST_STRIDE;
        if (changed_versions[(size_t)i] && digest && digest[0] != '\0') {
            memcpy(changed_versions[(size_t)i]->sha256, digest, INCR_SOURCE_DIGEST_STRIDE);
        }
    }
    cbm_pipeline_pass_k8s(&ctx, changed_files, ci);
    run_postpasses(&ctx, changed_files, ci, project);

    /* Coverage rows (#963): merge = previous FAILURE rows for files NOT
     * re-extracted this run + this run's fresh entries (changed files replace
     * their old rows — a file that parses cleanly now simply contributes
     * nothing, so its stale flag dies here). By-design not_indexed_* rows are
     * NOT carried over: discovery runs completely on every route, so this
     * run's excluded dirs + ignored files are the fresh, authoritative set.
     * Rows for deleted files are pruned against file_hashes inside the
     * replace. Borrowed strings: old_cov and the pipeline own them past the
     * dump_and_persist call below. */
    cbm_file_error_t *run_errs = NULL;
    int run_err_count = 0;
    cbm_pipeline_get_file_errors(p, &run_errs, &run_err_count);
    char **run_excluded = NULL;
    int run_excluded_count = 0;
    cbm_pipeline_get_excluded(p, &run_excluded, &run_excluded_count);
    cbm_ignored_file_t *run_ignored = NULL;
    int run_ignored_count = 0;
    cbm_pipeline_get_ignored(p, &run_ignored, &run_ignored_count, NULL);
    cbm_coverage_row_t *cov = NULL;
    int cov_n = 0;
    int cov_cap = old_cov_count + run_err_count + run_excluded_count + run_ignored_count;
    if (cov_cap > 0) {
        cov = (cbm_coverage_row_t *)malloc((size_t)cov_cap * sizeof(*cov));
    }
    if (cov) {
        CBMHashTable *changed_set =
            cbm_ht_create(ci > 0 ? (size_t)ci * PAIR_LEN : (size_t)CBM_SZ_64);
        for (int i = 0; i < ci; i++) {
            cbm_ht_set(changed_set, changed_files[i].rel_path, &changed_files[i]);
        }
        for (int i = 0; i < old_cov_count; i++) {
            bool by_design = old_cov[i].kind && strncmp(old_cov[i].kind, "not_indexed", 11) == 0;
            if (!by_design && old_cov[i].rel_path &&
                !cbm_ht_get(changed_set, old_cov[i].rel_path)) {
                cov[cov_n++] = old_cov[i];
            }
        }
        cbm_ht_free(changed_set);
        for (int i = 0; i < run_err_count; i++) {
            cov[cov_n].rel_path = run_errs[i].path;
            cov[cov_n].kind = run_errs[i].phase;
            cov[cov_n].detail = run_errs[i].reason;
            cov_n++;
        }
        for (int i = 0; i < run_excluded_count; i++) {
            cov[cov_n].rel_path = run_excluded[i];
            cov[cov_n].kind = "not_indexed_dir";
            cov[cov_n].detail = "excluded subtree";
            cov_n++;
        }
        for (int i = 0; i < run_ignored_count; i++) {
            cov[cov_n].rel_path = run_ignored[i].rel_path;
            cov[cov_n].kind = "not_indexed_file";
            cov[cov_n].detail = run_ignored[i].reason;
            cov_n++;
        }
    }

    free(changed_files);
    cbm_registry_free(registry);
    cbm_stem_marks_free(&stem_marks);
    cbm_path_alias_collection_free(path_aliases);
    cbm_cc_index_free(cc_index);
    /* The parallel extract built a package map (merge_pkg_entries); the full
     * pipeline frees its own at cleanup, so an incremental run must too. */
    cbm_pkgmap_free(cbm_pipeline_get_pkgmap());
    cbm_pipeline_set_pkgmap(NULL);
    cbm_pipeline_clear_nsmap();

    /* Re-link inbound cross-file edges that the purge orphaned. Runs after
     * re-resolution AND post-passes so the freshly re-created target nodes
     * exist and nothing downstream clobbers the restored edges; insert_edge
     * dedups, so any edge the resolver already recreated is a no-op. */
    cbm_clock_gettime(CLOCK_MONOTONIC, &t);
    int relinked = incr_restore_inbound_edges(existing, &edge_cap);
    cbm_log_info("incremental.edge_relink", "relinked", itoa_buf(relinked), "captured",
                 itoa_buf(edge_cap.count), "elapsed_ms", itoa_buf((int)elapsed_ms(t)));
    incr_free_edge_capture(&edge_cap);

    /* Importance LAST — deliberately NOT inside run_postpasses. It reads the
     * incoming CALLS/USAGE/TESTS degree of every symbol, and until the re-link
     * above, a re-extracted symbol has lost every caller that lives in an
     * unchanged file: scored there, a helper with 25 callers persists as 0.
     * Every symbol is rescored (scores are global), but nodes outside the
     * changed set already carry the key from the previous run:
     * cbm_pipeline_importance_append_prop overwrites it in place, and leaves
     * the properties untouched when the formatted score is unchanged. */
    cbm_clock_gettime(CLOCK_MONOTONIC, &t);
    cbm_pipeline_pass_importance(&ctx);
    cbm_log_info("pass.timing", "pass", "incr_importance", "elapsed_ms",
                 itoa_buf((int)elapsed_ms(t)));

    /* Step 7: Dump to disk (preserves mode-skipped hash rows so the next
     * reindex can correctly classify those files instead of seeing them
     * as never-existed; also exports a fast-mode artifact when one is
     * already present alongside the repo). */
    /* Record committed counts before dump_and_persist (whose dump frees the
     * gbuf node index, zeroing the count) so the #334 plausibility gate also
     * covers incremental reindexes, not just full ones. */
    cbm_pipeline_set_committed_counts(p, cbm_gbuf_node_count(existing),
                                      cbm_gbuf_edge_count(existing));
    dump_and_persist(p, existing, db_path, project, files, file_count, mode_skipped,
                     mode_skipped_count, cbm_pipeline_repo_path(p), cov, cov_n, versions.data());
    free(cov);
    cbm_store_free_coverage(old_cov, old_cov_count);
    free_mode_skipped(mode_skipped, mode_skipped_count);
    cbm_gbuf_free(existing);

    cbm_log_info("incremental.done", "elapsed_ms", itoa_buf((int)elapsed_ms(t0)));
    return 0;
}
