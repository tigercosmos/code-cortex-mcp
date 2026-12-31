/*
 * pipeline_incremental.c — Incremental re-indexing.
 *
 * Compares file mtime+size (and content) against the stored hashes, loads the
 * stored graph, and extracts the changed files. Their definitions are compared
 * with the stored ones: an unchanged file that spells a name whose definition
 * came, went or changed is read again too (incr_add_affected). Then the nodes
 * of all these files are replaced, the files are resolved against the stored
 * definitions of the rest (file_defs.h), and the graph is written back. The
 * result is the graph a full index gives; when the change reaches most of the
 * project, the caller runs a full index instead.
 *
 * Called from pipeline.c when a DB with stored hashes already exists.
 */
#include "foundation/constants.h"

enum { INCR_RING_BUF = 4, INCR_RING_MASK = 3, INCR_TS_BUF = 24 };
#include "pipeline/pipeline.h"
#include "pipeline/artifact.h"
#include <stdio.h>
#include <time.h>
#include "pipeline/file_defs.h"
#include "pipeline/pass_lsp_cross.h"
#include "pipeline/pipeline_internal.h"
#include "pipeline/worker_pool.h"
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
#include <algorithm>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include <yyjson/yyjson.h>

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

/* ── Edges across the purge (incremental correctness) ────────────────
 *
 * The purge removes the nodes of every changed and deleted file, and with them
 * every edge that touches one. Extraction then runs for the changed files
 * only, so an edge that an UNCHANGED file writes has to be carried over.
 *
 * One rule decides: an edge stands while a file that writes it stands. The
 * writer is the file of the source node, with two exceptions, both recorded in
 * the graph: a DEFINES_METHOD edge is written by the method's file (a type in
 * foo.h, its methods in foo.cc), and "written_by" names the writers of an edge
 * that another file spells (cbm_gbuf_set_edge_writer).
 *
 * Before the purge, each edge is therefore
 *   - dropped, when a pass that runs again derives it from the whole graph,
 *     or when none of its writers stands;
 *   - saved by its endpoints' qualified names, when a writer stands and the
 *     purge takes an endpoint;
 *   - left alone otherwise.
 * Saved edges are linked again as soon as the changed files' definitions are
 * back, before any name is resolved: include closures, interface satisfaction
 * and overrides then read the graph a full index reads. An endpoint that is
 * not back (its definition was removed) drops the edge, as a full index would.
 *
 * C++ QNs spell the namespaces, and one stray brace ends or prolongs a
 * namespace for the rest of the file: every symbol after it comes back under
 * another QN, and again under the old one once the brace is gone. The callers
 * did not change, so an endpoint is also back when the file has one new symbol
 * of its name and label whose QN gained or lost segments only
 * (incr_find_endpoint). */

typedef struct {
    std::string source_qn;
    std::string target_qn;
    std::string type;
    std::string props;
    /* A Route exists because something names it: when the file that owned the
     * node is gone, a standing edge still brings the node back. Empty for any
     * other endpoint. */
    std::string route_qn;
    std::string route_name;
    std::string route_props;
} incr_saved_edge_t;

struct incr_cpp_node_t {
    std::string name;
    std::string label;
    std::string file;
};

typedef struct {
    cbm_gbuf_t *gbuf;
    CBMHashTable *gone; /* rel_path of every changed or deleted file; keys borrowed */
    bool similarity;    /* the similarity and semantic passes run again */
    std::vector<incr_saved_edge_t> saved;
    std::unordered_set<int64_t> lost;          /* nodes without a file that lost an edge */
    std::unordered_set<std::string> cpp_files; /* the changed C++ and CUDA files */
    std::unordered_map<std::string, incr_cpp_node_t> cpp_nodes; /* theirs before, by QN */
} incr_edges_t;

static const char INCR_WRITTEN_BY[] = "written_by";

static bool incr_is_similarity_edge(const char *type) {
    return strcmp(type, "SIMILAR_TO") == 0 || strcmp(type, "SEMANTICALLY_RELATED") == 0;
}

/* Does a Go type name `iface` among the types it embeds? Embedding writes an
 * IMPLEMENTS edge of the type's own file; any other Go IMPLEMENTS edge is
 * derived from the method sets (cbm_pipeline_implements_go). */
static bool incr_go_embeds(const cbm_gbuf_node_t *type, const cbm_gbuf_node_t *iface) {
    const char *props = type->properties_json;
    if (!props || !iface->name || !strstr(props, "\"base_classes\"")) {
        return false;
    }
    yyjson_doc *doc = yyjson_read(props, strlen(props), 0);
    yyjson_val *bases = yyjson_obj_get(yyjson_doc_get_root(doc), "base_classes");
    bool found = false;
    size_t idx;
    size_t max;
    yyjson_val *base;
    yyjson_arr_foreach(bases, idx, max, base) {
        const char *name = yyjson_get_str(base);
        const char *dot = name ? strrchr(name, '.') : NULL;
        found = found || (name && strcmp(dot ? dot + SKIP_ONE : name, iface->name) == 0);
    }
    yyjson_doc_free(doc);
    return found;
}

/* An edge a pass of this run derives again from the whole graph. */
static bool incr_edge_is_derived(const incr_edges_t *st, const cbm_gbuf_edge_t *edge,
                                 const cbm_gbuf_node_t *src, const cbm_gbuf_node_t *tgt) {
    if (incr_is_similarity_edge(edge->type)) {
        return st->similarity;
    }
    if (strcmp(edge->type, "OVERRIDE") == 0) {
        return true;
    }
    if (strcmp(edge->type, "IMPLEMENTS") == 0) {
        const char *ext = src->file_path ? strrchr(src->file_path, '.') : NULL;
        return ext && strcmp(ext, ".go") == 0 && !incr_go_embeds(src, tgt);
    }
    return cbm_pipeline_route_edge_is_derived(edge) &&
           !strstr(edge->properties_json ? edge->properties_json : "", INCR_WRITTEN_BY);
}

/* Structure and history edges have no writing file: they stand while both ends
 * do. (The git history pass does not run on an update.) */
static bool incr_edge_has_no_writer(const cbm_gbuf_edge_t *edge, const cbm_gbuf_node_t *src) {
    return !src->file_path || !src->file_path[0] || strncmp(edge->type, "CONTAINS_", 9) == 0 ||
           strcmp(edge->type, "FILE_CHANGES_WITH") == 0;
}

/* The writers `props` names, less those that are gone. True when one stands;
 * *out then holds the properties naming the standing ones only, or stays empty
 * when nothing changed. */
static bool incr_standing_writers(const incr_edges_t *st, const char *props, const char *own,
                                  std::string *out) {
    yyjson_doc *doc = yyjson_read(props, strlen(props), 0);
    yyjson_val *names = yyjson_obj_get(yyjson_doc_get_root(doc), INCR_WRITTEN_BY);
    std::vector<const char *> standing;
    size_t idx;
    size_t max;
    yyjson_val *name;
    yyjson_arr_foreach(names, idx, max, name) {
        const char *path = yyjson_get_str(name);
        if (path && !cbm_ht_get(st->gone, path)) {
            standing.push_back(path);
        }
    }
    bool stands = !standing.empty();
    if (stands && standing.size() < yyjson_arr_size(names)) {
        yyjson_mut_doc *copy = yyjson_doc_mut_copy(doc, NULL);
        yyjson_mut_val *root = yyjson_mut_doc_get_root(copy);
        yyjson_mut_obj_remove_str(root, INCR_WRITTEN_BY);
        /* The source's own file alone is what no property says. */
        if (standing.size() > SKIP_ONE || strcmp(standing[0], own) != 0) {
            yyjson_mut_val *arr = yyjson_mut_arr(copy);
            for (const char *path : standing) {
                yyjson_mut_arr_add_strcpy(copy, arr, path);
            }
            yyjson_mut_obj_add_val(copy, root, INCR_WRITTEN_BY, arr);
        }
        char *json = yyjson_mut_write(copy, 0, NULL);
        if (json) {
            *out = json;
            free(json);
        }
        yyjson_mut_doc_free(copy);
    }
    yyjson_doc_free(doc);
    return stands;
}

/* cbm_gbuf_delete_edges_if predicate; see the section comment. */
static bool incr_edge_leaves(cbm_gbuf_edge_t *edge, void *userdata) {
    incr_edges_t *st = (incr_edges_t *)userdata;
    const cbm_gbuf_node_t *src = cbm_gbuf_find_by_id(st->gbuf, edge->source_id);
    const cbm_gbuf_node_t *tgt = cbm_gbuf_find_by_id(st->gbuf, edge->target_id);
    if (!src || !tgt || !src->qualified_name || !tgt->qualified_name) {
        return true;
    }
    const char *src_file = src->file_path ? src->file_path : "";
    const char *tgt_file = tgt->file_path ? tgt->file_path : "";
    bool touches = cbm_ht_get(st->gone, src_file) || cbm_ht_get(st->gone, tgt_file);
    const char *props = edge->properties_json ? edge->properties_json : "{}";

    bool drop = false;
    std::string standing_props;
    if (incr_edge_is_derived(st, edge, src, tgt)) {
        drop = true;
    } else if (incr_is_similarity_edge(edge->type)) {
        drop = touches; /* a score of the old text */
    } else if (strstr(props, "\"written_by\":[")) {
        drop = !incr_standing_writers(st, props, src_file, &standing_props);
    } else if (!incr_edge_has_no_writer(edge, src)) {
        const char *writer = strcmp(edge->type, "DEFINES_METHOD") == 0 ? tgt_file : src_file;
        drop = cbm_ht_get(st->gone, writer) != NULL;
    }
    if (drop || touches) {
        if (!src_file[0]) {
            st->lost.insert(src->id);
        }
        if (!tgt_file[0]) {
            st->lost.insert(tgt->id);
        }
    }
    if (drop) {
        return true;
    }
    if (!touches) {
        if (!standing_props.empty()) {
            (void)cbm_gbuf_edge_set_properties_json(edge, standing_props.c_str());
        }
        return false;
    }
    incr_saved_edge_t saved = {src->qualified_name,
                               tgt->qualified_name,
                               edge->type,
                               standing_props.empty() ? props : standing_props,
                               {},
                               {},
                               {}};
    const cbm_gbuf_node_t *route = strcmp(tgt->label, "Route") == 0   ? tgt
                                   : strcmp(src->label, "Route") == 0 ? src
                                                                      : NULL;
    if (route) {
        saved.route_qn = route->qualified_name;
        saved.route_name = route->name ? route->name : "";
        saved.route_props = route->properties_json ? route->properties_json : "{}";
    }
    st->saved.push_back(std::move(saved));
    return true;
}

static void incr_note_cpp_node(const cbm_gbuf_node_t *node, void *userdata) {
    incr_edges_t *st = (incr_edges_t *)userdata;
    if (node->file_path && node->qualified_name && node->name && node->label &&
        st->cpp_files.count(node->file_path)) {
        st->cpp_nodes[node->qualified_name] = {node->name, node->label, node->file_path};
    }
}

/* The dotted segments of `shorter` are those of `longer`, less some. */
static bool incr_segments_within(const std::string &shorter, const std::string &longer) {
    size_t at = 0;
    for (size_t from = 0; at <= shorter.size() && from <= longer.size();) {
        size_t want = std::min(shorter.find('.', at), shorter.size());
        size_t have = std::min(longer.find('.', from), longer.size());
        if (shorter.compare(at, want - at, longer, from, have - from) == 0) {
            at = want + SKIP_ONE;
        }
        from = have + SKIP_ONE;
    }
    return at > shorter.size();
}

/* The node an edge end is now; see the section comment. */
static const cbm_gbuf_node_t *incr_find_endpoint(const incr_edges_t *st, const std::string &qn) {
    const cbm_gbuf_node_t *node = cbm_gbuf_find_by_qn(st->gbuf, qn.c_str());
    const auto old = node ? st->cpp_nodes.end() : st->cpp_nodes.find(qn);
    if (old == st->cpp_nodes.end()) {
        return node;
    }
    const cbm_gbuf_node_t **same_name = NULL;
    int count = 0;
    if (cbm_gbuf_find_by_name(st->gbuf, old->second.name.c_str(), &same_name, &count) != 0) {
        return NULL;
    }
    for (int i = 0; i < count; i++) {
        const cbm_gbuf_node_t *n = same_name[i];
        if (!n->qualified_name || !n->label || !n->file_path || old->second.label != n->label ||
            old->second.file != n->file_path || st->cpp_nodes.count(n->qualified_name)) {
            continue;
        }
        const std::string now = n->qualified_name;
        if (now.size() < qn.size() ? incr_segments_within(now, qn)
                                   : incr_segments_within(qn, now)) {
            if (node) {
                return NULL; /* two of them: either may be the one */
            }
            node = n;
        }
    }
    return node;
}

/* Link the saved edges whose endpoints exist; the others stay saved. With
 * `last`, a Route that did not come back is created first, and what still has
 * no endpoint is given up. Returns the number of edges linked. */
static int incr_relink_edges(incr_edges_t *st, bool last) {
    int linked = 0;
    size_t kept = 0;
    for (size_t i = 0; i < st->saved.size(); i++) {
        incr_saved_edge_t &s = st->saved[i];
        if (last && !s.route_qn.empty() && !cbm_gbuf_find_by_qn(st->gbuf, s.route_qn.c_str())) {
            const std::string &other = s.route_qn == s.target_qn ? s.source_qn : s.target_qn;
            if (cbm_gbuf_find_by_qn(st->gbuf, other.c_str())) {
                cbm_gbuf_upsert_node(st->gbuf, "Route", s.route_name.c_str(), s.route_qn.c_str(),
                                     "", 0, 0, s.route_props.c_str());
            }
        }
        const cbm_gbuf_node_t *src = incr_find_endpoint(st, s.source_qn);
        const cbm_gbuf_node_t *tgt = src ? incr_find_endpoint(st, s.target_qn) : NULL;
        if (src && tgt) {
            cbm_gbuf_insert_edge(st->gbuf, src->id, tgt->id, s.type.c_str(), s.props.c_str());
            linked++;
        } else {
            if (kept != i) {
                st->saved[kept] = std::move(s);
            }
            kept++;
        }
    }
    st->saved.resize(kept);
    return linked;
}

/* cbm_pipeline_ctx_t.before_imports: the IMPORTS edges only, while the
 * definitions pass runs. They stay saved: incr_relink_edges links the rest once
 * that pass is done, and finds these in place. */
static void incr_restore_imports(void *data) {
    const incr_edges_t *st = (const incr_edges_t *)data;
    for (const incr_saved_edge_t &s : st->saved) {
        const cbm_gbuf_node_t *src =
            s.type == "IMPORTS" ? cbm_gbuf_find_by_qn(st->gbuf, s.source_qn.c_str()) : NULL;
        const cbm_gbuf_node_t *tgt =
            src ? cbm_gbuf_find_by_qn(st->gbuf, s.target_qn.c_str()) : NULL;
        if (tgt) {
            cbm_gbuf_insert_edge(st->gbuf, src->id, tgt->id, s.type.c_str(), s.props.c_str());
        }
    }
}

/* ── Nodes that stand on edges alone ─────────────────────────────── */

static void incr_keep_linked(const cbm_gbuf_edge_t *edge, void *userdata) {
    std::unordered_set<int64_t> *candidates = (std::unordered_set<int64_t> *)userdata;
    candidates->erase(edge->source_id);
    candidates->erase(edge->target_id);
}

static bool incr_is_candidate(const cbm_gbuf_node_t *node, void *userdata) {
    return ((const std::unordered_set<int64_t> *)userdata)->count(node->id) > 0;
}

/* cbm_gbuf_foreach_node visitor: every folder on the path to a File. */
static void incr_collect_folders(const cbm_gbuf_node_t *node, void *userdata) {
    if (strcmp(node->label, "File") != 0 || !node->file_path) {
        return;
    }
    std::unordered_set<std::string> *folders = (std::unordered_set<std::string> *)userdata;
    std::string path = node->file_path;
    for (size_t slash = path.rfind('/'); slash != std::string::npos; slash = path.rfind('/')) {
        path.resize(slash);
        if (!folders->insert(path).second) {
            break; /* the ones above are in as well */
        }
    }
}

static bool incr_is_empty_folder(const cbm_gbuf_node_t *node, void *userdata) {
    return strcmp(node->label, "Folder") == 0 && node->file_path &&
           ((const std::unordered_set<std::string> *)userdata)->count(node->file_path) == 0;
}

/* Drop the Route, Decorator, EnvVar and Channel nodes this run took the last
 * edge from, and the folders the deleted files leave empty. */
static void incr_drop_orphans(incr_edges_t *st, bool files_deleted) {
    static const char *const synthetic[] = {"Route", "Decorator", "EnvVar", "Channel"};
    for (auto it = st->lost.begin(); it != st->lost.end();) {
        const cbm_gbuf_node_t *n = cbm_gbuf_find_by_id(st->gbuf, *it);
        bool keep = n && std::any_of(std::begin(synthetic), std::end(synthetic),
                                     [n](const char *label) { return !strcmp(n->label, label); });
        it = keep ? std::next(it) : st->lost.erase(it);
    }
    int dropped = 0;
    if (!st->lost.empty()) {
        cbm_gbuf_foreach_edge(st->gbuf, incr_keep_linked, &st->lost);
        dropped = cbm_gbuf_delete_nodes_if(st->gbuf, incr_is_candidate, &st->lost);
    }
    if (files_deleted) {
        std::unordered_set<std::string> folders;
        cbm_gbuf_foreach_node(st->gbuf, incr_collect_folders, &folders);
        dropped += cbm_gbuf_delete_nodes_if(st->gbuf, incr_is_empty_folder, &folders);
    }
    if (dropped > 0) {
        cbm_log_info("incremental.orphans", "deleted", itoa_buf(dropped));
    }
}

/* ── Files that must be read again with a changed one ─────────────── */

typedef struct {
    const cbm_gbuf_t *gbuf;
    CBMHashTable *gone;    /* rel_path -> non-NULL: changed or deleted */
    CBMHashTable *deleted; /* rel_path -> non-NULL */
    std::unordered_set<std::string> partners;
} incr_partners_t;

/* A node two files define (build-tag twins, a method declared in a header and
 * defined in its source file) is stored once, under one of them. When that
 * file changes, the node goes with it, and only the other file can bring back
 * its own version. A Module node is different: every file of the stem writes
 * it, so it is lost only with a deleted file.
 *
 * The two ends of a k8s selector link are partners as well: the pass matches
 * the manifests it reads with each other only. */
static void incr_find_partner(const cbm_gbuf_edge_t *edge, void *userdata) {
    incr_partners_t *st = (incr_partners_t *)userdata;
    bool selector = strcmp(edge->type, "INFRA_MAPS") == 0;
    if (!selector && strcmp(edge->type, "DEFINES") != 0) {
        return;
    }
    const cbm_gbuf_node_t *src = cbm_gbuf_find_by_id(st->gbuf, edge->source_id);
    const cbm_gbuf_node_t *tgt = cbm_gbuf_find_by_id(st->gbuf, edge->target_id);
    if (!src || !tgt || !src->file_path || !tgt->file_path) {
        return;
    }
    bool src_gone = cbm_ht_get(st->gone, src->file_path) != NULL;
    bool tgt_gone = cbm_ht_get(st->gone, tgt->file_path) != NULL;
    if (selector) {
        if (src_gone != tgt_gone && strcmp(src->label, "Resource") == 0 &&
            strcmp(tgt->label, "Resource") == 0) {
            st->partners.insert(src_gone ? tgt->file_path : src->file_path);
        }
        return;
    }
    if (src_gone || !tgt_gone) {
        return;
    }
    if (strcmp(tgt->label, "Module") != 0 || cbm_ht_get(st->deleted, tgt->file_path)) {
        st->partners.insert(src->file_path);
    }
}

/* Mark the partners of the changed and deleted files as changed too. Returns the number of files
 * added. */
static int incr_add_partners(const cbm_gbuf_t *gbuf, const cbm_file_info_t *files, int file_count,
                             bool *is_changed, char *const *deleted, int deleted_count) {
    int added = 0;
    incr_partners_t st = {gbuf, cbm_ht_create(CBM_SZ_256), cbm_ht_create(CBM_SZ_64), {}};
    for (int i = 0; st.gone && st.deleted && i < deleted_count; i++) {
        if (deleted[i]) {
            cbm_ht_set(st.gone, deleted[i], deleted[i]);
            cbm_ht_set(st.deleted, deleted[i], deleted[i]);
        }
    }
    for (int i = 0; st.gone && i < file_count; i++) {
        if (is_changed[i]) {
            cbm_ht_set(st.gone, files[i].rel_path, files[i].rel_path);
        }
    }
    /* A partner's own definitions can have a third file. */
    bool more = st.gone && st.deleted;
    while (more) {
        more = false;
        st.partners.clear();
        cbm_gbuf_foreach_edge(gbuf, incr_find_partner, &st);
        for (int i = 0; !st.partners.empty() && i < file_count; i++) {
            if (!is_changed[i] && st.partners.count(files[i].rel_path)) {
                is_changed[i] = true;
                cbm_ht_set(st.gone, files[i].rel_path, files[i].rel_path);
                added++;
                more = true;
            }
        }
    }
    cbm_ht_free(st.gone);
    cbm_ht_free(st.deleted);
    return added;
}

/* ── The files an update reads ────────────────────────────────────── */

/* The results of the files read so far, in discovery order. They are extracted
 * before the graph is touched: only their definitions tell which unchanged
 * files must be resolved again, and whether a full index is the cheaper way. */
struct incr_reads_t {
    std::vector<int> at; /* index of each in the discovered files */
    std::vector<cbm_file_info_t> files;
    std::vector<CBMFileResult *> cache; /* owned; NULL: gave nothing */
    std::vector<std::string> digests;
    /* Parallel route: the nodes they define, until the old ones are gone. */
    cbm_gbuf_t *nodes = NULL;
    std::atomic<int64_t> ids{0};

    ~incr_reads_t() {
        for (CBMFileResult *result : cache) {
            cbm_free_result(result);
        }
        cbm_gbuf_free(nodes);
    }
    int count() const {
        return (int)files.size();
    }
};

/* Extract the discovered files marked in `is_changed` that are not read yet. */
static void incr_read_files(cbm_pipeline_ctx_t *ctx, const cbm_file_info_t *files, int file_count,
                            const bool *is_changed, int workers, incr_reads_t *reads) {
    std::vector<int> at;
    std::vector<cbm_file_info_t> batch;
    size_t known = 0;
    for (int i = 0; i < file_count; i++) {
        if (known < reads->at.size() && reads->at[known] == i) {
            known++;
        } else if (is_changed[i]) {
            at.push_back(i);
            batch.push_back(files[i]);
        }
    }
    if (batch.empty()) {
        return;
    }
    struct timespec t;
    cbm_clock_gettime(CLOCK_MONOTONIC, &t);
    std::vector<CBMFileResult *> cache(batch.size());
    std::vector<char> digests(batch.size() * INCR_SOURCE_DIGEST_STRIDE);
    ctx->source_sha256 = digests.data();
    if (workers > SKIP_ONE) {
        cbm_gbuf_t *graph = ctx->gbuf;
        if (!reads->nodes) {
            atomic_store(&reads->ids, cbm_gbuf_next_id(graph));
            reads->nodes = cbm_gbuf_new_worker(ctx->project_name, ctx->repo_path, &reads->ids);
        }
        ctx->gbuf = reads->nodes;
        /* Each extract builds a package map of the whole repository. */
        cbm_pkgmap_free(cbm_pipeline_get_pkgmap());
        cbm_pipeline_set_pkgmap(NULL);
        cbm_parallel_extract(ctx, batch.data(), (int)batch.size(), cache.data(), &reads->ids,
                             workers);
        ctx->gbuf = graph;
    } else {
        cbm_pipeline_extract_files(ctx, batch.data(), (int)batch.size(), cache.data());
    }
    ctx->source_sha256 = NULL;

    incr_reads_t all;
    size_t old = 0;
    size_t fresh = 0;
    while (old < reads->at.size() || fresh < at.size()) {
        bool take_old =
            fresh == at.size() || (old < reads->at.size() && reads->at[old] < at[fresh]);
        size_t k = take_old ? old++ : fresh++;
        all.at.push_back(take_old ? reads->at[k] : at[k]);
        all.files.push_back(take_old ? reads->files[k] : batch[k]);
        all.cache.push_back(take_old ? reads->cache[k] : cache[k]);
        all.digests.push_back(take_old ? reads->digests[k]
                                       : std::string(&digests[k * INCR_SOURCE_DIGEST_STRIDE]));
    }
    std::swap(reads->at, all.at);
    std::swap(reads->files, all.files);
    std::swap(reads->cache, all.cache);
    std::swap(reads->digests, all.digests);
    all.cache.clear(); /* the results have moved */
    cbm_log_info("pass.timing", "pass", "incr_extract", "files", itoa_buf((int)batch.size()),
                 "elapsed_ms", itoa_buf((int)elapsed_ms(t)));
}

/* ── Unchanged files that resolve differently now ─────────────────── */

typedef std::unordered_map<std::string, const cbm::FileDefs *> incr_records_t;

static std::string incr_owner_of(const char *qn) {
    std::string owner = qn ? qn : "";
    size_t cut = owner.rfind('.');
    return cut == std::string::npos ? "" : cbm::spelled_name(owner.substr(0, cut).c_str());
}

static bool incr_same_symbol(const cbm_gbuf_node_t *node, const CBMDefinition *def) {
    return strcmp(node->label, def->label) == 0 && node->name &&
           strcmp(node->name, def->name) == 0 && cbm_node_is_test(node) == def->is_test &&
           cbm_node_props_generated(node->properties_json) == cbm_def_generated(def) &&
           (strstr(node->properties_json ? node->properties_json : "",
                   "\"" CBM_PROP_UNCERTAIN "\":") != NULL) == (def->uncertain != NULL);
}

/* The base classes a node's properties list, by name. */
static std::unordered_set<std::string> incr_node_bases(const cbm_gbuf_node_t *node) {
    std::unordered_set<std::string> out;
    const char *props = node ? node->properties_json : NULL;
    if (props && strstr(props, "\"base_classes\"")) {
        yyjson_doc *doc = yyjson_read(props, strlen(props), 0);
        yyjson_val *bases = yyjson_obj_get(yyjson_doc_get_root(doc), "base_classes");
        size_t idx;
        size_t max;
        yyjson_val *base;
        yyjson_arr_foreach(bases, idx, max, base) {
            out.insert(cbm::spelled_name(yyjson_get_str(base)));
        }
        yyjson_doc_free(doc);
    }
    return out;
}

typedef struct {
    const CBMHashTable *gone;        /* rel_path of every file read again or deleted */
    std::vector<std::string> before; /* overloads the graph has in them */
} incr_overloads_t;

static void incr_collect_overloads(const cbm_gbuf_node_t *node, void *userdata) {
    incr_overloads_t *st = (incr_overloads_t *)userdata;
    if (strstr(node->qualified_name, "@overload_") && node->file_path &&
        cbm_ht_get(st->gone, node->file_path)) {
        st->before.push_back(node->qualified_name);
    }
}

typedef struct {
    const cbm_gbuf_t *gbuf;
    const CBMHashTable *gone;
    const std::unordered_map<std::string, bool> *after; /* QNs the files define now */
    const cbm::OverloadNames *overloads;
    cbm::DefinitionChanges *changes;
} incr_removed_t;

/* As cbm::local_functions, of a node. */
static bool incr_is_local_function(const cbm_gbuf_t *gbuf, const cbm_gbuf_node_t *node) {
    const char *slash = strrchr(node->file_path, '/');
    if (strcmp(node->label, "Function") != 0 ||
        cbm_language_for_filename(slash ? slash + 1 : node->file_path) != CBM_LANG_PYTHON) {
        return false;
    }
    std::string owner = node->qualified_name;
    owner.resize(std::min(owner.rfind('.'), owner.size()));
    const cbm_gbuf_node_t *def = cbm_gbuf_find_by_qn(gbuf, owner.c_str());
    return def && def->file_path && strcmp(def->file_path, node->file_path) == 0 &&
           (strcmp(def->label, "Function") == 0 || strcmp(def->label, "Method") == 0);
}

/* cbm_gbuf_foreach_node visitor: a symbol of a file read again that the file
 * no longer defines. */
static void incr_note_removed(const cbm_gbuf_node_t *node, void *userdata) {
    const incr_removed_t *st = (const incr_removed_t *)userdata;
    if (!node->file_path || !cbm_label_is_registry_symbol(node->label) ||
        !cbm_ht_get(st->gone, node->file_path) ||
        st->after->count(st->overloads->to_new(node->qualified_name)) ||
        incr_is_local_function(st->gbuf, node)) {
        return;
    }
    st->changes->add(node->file_path, node->name, incr_owner_of(node->qualified_name));
    for (const std::string &base : incr_node_bases(node)) {
        st->changes->bases[cbm::spelled_name(node->name)].insert(base);
    }
}

/* What the name index of the resolver sees change: the symbols the graph holds
 * for the files read again, against those the files define now. Every language
 * has these; the stored records say more, for the languages that have them. */
static void incr_compare_symbols(const cbm_gbuf_t *gbuf, const incr_reads_t *reads,
                                 const CBMHashTable *gone, cbm::OverloadNames *overloads,
                                 cbm::DefinitionChanges *changes) {
    incr_overloads_t had = {gone, {}};
    cbm_gbuf_foreach_node(gbuf, incr_collect_overloads, &had);
    std::vector<std::string> has;
    for (const CBMFileResult *result : reads->cache) {
        for (int i = 0; result && !had.before.empty() && i < result->defs.count; i++) {
            const char *qn = result->defs.items[i].qualified_name;
            if (qn && strstr(qn, "@overload_")) {
                has.push_back(qn);
            }
        }
    }
    overloads->pair(std::move(had.before), std::move(has));

    auto stored = [&](const char *qn) {
        return cbm_gbuf_find_by_qn(gbuf, overloads->empty() ? qn : overloads->to_old(qn).c_str());
    };
    std::unordered_map<std::string, bool> after; /* QN -> as the graph has it */
    for (const CBMFileResult *result : reads->cache) {
        for (int i = 0; result && i < result->defs.count; i++) {
            const CBMDefinition *def = &result->defs.items[i];
            if (def->name && def->qualified_name && cbm_label_is_registry_symbol(def->label)) {
                const cbm_gbuf_node_t *node = stored(def->qualified_name);
                bool &same = after[def->qualified_name];
                same = same || (node && incr_same_symbol(node, def));
            }
        }
    }
    for (size_t f = 0; f < reads->cache.size(); f++) {
        const CBMFileResult *result = reads->cache[f];
        bool has_record = cbm_pxc_has_cross_lsp(reads->files[f].language);
        const std::unordered_set<std::string> locals =
            cbm::local_functions(reads->files[f].language, result);
        for (int i = 0; result && i < result->defs.count; i++) {
            const CBMDefinition *def = &result->defs.items[i];
            auto it = def->qualified_name ? after.find(def->qualified_name) : after.end();
            if (it == after.end() || !def->name) {
                continue;
            }
            if (!it->second && !locals.count(it->first)) {
                changes->add(reads->files[f].rel_path, def->name,
                             cbm::spelled_name(def->parent_class));
            }
            if (!has_record && cbm_label_is_type_like(def->label)) {
                std::unordered_set<std::string> now;
                for (const char *const *b = def->base_classes; b && *b; b++) {
                    now.insert(cbm::spelled_name(*b));
                }
                std::unordered_set<std::string> before =
                    incr_node_bases(stored(def->qualified_name));
                for (const auto *side : {&now, &before}) {
                    for (const std::string &base : *side) {
                        if (now.count(base) != before.count(base)) {
                            changes->bases[cbm::spelled_name(def->name)].insert(base);
                        }
                    }
                }
            }
        }
    }
    incr_removed_t removed = {gbuf, gone, &after, overloads, changes};
    cbm_gbuf_foreach_node(gbuf, incr_note_removed, &removed);
}

/* Every type reached from those named in `from` over inheritance edges, towards
 * the derived types or towards the bases. */
static std::unordered_set<const cbm_gbuf_node_t *> incr_type_family(
    const cbm_gbuf_t *gbuf, const std::unordered_set<std::string> &from, bool derived) {
    std::unordered_set<const cbm_gbuf_node_t *> seen;
    std::vector<const cbm_gbuf_node_t *> stack;
    for (const std::string &name : from) {
        const cbm_gbuf_node_t **nodes = NULL;
        int count = 0;
        if (cbm_gbuf_find_by_name(gbuf, name.c_str(), &nodes, &count) == 0) {
            for (int i = 0; i < count; i++) {
                if (cbm_label_is_type_like(nodes[i]->label) && seen.insert(nodes[i]).second) {
                    stack.push_back(nodes[i]);
                }
            }
        }
    }
    while (!stack.empty()) {
        const cbm_gbuf_node_t *node = stack.back();
        stack.pop_back();
        for (const char *type : {"INHERITS", "IMPLEMENTS"}) {
            const cbm_gbuf_edge_t **edges = NULL;
            int count = 0;
            int rc = derived
                         ? cbm_gbuf_find_edges_by_target_type(gbuf, node->id, type, &edges, &count)
                         : cbm_gbuf_find_edges_by_source_type(gbuf, node->id, type, &edges, &count);
            for (int i = 0; rc == 0 && i < count; i++) {
                const cbm_gbuf_node_t *next =
                    cbm_gbuf_find_by_id(gbuf, derived ? edges[i]->source_id : edges[i]->target_id);
                if (next && seen.insert(next).second) {
                    stack.push_back(next);
                }
            }
        }
    }
    return seen;
}

typedef struct {
    std::unordered_set<std::string> types; /* QNs */
    std::unordered_set<std::string> *names;
} incr_members_t;

static void incr_collect_member(const cbm_gbuf_node_t *node, void *userdata) {
    const incr_members_t *st = (const incr_members_t *)userdata;
    const char *cut = strrchr(node->qualified_name, '.');
    if (cut && cbm_label_is_registry_symbol(node->label) &&
        st->types.count(std::string(node->qualified_name, (size_t)(cut - node->qualified_name)))) {
        st->names->insert(cbm::spelled_name(node->name));
    }
}

/* Mark every C or C++ file that includes one of `files`, directly or not. */
static void incr_mark_includers(const cbm_gbuf_t *gbuf, std::vector<std::string> files,
                                const std::unordered_map<std::string, int> &index,
                                const cbm_file_info_t *discovered, std::vector<char> *marks) {
    const cbm_gbuf_edge_t **edges = NULL;
    int count = 0;
    std::unordered_map<std::string_view, std::vector<const char *>> includers;
    if (files.empty() || cbm_gbuf_find_edges_by_type(gbuf, "IMPORTS", &edges, &count) != 0) {
        return;
    }
    for (int i = 0; i < count; i++) {
        const cbm_gbuf_node_t *src = cbm_gbuf_find_by_id(gbuf, edges[i]->source_id);
        const cbm_gbuf_node_t *tgt = cbm_gbuf_find_by_id(gbuf, edges[i]->target_id);
        if (src && tgt && src->file_path && tgt->file_path) {
            includers[tgt->file_path].push_back(src->file_path);
        }
    }
    std::unordered_set<std::string> seen(files.begin(), files.end());
    while (!files.empty()) {
        std::string path = std::move(files.back());
        files.pop_back();
        auto it = includers.find(path);
        if (it == includers.end()) {
            continue;
        }
        for (const char *source : it->second) {
            auto at = index.find(source);
            if (at != index.end() &&
                cbm_pxc_same_family(discovered[at->second].language, CBM_LANG_CPP) &&
                seen.insert(source).second) {
                (*marks)[(size_t)at->second] = 1;
                files.push_back(source);
            }
        }
    }
}

static void incr_collect_files(const cbm_gbuf_node_t *node, void *userdata) {
    if (strcmp(node->label, "File") == 0 && node->file_path) {
        ((std::unordered_set<std::string> *)userdata)->insert(node->file_path);
    }
}

/* Compare the definitions of the files read (and of the deleted ones) with
 * those the index holds. */
static cbm::DefinitionChanges incr_definition_changes(const cbm_gbuf_t *gbuf,
                                                      const cbm_file_info_t *files, int file_count,
                                                      const incr_reads_t *reads,
                                                      char *const *deleted, int deleted_count,
                                                      const incr_records_t &records,
                                                      cbm::OverloadNames *overloads) {
    cbm::DefinitionChanges changes;
    std::unordered_set<std::string> known;
    cbm_gbuf_foreach_node(gbuf, incr_collect_files, &known);
    CBMHashTable *gone = cbm_ht_create(CBM_SZ_256);
    bool moved = deleted_count > 0;           /* the set of files is another one */
    std::unordered_set<std::string> packages; /* Python ones that come or go, "a/b/" */

    auto compare = [&](const cbm_file_info_t &file, const CBMFileResult *now, bool stands) {
        cbm_ht_set(gone, file.rel_path, file.rel_path);
        bool existed = known.count(file.rel_path) > 0;
        moved = moved || !existed;
        bool comes_or_goes = !existed || !stands;
        if (comes_or_goes && cbm_str_ends_with(file.rel_path, "/__init__.py")) {
            std::string path = file.rel_path;
            packages.insert(path.substr(0, path.rfind('/') + 1));
        }
        auto it = records.find(file.rel_path);
        if (!cbm_pxc_has_cross_lsp(file.language) && it == records.end() &&
            !(now && now->namespace_name)) {
            cbm::compare_definitions(file, NULL, NULL, comes_or_goes, changes);
            return;
        }
        bool ok = true;
        CBMFileResult *before =
            it == records.end() ? NULL : cbm::unpack_file_defs(*it->second, &ok);
        cbm::compare_definitions(file, before, now, comes_or_goes, changes);
        cbm_free_result(before);
    };
    for (int i = 0; i < reads->count(); i++) {
        compare(reads->files[(size_t)i], reads->cache[(size_t)i], true);
    }
    for (int i = 0; i < deleted_count; i++) {
        if (deleted[i]) {
            const char *slash = strrchr(deleted[i], '/');
            cbm_file_info_t file = {};
            file.rel_path = deleted[i];
            file.language = cbm_language_for_filename(slash ? slash + 1 : deleted[i]);
            compare(file, NULL, false);
        }
    }
    incr_compare_symbols(gbuf, reads, gone, overloads, &changes);
    cbm_ht_free(gone);

    if (moved) { /* folders that come or go: a package is imported by its folder */
        std::unordered_set<std::string> folders[2];
        cbm_gbuf_foreach_node(gbuf, incr_collect_folders, &folders[0]);
        for (int i = 0; i < file_count; i++) {
            std::string path = files[i].rel_path;
            for (size_t cut; (cut = path.rfind('/')) != std::string::npos;) {
                path.resize(cut);
                if (!folders[1].insert(path).second) {
                    break;
                }
            }
        }
        for (int side = 0; side < 2; side++) {
            for (const std::string &folder : folders[side]) {
                if (!folders[1 - side].count(folder)) {
                    changes.names.insert(
                        cbm::spelled_name(folder.substr(folder.rfind('/') + 1).c_str()));
                }
            }
        }
        /* A package in one of them is imported by its bare name when the outer
         * directory is none (a source root). */
        for (const std::string &folder : folders[1]) {
            size_t slash = folder.rfind('/');
            if (slash != std::string::npos && packages.count(folder.substr(0, slash + 1))) {
                changes.names.insert(cbm::spelled_name(folder.substr(slash + 1).c_str()));
            }
        }
        changes.names.erase("");
    }
    return changes;
}

/* Mark the unchanged files that can resolve differently now as changed too.
 * Their own definitions stay as they are, so they affect no further file.
 * Returns the number of files marked. */
static int incr_add_affected(const cbm_gbuf_t *gbuf, const cbm_file_info_t *files, int file_count,
                             const incr_reads_t *reads, char *const *deleted, int deleted_count,
                             const incr_records_t &records, bool *is_changed,
                             cbm::OverloadNames *overloads) {
    struct timespec t;
    cbm_clock_gettime(CLOCK_MONOTONIC, &t);
    cbm::DefinitionChanges changes = incr_definition_changes(
        gbuf, files, file_count, reads, deleted, deleted_count, records, overloads);
    int added = 0;
    if (!changes.empty()) {
        for (const cbm_gbuf_node_t *type : incr_type_family(gbuf, changes.implicit, true)) {
            changes.names.insert(cbm::spelled_name(type->name));
        }
        changes.names.insert(changes.implicit.begin(), changes.implicit.end());

        std::vector<unsigned char> found;
        std::unordered_set<std::string> types;
        std::vector<char> marks((size_t)file_count, 0);
        cbm::find_mentions(files, file_count, is_changed, changes, &found, &types);
        std::unordered_map<std::string, int> index;
        std::vector<std::string> headers(changes.headers.begin(), changes.headers.end());
        for (int i = 0; i < file_count; i++) {
            index.emplace(files[i].rel_path, i);
            unsigned char bits = found[(size_t)i];
            marks[(size_t)i] =
                (bits & cbm::MENTIONS_NAME) != 0 ||
                ((bits & cbm::MENTIONS_IMPORT) != 0 && (bits & cbm::MENTIONS_MODULE) != 0);
            if ((bits & cbm::MENTIONS_HEADER) != 0 &&
                cbm_pxc_same_family(files[i].language, CBM_LANG_CPP)) {
                headers.push_back(files[i].rel_path);
            }
        }
        incr_mark_includers(gbuf, std::move(headers), index, files, &marks);

        /* A type in use has other bases: what it inherits is used by name, on
         * objects whose type the user need not spell. */
        std::unordered_set<std::string> bases;
        for (const std::string &type : types) {
            bases.insert(changes.bases[type].begin(), changes.bases[type].end());
        }
        if (!bases.empty()) {
            cbm::DefinitionChanges inherited;
            incr_members_t members = {{}, &inherited.names};
            for (const cbm_gbuf_node_t *type : incr_type_family(gbuf, bases, false)) {
                members.types.insert(type->qualified_name);
            }
            cbm_gbuf_foreach_node(gbuf, incr_collect_member, &members);
            inherited.names.erase("");
            std::unique_ptr<bool[]> skip(new bool[(size_t)file_count + 1]());
            for (int i = 0; i < file_count; i++) {
                skip[(size_t)i] = is_changed[i] || marks[(size_t)i];
            }
            cbm::find_mentions(files, file_count, skip.get(), inherited, &found, &types);
            for (int i = 0; i < file_count; i++) {
                marks[(size_t)i] |= found[(size_t)i] != 0;
            }
        }
        for (int i = 0; i < file_count; i++) {
            if (marks[(size_t)i] && !is_changed[i]) {
                is_changed[i] = true;
                added++;
            }
        }
    }
    cbm_log_info("incremental.affected", "files", itoa_buf(added), "names",
                 itoa_buf((int)changes.names.size()), "elapsed_ms", itoa_buf((int)elapsed_ms(t)));
    return added;
}

/* ── File nodes of the changed files ─────────────────────────────── */

typedef struct {
    std::string qn;
    std::string props;
} incr_file_history_t;

/* The git history a File node carries (cbm_pipeline_githistory_apply), in the
 * same form; the history pass does not run on an update. */
static std::vector<incr_file_history_t> incr_file_history(const cbm_gbuf_t *gbuf,
                                                          const char *project,
                                                          const cbm_file_info_t *files, int count) {
    std::vector<incr_file_history_t> out;
    for (int i = 0; i < count; i++) {
        char *qn = cbm_pipeline_fqn_compute(project, files[i].rel_path, "__file__");
        const cbm_gbuf_node_t *node = qn ? cbm_gbuf_find_by_qn(gbuf, qn) : NULL;
        const char *props = node ? node->properties_json : NULL;
        if (props && strstr(props, "\"change_count\"")) {
            yyjson_doc *doc = yyjson_read(props, strlen(props), 0);
            yyjson_val *root = yyjson_doc_get_root(doc);
            yyjson_val *modified = yyjson_obj_get(root, "last_modified");
            yyjson_val *changes = yyjson_obj_get(root, "change_count");
            if (yyjson_is_int(modified) && yyjson_is_int(changes)) {
                char ext[CBM_SZ_64];
                const char *stored = yyjson_get_str(yyjson_obj_get(root, "extension"));
                cbm_json_escape(ext, (int)sizeof(ext), stored ? stored : "");
                char buf[CBM_SZ_256];
                int n = snprintf(buf, sizeof(buf),
                                 "{\"extension\":\"%s\",\"last_modified\":%lld,"
                                 "\"change_count\":%lld}",
                                 ext, (long long)yyjson_get_sint(modified),
                                 (long long)yyjson_get_sint(changes));
                out.push_back({qn, cbm_json_props_checked(buf, n, sizeof(buf))});
            }
            yyjson_doc_free(doc);
        }
        free(qn);
    }
    return out;
}

/* Create the changed files' File nodes and folders again, history included. */
static void incr_create_files(cbm_gbuf_t *gbuf, const char *project, const cbm_stem_marks_t *marks,
                              const cbm_file_info_t *files, int count,
                              const std::vector<incr_file_history_t> &history) {
    const cbm_gbuf_node_t **branches = NULL;
    int branch_count = 0;
    cbm_gbuf_find_by_label(gbuf, "Branch", &branches, &branch_count);
    std::string root = branch_count > 0 ? branches[0]->qualified_name : project;
    cbm_pipeline_structure_files(gbuf, project, root.c_str(), marks, files, count);
    for (const incr_file_history_t &h : history) {
        const cbm_gbuf_node_t *node = cbm_gbuf_find_by_qn(gbuf, h.qn.c_str());
        if (node) {
            (void)cbm_gbuf_node_set_properties_json((cbm_gbuf_node_t *)node, h.props.c_str());
        }
    }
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

/* Seed the registry with the existing project's definition symbols so the
 * resolver can match cross-file symbols during incremental. Mirrors the full-index registry
 * contents exactly so an incremental re-resolve picks the same nodes a full reindex would. */
typedef struct {
    cbm_registry_t *registry;
    const char *project; /* bounds Python function-local detection per file */
    /* QN -> label, where a file defines one QN as two kinds of symbol (a C++
     * class whose parse went wrong can leave a function of its name): the graph
     * keeps the last definition, the registry the first. Borrowed strings. */
    std::unordered_map<std::string_view, const char *> first_labels;
} registry_seed_t;

/* `file_lang`: the language discovery gave the node's file (user extension
 * mappings included), as the full index extracted it with; CBM_LANG_COUNT when
 * the file is not in the current discovery. */
static void registry_add_node(const registry_seed_t *seed, const cbm_gbuf_node_t *node,
                              CBMLanguage file_lang) {
    cbm_registry_t *r = seed->registry;
    if (!incr_label_is_registry_symbol(node->label)) {
        return;
    }
    const char *label = node->label;
    if (!seed->first_labels.empty()) {
        auto it = seed->first_labels.find(node->qualified_name);
        label = it == seed->first_labels.end() ? label : it->second;
    }
    /* A generated member stays out of the short-name index here as in the
     * full index (pass_definitions.cpp); its stored node carries the mark
     * (the incremental gbuf is loaded with full properties). */
    if (cbm_node_props_generated(node->properties_json)) {
        cbm_registry_add_qn_only(r, node->qualified_name, label);
        return;
    }
    /* The registry records each entry's language: a C# reference-assembly
     * stub (a `.ref.` QN) and a Python def's function-local detection (#1548)
     * depend on it, and a test caller's ranking skips other languages. A
     * `.ref.` QN takes its language from the file name. */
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
    cbm_registry_add_lang_in_module(r, node->name, node->qualified_name, label, lang, prefix_len,
                                    is_test);
}

/* ── The unchanged files' definitions ────────────────────────────── */

/* The project a changed file is resolved against: the changed files' own
 * results among the stored definitions of the others, in discovery order. */
struct incr_context_t {
    std::vector<cbm::FileDefs> records; /* of every file that stands */
    std::vector<cbm_file_info_t> files;
    std::vector<CBMFileResult *> cache; /* unchanged: owned; changed: borrowed, set late */
    std::vector<int> changed_at;        /* index in `files` of each changed file */
    std::unique_ptr<bool[]> stored;     /* files[i] is an unchanged one */

    ~incr_context_t() {
        for (size_t i = 0; i < cache.size(); i++) {
            if (stored[i]) {
                cbm_free_result(cache[i]);
            }
        }
    }
};

struct incr_unpack_job_t {
    incr_context_t *context;
    std::vector<const cbm::FileDefs *> records; /* per context file; NULL for a changed one */
    std::atomic<int> damaged{0};
};

static void incr_unpack_one(int i, void *userdata) {
    incr_unpack_job_t *job = (incr_unpack_job_t *)userdata;
    if (job->records[(size_t)i]) {
        bool ok = false;
        job->context->cache[(size_t)i] = cbm::unpack_file_defs(*job->records[(size_t)i], &ok);
        if (!ok) {
            job->damaged.fetch_add(1);
        }
    }
}

/* Unpack what the changed files are resolved against. False when a record that
 * must be there is missing or damaged. Records of files that are neither
 * changed nor deleted are kept for the new database, those of files this mode
 * skips included. */
static bool incr_load_context(std::vector<cbm::FileDefs> all, const cbm_file_info_t *files,
                              int file_count, const bool *is_changed, char *const *deleted,
                              int deleted_count, incr_context_t *out) {
    std::unordered_set<std::string> gone;
    std::vector<CBMLanguage> languages; /* one of each family that changed */
    bool others = false;                /* so did a file without cross-file types */
    for (int i = 0; i < deleted_count; i++) {
        if (deleted[i]) {
            gone.insert(deleted[i]);
        }
    }
    auto needed = [&languages](CBMLanguage lang) {
        return std::any_of(languages.begin(), languages.end(),
                           [lang](CBMLanguage l) { return cbm_pxc_same_family(l, lang); });
    };
    for (int i = 0; i < file_count; i++) {
        if (is_changed[i]) {
            gone.insert(files[i].rel_path);
            if (!cbm_pxc_has_cross_lsp(files[i].language)) {
                others = true;
            } else if (!needed(files[i].language)) {
                languages.push_back(files[i].language);
            }
        }
    }
    for (cbm::FileDefs &r : all) {
        if (!gone.count(r.rel_path)) {
            out->records.push_back(std::move(r));
        }
    }
    std::unordered_map<std::string, const cbm::FileDefs *> by_path;
    for (const cbm::FileDefs &r : out->records) {
        by_path[r.rel_path] = &r;
    }
    incr_unpack_job_t job;
    job.context = out;
    for (int i = 0; i < file_count; i++) {
        if (is_changed[i]) {
            out->changed_at.push_back((int)out->files.size());
            job.records.push_back(NULL);
        } else if (needed(files[i].language)) {
            auto it = by_path.find(files[i].rel_path);
            if (it == by_path.end()) {
                cbm_log_warn("incremental.file_defs_missing", "path", files[i].rel_path);
                return false;
            }
            job.records.push_back(it->second);
        } else if (others && !cbm_pxc_has_cross_lsp(files[i].language) &&
                   by_path.count(files[i].rel_path)) {
            job.records.push_back(by_path[files[i].rel_path]); /* for its namespace */
        } else {
            continue;
        }
        out->files.push_back(files[i]);
    }
    int count = (int)out->files.size();
    out->stored.reset(new bool[(size_t)count + 1]());
    for (int i = 0; i < count; i++) {
        out->stored[(size_t)i] = job.records[(size_t)i] != NULL;
    }
    out->cache.assign((size_t)count, NULL);
    cbm_parallel_for(count, incr_unpack_one, &job, {});
    if (job.damaged.load() > 0) {
        cbm_log_warn("incremental.file_defs_damaged", "files", itoa_buf(job.damaged.load()));
        return false;
    }
    return true;
}

/* See registry_seed_t.first_labels. */
static void incr_first_labels(const incr_context_t *context,
                              std::unordered_map<std::string_view, const char *> *labels) {
    std::unordered_map<std::string_view, const char *> seen;
    for (size_t f = 0; f < context->cache.size(); f++) {
        const CBMFileResult *result = context->stored[f] ? context->cache[f] : NULL;
        seen.clear();
        for (int i = 0; result && i < result->defs.count; i++) {
            const CBMDefinition &def = result->defs.items[i];
            if (def.qualified_name && incr_label_is_registry_symbol(def.label)) {
                const char *first = seen.emplace(def.qualified_name, def.label).first->second;
                if (strcmp(first, def.label) != 0) {
                    labels->emplace(def.qualified_name, first);
                }
            }
        }
    }
}

typedef struct {
    std::unordered_map<std::string_view, int> index;           /* rel_path -> discovered file */
    std::vector<std::vector<const cbm_gbuf_node_t *>> by_file; /* and one for the rest */
} incr_symbols_t;

static void incr_collect_symbol(const cbm_gbuf_node_t *node, void *userdata) {
    incr_symbols_t *st = (incr_symbols_t *)userdata;
    if (incr_label_is_registry_symbol(node->label)) {
        auto it = st->index.find(node->file_path ? node->file_path : "");
        (it == st->index.end() ? st->by_file.back() : st->by_file[(size_t)it->second])
            .push_back(node);
    }
}

/* Put an unchanged file's symbols in the order its definitions are stored in, which
 * is that of the extraction. The graph lists them by name. */
static void incr_order_symbols(const CBMFileResult *stored,
                               std::vector<const cbm_gbuf_node_t *> *nodes) {
    if (!stored || nodes->size() < PAIR_LEN) {
        return;
    }
    std::unordered_map<std::string_view, int> at;
    at.reserve((size_t)stored->defs.count);
    for (int i = 0; i < stored->defs.count; i++) {
        if (stored->defs.items[i].qualified_name) {
            at.emplace(stored->defs.items[i].qualified_name, i);
        }
    }
    std::vector<std::pair<int, const cbm_gbuf_node_t *>> order;
    order.reserve(nodes->size());
    for (const cbm_gbuf_node_t *node : *nodes) {
        auto it = at.find(node->qualified_name);
        order.emplace_back(it == at.end() ? stored->defs.count : it->second, node);
    }
    std::stable_sort(order.begin(), order.end(),
                     [](const auto &a, const auto &b) { return a.first < b.first; });
    for (size_t i = 0; i < order.size(); i++) {
        (*nodes)[i] = order[i].second;
    }
}

/* Enter every definition in the order of a full index, files and symbols: of equally
 * good candidates for a name the resolver takes the first one entered. The
 * files read are not in the graph at this point. */
static void incr_seed_registry(const registry_seed_t *seed, const cbm_gbuf_t *gbuf,
                               const cbm_file_info_t *files, int file_count,
                               const incr_context_t *context, const incr_reads_t *reads) {
    incr_symbols_t symbols;
    symbols.by_file.resize((size_t)file_count + SKIP_ONE);
    for (int i = 0; i < file_count; i++) {
        symbols.index.emplace(files[i].rel_path, i);
    }
    cbm_gbuf_foreach_node(gbuf, incr_collect_symbol, &symbols);
    for (size_t f = 0; f < context->files.size(); f++) {
        auto it = context->stored[f] ? symbols.index.find(context->files[f].rel_path)
                                     : symbols.index.end();
        if (it != symbols.index.end()) {
            incr_order_symbols(context->cache[f], &symbols.by_file[(size_t)it->second]);
        }
    }
    size_t read = 0;
    for (int i = 0; i <= file_count; i++) {
        CBMLanguage lang = i < file_count ? files[i].language : CBM_LANG_COUNT;
        for (const cbm_gbuf_node_t *node : symbols.by_file[(size_t)i]) {
            registry_add_node(seed, node, lang);
        }
        if (read == reads->at.size() || reads->at[read] != i) {
            continue;
        }
        const CBMFileResult *result = reads->cache[read++];
        size_t prefix_len =
            lang == CBM_LANG_PYTHON
                ? cbm_pipeline_fqn_symbol_prefix_len(seed->project, files[i].rel_path)
                : 0;
        for (int d = 0; result && d < result->defs.count; d++) {
            (void)cbm_pipeline_register_def(seed->registry, &result->defs.items[d],
                                            files[i].rel_path, lang, prefix_len);
        }
    }
}

/* Put the changed files' results in their places among the stored ones. */
static void incr_place_results(incr_context_t *context, CBMFileResult *const *cache) {
    for (size_t i = 0; i < context->changed_at.size(); i++) {
        context->cache[(size_t)context->changed_at[i]] = cache[i];
    }
}

/* Resolve the files read, by the route a full index of the project takes, and in
 * its pass order. Saved edges are linked as soon as the definitions are back,
 * before anything is resolved. */
static void run_resolve(cbm_pipeline_ctx_t *ctx, incr_reads_t *reads, int workers,
                        const cbm_file_info_t *files, int file_count, incr_edges_t *edges,
                        incr_context_t *context, int *relinked) {
    struct timespec t;
    const cbm_file_info_t *changed_files = reads->files.data();
    CBMFileResult **cache = reads->cache.data();
    const int ci = reads->count();

    if (ci == 0) {
        /* Deletions only: what stands may implement or override less now. */
        *relinked += incr_relink_edges(edges, false);
        (void)cbm_pipeline_implements_go(ctx);
        (void)cbm_pipeline_override_explicit(ctx);
        return;
    }

    incr_place_results(context, cache);

    if (workers > SKIP_ONE) {
        cbm_log_info("incremental.mode", "mode", "parallel", "workers", itoa_buf(workers),
                     "changed", itoa_buf(ci));

        cbm_clock_gettime(CLOCK_MONOTONIC, &t);
        cbm_gbuf_merge(ctx->gbuf, reads->nodes);
        cbm_gbuf_free(reads->nodes);
        reads->nodes = NULL;
        cbm_gbuf_canonicalize(ctx->gbuf);
        cbm_build_registry_from_cache(ctx, changed_files, ci, cache);
        *relinked += incr_relink_edges(edges, false);
        /* Both drew ids from the buffer's own counter: resolve workers must
         * not hand them out again (see run_parallel_pipeline). */
        atomic_store(&reads->ids, cbm_gbuf_next_id(ctx->gbuf));
        cbm_log_info("pass.timing", "pass", "incr_registry", "elapsed_ms",
                     itoa_buf((int)elapsed_ms(t)));

        cbm_clock_gettime(CLOCK_MONOTONIC, &t);
        cbm_pxc_project_t cross;
        cbm_pxc_project_build(&cross, ctx, context->files.data(), (int)context->files.size(),
                              context->cache.data());
        std::vector<char *> modules((size_t)ci); /* per changed file; borrowed */
        for (int i = 0; cross.def_modules && i < ci; i++) {
            modules[(size_t)i] = cross.def_modules[context->changed_at[(size_t)i]];
        }
        cbm_log_info("pass.timing", "pass", "incr_lsp_cross_prepare", "elapsed_ms",
                     itoa_buf((int)elapsed_ms(t)));
        cbm_clock_gettime(CLOCK_MONOTONIC, &t);
        cbm_parallel_resolve(ctx, changed_files, ci, cache, &reads->ids, workers, cross.defs,
                             cross.def_count, cross.def_modules ? modules.data() : NULL,
                             cross.index, &cross.registries);
        cbm_pxc_project_free(&cross);
        cbm_pipeline_sync_next_id(ctx->gbuf, &reads->ids);
        cbm_log_info("pass.timing", "pass", "incr_resolve", "elapsed_ms",
                     itoa_buf((int)elapsed_ms(t)));

        /* FastAPI Depends() edges: the sequential calls pass runs this
         * itself; the parallel resolve does not (#2945). */
        ctx->result_cache = cache;
        cbm_pipeline_pass_fastapi_depends(ctx, changed_files, ci);
        ctx->result_cache = NULL;
        cbm_pipeline_infra_routes(ctx->gbuf, changed_files, cache, ci);
        cbm_pipeline_pass_k8s(ctx, changed_files, ci);
    } else {
        cbm_log_info("incremental.mode", "mode", "sequential", "changed", itoa_buf(ci));
        cbm_pipeline_set_pkgmap(cbm_pkgmap_build_from_repo(ctx->repo_path, files, file_count,
                                                           ctx->project_name, ctx->excluded_dirs,
                                                           ctx->excluded_count));
        ctx->result_cache = cache;
        ctx->results_ready = true;
        cbm_pipeline_pass_definitions(ctx, changed_files, ci);
        *relinked += incr_relink_edges(edges, false);
        cbm_pipeline_pass_k8s(ctx, changed_files, ci);
        cbm_pipeline_pass_lsp_cross(ctx, context->files.data(), (int)context->files.size(),
                                    context->cache.data(), context->stored.get());
        cbm_pipeline_pass_calls(ctx, changed_files, ci);
        cbm_pipeline_pass_usages(ctx, changed_files, ci);
        cbm_pipeline_pass_semantic(ctx, changed_files, ci);
        cbm_pipeline_infra_routes(ctx->gbuf, changed_files, cache, ci);
        ctx->result_cache = NULL;
        ctx->results_ready = false;
        cbm_pipeline_release_seq_cross(ctx);
    }
    for (cbm::FileDefs &r : cbm::pack_file_defs(changed_files, ci, cache)) {
        context->records.push_back(std::move(r));
    }
    for (CBMFileResult *&result : reads->cache) {
        cbm_free_result(result);
        result = NULL;
    }
    if (workers <= SKIP_ONE) {
        /* As run_sequential_pipeline: this thread's parser must not outlive
         * the allocator epoch it was made in (#773). */
        cbm_destroy_thread_parser();
    }
}

static void postpass_decorator_tags(cbm_pipeline_ctx_t *ctx) {
    cbm_pipeline_pass_decorator_tags(ctx->gbuf, ctx->project_name);
}
static void postpass_configlink(cbm_pipeline_ctx_t *ctx) {
    cbm_pipeline_pass_configlink(ctx);
}
static void postpass_route_nodes(cbm_pipeline_ctx_t *ctx) {
    cbm_pipeline_create_route_nodes(ctx->gbuf);
}
static void postpass_similarity(cbm_pipeline_ctx_t *ctx) {
    cbm_pipeline_pass_similarity(ctx);
}
static void postpass_semantic_edges(cbm_pipeline_ctx_t *ctx) {
    cbm_pipeline_pass_semantic_edges(ctx);
}

/* The full index's predump passes in its order (run_predump_passes); each
 * reads the whole graph and settles on the same result when run again. */
static void run_postpasses(cbm_pipeline_ctx_t *ctx, const cbm_file_info_t *changed_files, int ci) {
    struct timespec t;

    cbm_clock_gettime(CLOCK_MONOTONIC, &t);
    cbm_pipeline_pass_tests(ctx, changed_files, ci);
    cbm_log_info("pass.timing", "pass", "incr_tests", "elapsed_ms", itoa_buf((int)elapsed_ms(t)));

    static const struct {
        void (*fn)(cbm_pipeline_ctx_t *ctx);
        const char *name;
        bool not_in_fast;
    } passes[] = {
        {postpass_decorator_tags, "incr_decorator_tags", false},
        {postpass_configlink, "incr_configlink", false},
        {postpass_route_nodes, "incr_route_match", false},
        {postpass_similarity, "incr_similarity", true},
        {postpass_semantic_edges, "incr_semantic_edges", true},
        {cbm_pipeline_pass_complexity, "incr_complexity", false},
        /* Last: it reads the CALLS, USAGE and TESTS degree of every symbol.
         * Every symbol is rescored, and a score that did not change leaves
         * the node's properties untouched. */
        {cbm_pipeline_pass_importance, "incr_importance", false},
    };
    for (const auto &pass : passes) {
        if (pass.not_in_fast && ctx->mode == CBM_MODE_FAST) {
            continue;
        }
        cbm_clock_gettime(CLOCK_MONOTONIC, &t);
        pass.fn(ctx);
        cbm_log_info("pass.timing", "pass", pass.name, "elapsed_ms", itoa_buf((int)elapsed_ms(t)));
    }
}

/* Delete old DB and dump merged graph + hashes to disk.
 * Mode-skipped hash rows are preserved across the rebuild so subsequent
 * reindexes can correctly distinguish "never indexed" from "indexed but
 * not visited this pass".
 * Returns 0, or non-zero when the graph could not be written: the database is
 * then the one of the last run, and nothing of this run is in it. */
static int dump_and_persist(cbm_pipeline_t *p, cbm_gbuf_t *gbuf, const char *db_path,
                            const char *project, cbm_file_info_t *files, int file_count,
                            const cbm_file_hash_t *mode_skipped, int mode_skipped_count,
                            const char *repo_path, const cbm_coverage_row_t *cov, int cov_count,
                            const classified_version *versions,
                            const std::vector<cbm::FileDefs> &file_defs) {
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

    /* The writer renames a finished file over the old database and removes the
     * old -wal and -shm then: until that, the old database stays whole. */
    const int nodes = cbm_gbuf_node_count(gbuf); /* the dump frees the node index */
    const int edges = cbm_gbuf_edge_count(gbuf);
    int dump_rc = cbm_gbuf_dump_to_sqlite(gbuf, db_path);
    cbm_log_info("incremental.dump", "rc", itoa_buf(dump_rc), "elapsed_ms",
                 itoa_buf((int)elapsed_ms(t)));
    if (dump_rc != 0) {
        /* This run's hashes in the old database would call it current. */
        cbm_log_error("incremental.err", "msg", "dump_failed", "project", project);
        free(saved_adr);
        return dump_rc;
    }
    /* For the #334 plausibility gate, as on the full route. */
    cbm_pipeline_set_committed_counts(p, nodes, edges);

    bool stamp_failed = false;
    cbm_store_t *hash_store = cbm_store_open_path(db_path);
    if (hash_store) {
        /* #769: this path REPLACES the DB, so the format stamp has
         * to be re-applied here as well as on the full-index dump. Without it
         * every run after an incremental reads user_version 0 and is forced
         * through a needless full rebuild. */
        if (cbm_store_set_format_version(hash_store, CBM_INDEX_FORMAT_VERSION) != CBM_STORE_OK) {
            cbm_log_error("incremental.err", "msg", "format_version", "project", project);
        }

        persist_hashes(hash_store, project, files, file_count, mode_skipped, mode_skipped_count,
                       versions);

        if (!cbm::save_file_defs(hash_store, project, file_defs)) {
            /* The next update finds them missing and takes the full route. */
            cbm_log_error("incremental.err", "msg", "persist_file_defs", "project", project);
        }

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
        if (!atomic_load(cbm_pipeline_cancelled_ptr(p))) {
            stamp_failed = cbm_pipeline_stamp_branch_store(p, hash_store) < 0;
        }

        cbm_store_close(hash_store);
    }
    free(saved_adr);
    if (!hash_store) {
        /* No format version either: the next run rebuilds. */
        cbm_log_error("incremental.err", "msg", "reopen_failed", "project", project);
        return CBM_STORE_ERR;
    }

    /* Auto-update artifact if one already exists (persistence was enabled
     * previously). Not after a failed stamp: the copy would carry the new
     * graph under the old branch; the end-of-run stamp retries, and exports
     * only once it holds. */
    cbm_pipeline_set_artifact_stale(p, true);
    if (!stamp_failed && repo_path && cbm_artifact_exists(repo_path) &&
        cbm_artifact_export(db_path, repo_path, project, CBM_ARTIFACT_FAST) == 0) {
        cbm_pipeline_set_artifact_stale(p, false);
    }
    return 0;
}

/* Whether a full index costs less than an update that reads `total` files. An
 * update that reads everything takes a tenth to a third longer than a full
 * index. On 8 cores the two met at 63% of the files of etcd and at 34% of
 * those of django; near half of them they are within a tenth of each other. */
static bool incr_full_is_cheaper(int total, int file_count) {
    return file_count > CBM_PIPELINE_MIN_FILES_FOR_PARALLEL && total > file_count / PAIR_LEN;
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
        return CBM_INCREMENTAL_NEEDS_FULL;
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

    struct timespec t;

    /* Step 1: Load existing graph into RAM */
    cbm_clock_gettime(CLOCK_MONOTONIC, &t);
    cbm_gbuf_t *existing = cbm_gbuf_new(project, cbm_pipeline_repo_path(p));
    int load_rc = cbm_gbuf_load_from_db(existing, db_path, project);
    cbm_log_info("incremental.load_db", "rc", itoa_buf(load_rc), "nodes",
                 itoa_buf(cbm_gbuf_node_count(existing)), "edges",
                 itoa_buf(cbm_gbuf_edge_count(existing)), "elapsed_ms",
                 itoa_buf((int)elapsed_ms(t)));

    /* Leave with nothing written. */
    auto give_up = [&](int rc) {
        cbm_gbuf_free(existing);
        free(is_changed);
        for (int i = 0; i < deleted_count; i++) {
            free(deleted[i]);
        }
        free(deleted);
        free_mode_skipped(mode_skipped, mode_skipped_count);
        cbm_store_free_coverage(old_cov, old_cov_count);
        return rc;
    };
    std::vector<cbm::FileDefs> records;
    bool records_ok = load_rc == 0 && cbm::load_file_defs(store, project, records);
    cbm_store_close(store);
    if (load_rc != 0) {
        cbm_log_error("incremental.err", "msg", "load_db_failed");
        return give_up(CBM_INCREMENTAL_NEEDS_FULL);
    }
    if (!records_ok) {
        return give_up(CBM_INCREMENTAL_NEEDS_FULL);
    }

    /* See incr_find_partner. */
    int partner_count =
        incr_add_partners(existing, files, file_count, is_changed, deleted, deleted_count);
    if (partner_count > 0) {
        cbm_log_info("incremental.partners", "files", itoa_buf(partner_count));
    }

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

    cbm_registry_t *registry = cbm_registry_new();
    cbm_pipeline_ctx_t ctx = {
        .project_name = project,
        .repo_path = cbm_pipeline_repo_path(p),
        .gbuf = existing,
        .registry = registry,
        .cancelled = cbm_pipeline_cancelled_ptr(p),
        .pipeline = p, /* so passes can record per-file skips (Track B) */
        .mode = cbm_pipeline_get_mode(p),
        .path_aliases = path_aliases,
        .cc_index = cc_index,
        .excluded_dirs = excluded_dirs,
        .excluded_count = excluded_count,
        /* Re-extracted files spell their Module QNs from the stem collisions
         * of the whole discovered set, as in a full run. */
        .stem_marks = &stem_marks,
        .before_imports = incr_restore_imports,
    };
    auto release_ctx = [&]() {
        cbm_registry_free(registry);
        cbm_stem_marks_free(&stem_marks);
        cbm_path_alias_collection_free(path_aliases);
        cbm_cc_index_free(cc_index);
        /* The parallel extract built a package map (merge_pkg_entries); the full
         * pipeline frees its own at cleanup, so an incremental run must too. */
        cbm_pkgmap_free(cbm_pipeline_get_pkgmap());
        cbm_pipeline_set_pkgmap(NULL);
        cbm_pipeline_clear_nsmap();
    };

    /* Step 2: Read the changed files, then the unchanged ones their new
     * definitions reach. The graph stays as it is until all are known. */
    int errors_before = 0;
    cbm_pipeline_get_file_errors(p, NULL, &errors_before);
    const int cores = cbm_default_worker_count(true);
    const int workers = file_count > CBM_PIPELINE_MIN_FILES_FOR_PARALLEL ? cores : SKIP_ONE;
    incr_reads_t reads;
    incr_read_files(&ctx, files, file_count, is_changed, workers, &reads);
    cbm::OverloadNames overloads;
    int affected = 0;
    if (!cbm_pipeline_check_cancel(&ctx)) {
        incr_records_t by_path;
        for (const cbm::FileDefs &r : records) {
            by_path[r.rel_path] = &r;
        }
        affected = incr_add_affected(existing, files, file_count, &reads, deleted, deleted_count,
                                     by_path, is_changed, &overloads);
    }
    if (affected > 0) {
        (void)incr_add_partners(existing, files, file_count, is_changed, deleted, deleted_count);
        int total = (int)std::count(is_changed, is_changed + file_count, true);
        if (incr_full_is_cheaper(total, file_count)) {
            cbm_log_info("incremental.too_wide", "files", itoa_buf(total), "of",
                         itoa_buf(file_count));
            cbm_pipeline_trim_file_errors(p, errors_before);
            release_ctx();
            return give_up(CBM_INCREMENTAL_NEEDS_FULL);
        }
        incr_read_files(&ctx, files, file_count, is_changed, workers, &reads);
    }
    if (cbm_pipeline_check_cancel(&ctx)) {
        /* Files are missing from what was read: writing it would lose them. */
        release_ctx();
        return give_up(CBM_NOT_FOUND);
    }

    cbm_clock_gettime(CLOCK_MONOTONIC, &t);
    incr_context_t context;
    if (!incr_load_context(std::move(records), files, file_count, is_changed, deleted,
                           deleted_count, &context)) {
        cbm_pipeline_trim_file_errors(p, errors_before);
        release_ctx();
        return give_up(CBM_INCREMENTAL_NEEDS_FULL);
    }
    cbm_log_info("incremental.file_defs", "files", itoa_buf((int)context.files.size()),
                 "elapsed_ms", itoa_buf((int)elapsed_ms(t)));
    free(is_changed);

    const int ci = reads.count();
    const cbm_file_info_t *changed_files = reads.files.data();
    for (int i = 0; i < ci; i++) {
        const std::string &digest = reads.digests[(size_t)i];
        if (!digest.empty()) {
            classified_version &version = versions[(size_t)reads.at[(size_t)i]];
            snprintf(version.sha256, sizeof(version.sha256), "%s", digest.c_str());
        }
    }
    cbm_log_info("incremental.reparse", "files", itoa_buf(ci));
    cbm_pipeline_set_files_reparsed(p, ci);

    /* Step 3: Take the edges the purge would break out of the graph; see the
     * comment at incr_saved_edge_t. */
    std::vector<const char *> stale;
    for (int i = 0; i < ci; i++) {
        stale.push_back(changed_files[i].rel_path);
    }
    for (int i = 0; i < deleted_count; i++) {
        if (deleted[i]) {
            stale.push_back(deleted[i]);
        }
    }
    std::vector<incr_file_history_t> history =
        incr_file_history(existing, project, changed_files, ci);
    incr_edges_t edges = {existing,
                          cbm_ht_create((uint32_t)stale.size() * PAIR_LEN),
                          cbm_pipeline_get_mode(p) != CBM_MODE_FAST,
                          {},
                          {},
                          {},
                          {}};
    for (int i = 0; i < ci; i++) {
        if (changed_files[i].language == CBM_LANG_CPP ||
            changed_files[i].language == CBM_LANG_CUDA) {
            edges.cpp_files.insert(changed_files[i].rel_path);
        }
    }
    if (!edges.cpp_files.empty()) {
        cbm_gbuf_foreach_node(existing, incr_note_cpp_node, &edges);
    }
    ctx.before_imports_data = &edges;
    /* The import maps cover the stored files as well. */
    ctx.project_files = context.files.data();
    ctx.project_results = context.cache.data();
    ctx.project_file_count = (int)context.files.size();
    for (const char *path : stale) {
        cbm_ht_set(edges.gone, path, (void *)path); /* key borrowed */
    }
    cbm_clock_gettime(CLOCK_MONOTONIC, &t);
    int edges_out = cbm_gbuf_delete_edges_if(existing, incr_edge_leaves, &edges);
    int captured = (int)edges.saved.size();
    for (incr_saved_edge_t &edge : edges.saved) {
        edge.source_qn = overloads.to_new(edge.source_qn);
        edge.target_qn = overloads.to_new(edge.target_qn);
    }
    cbm_log_info("incremental.edge_snapshot", "captured", itoa_buf(captured), "dropped",
                 itoa_buf(edges_out - captured), "elapsed_ms", itoa_buf((int)elapsed_ms(t)));

    /* Step 4: Purge stale nodes. Upstream #1300: say what is about to run, so
     * that a stall here leaves a trace. */
    cbm_clock_gettime(CLOCK_MONOTONIC, &t);
    cbm_log_info("incremental.purge.start", "changed", itoa_buf(ci), "deleted",
                 itoa_buf(deleted_count));
    int purged = cbm_gbuf_delete_by_files(existing, stale.data(), (int)stale.size());
    cbm_log_info("incremental.purge.progress", "files_done", itoa_buf((int)stale.size()),
                 "files_total", itoa_buf((int)stale.size()));
    cbm_log_info("incremental.purge", "elapsed_ms", itoa_buf((int)elapsed_ms(t)), "nodes",
                 itoa_buf(purged));
    cbm_ht_free(edges.gone);
    edges.gone = NULL;
    stale.clear();
    for (int i = 0; i < deleted_count; i++) {
        free(deleted[i]);
    }
    free(deleted);

    /* Step 5: Registry + resolve */
    cbm_clock_gettime(CLOCK_MONOTONIC, &t);
    registry_seed_t seed = {registry, project, {}};
    incr_first_labels(&context, &seed.first_labels);
    incr_seed_registry(&seed, existing, files, file_count, &context, &reads);
    cbm_log_info("incremental.registry_seed", "symbols", itoa_buf(cbm_registry_size(registry)),
                 "elapsed_ms", itoa_buf((int)elapsed_ms(t)));

    if (reads.nodes) { /* the extracted nodes, merged below, hold ids above the graph's */
        cbm_pipeline_sync_next_id(existing, &reads.ids);
    }
    incr_create_files(existing, project, &stem_marks, changed_files, ci, history);

    int relinked = 0;
    run_resolve(&ctx, &reads, workers, files, file_count, &edges, &context, &relinked);
    /* What was not there yet: the k8s resources, and the Routes only a
     * standing edge needs. */
    relinked += incr_relink_edges(&edges, true);
    cbm_log_info("incremental.edge_relink", "relinked", itoa_buf(relinked), "captured",
                 itoa_buf(captured));
    run_postpasses(&ctx, changed_files, ci);
    incr_drop_orphans(&edges, deleted_count > 0);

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
            cbm_ht_set(changed_set, changed_files[i].rel_path, (void *)&changed_files[i]);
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

    const bool cancelled = cbm_pipeline_check_cancel(&ctx) != 0;
    release_ctx();

    /* Step 7: Dump to disk (preserves mode-skipped hash rows so the next
     * reindex can correctly classify those files instead of seeing them
     * as never-existed; also exports a fast-mode artifact when one is
     * already present alongside the repo). */
    /* A cancelled run has not resolved every file: not written either. */
    int rc = cancelled
                 ? CBM_NOT_FOUND
                 : dump_and_persist(p, existing, db_path, project, files, file_count, mode_skipped,
                                    mode_skipped_count, cbm_pipeline_repo_path(p), cov, cov_n,
                                    versions.data(), context.records);
    free(cov);
    cbm_store_free_coverage(old_cov, old_cov_count);
    free_mode_skipped(mode_skipped, mode_skipped_count);
    cbm_gbuf_free(existing);

    if (rc != 0) {
        return CBM_NOT_FOUND; /* never CBM_INCREMENTAL_NEEDS_FULL */
    }
    cbm_log_info("incremental.done", "elapsed_ms", itoa_buf((int)elapsed_ms(t0)));
    return 0;
}
