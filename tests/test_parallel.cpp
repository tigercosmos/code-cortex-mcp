/*
 * test_parallel.c — Tests for the three-phase parallel pipeline.
 *
 * Validates parity between sequential (4-pass) and parallel (3-phase)
 * pipeline modes on a small Go test fixture.
 *
 * Suite: suite_parallel
 */
#include "../src/foundation/compat.h"
#include "test_framework.h"
#include "test_helpers.h"
#include "pipeline/pipeline.h"
#include "pipeline/pipeline_internal.h"
#include "pipeline/pass_lsp_cross.h"
#include "pipeline/lsp_resolve.h"
#include "pipeline/worker_pool.h"
#include "graph_buffer/graph_buffer.h"
#include "discover/discover.h"
#include "foundation/platform.h"
#include "foundation/log.h"
#include "cbm.h"

#include <stdlib.h>
#include <string.h>
#include "../src/foundation/cbm_atomic.h"
#include <sys/stat.h>

/* ── Helper: create temp test repo ───────────────────────────────── */

static char g_par_tmpdir[256];

static int setup_parallel_repo(void) {
    snprintf(g_par_tmpdir, sizeof(g_par_tmpdir), "/tmp/cbm_par_XXXXXX");
    if (!cbm_mkdtemp(g_par_tmpdir))
        return -1;

    char path[512];

    /* main.go */
    snprintf(path, sizeof(path), "%s/main.go", g_par_tmpdir);
    FILE *f = fopen(path, "w");
    if (!f)
        return -1;
    fprintf(f, "package main\n\nimport \"pkg\"\n\n"
               "func main() {\n\tpkg.Serve()\n}\n");
    fclose(f);

    /* pkg/ */
    snprintf(path, sizeof(path), "%s/pkg", g_par_tmpdir);
    cbm_mkdir(path);

    /* pkg/service.go */
    snprintf(path, sizeof(path), "%s/pkg/service.go", g_par_tmpdir);
    f = fopen(path, "w");
    if (!f)
        return -1;
    fprintf(f, "package pkg\n\nimport \"pkg/util\"\n\n"
               "func Serve() {\n\tutil.Help()\n}\n");
    fclose(f);

    /* pkg/util/ */
    snprintf(path, sizeof(path), "%s/pkg/util", g_par_tmpdir);
    cbm_mkdir(path);

    /* pkg/util/helper.go */
    snprintf(path, sizeof(path), "%s/pkg/util/helper.go", g_par_tmpdir);
    f = fopen(path, "w");
    if (!f)
        return -1;
    fprintf(f, "package util\n\nfunc Help() {}\n");
    fclose(f);

    return 0;
}

static void rm_rf(const char *path) {
    th_rmtree(path);
}

static void teardown_parallel_repo(void) {
    if (g_par_tmpdir[0])
        rm_rf(g_par_tmpdir);
    g_par_tmpdir[0] = '\0';
}

/* ── Run sequential pipeline on files, returning gbuf ─────────────── */

static cbm_gbuf_t *run_sequential(const char *project, const char *repo_path,
                                  cbm_file_info_t *files, int file_count) {
    cbm_gbuf_t *gbuf = cbm_gbuf_new(project, repo_path);
    cbm_registry_t *reg = cbm_registry_new();
    atomic_int cancelled;
    atomic_init(&cancelled, 0);

    cbm_pipeline_ctx_t ctx = {
        .project_name = project,
        .repo_path = repo_path,
        .gbuf = gbuf,
        .registry = reg,
        .cancelled = &cancelled,
    };

    cbm_init();
    cbm_pipeline_pass_definitions(&ctx, files, file_count);
    cbm_pipeline_pass_calls(&ctx, files, file_count);
    cbm_pipeline_pass_usages(&ctx, files, file_count);
    cbm_pipeline_pass_semantic(&ctx, files, file_count);

    cbm_registry_free(reg);
    return gbuf;
}

/* ── Run parallel pipeline on files, returning gbuf ───────────────── */

static cbm_gbuf_t *run_parallel(const char *project, const char *repo_path, cbm_file_info_t *files,
                                int file_count, int worker_count) {
    cbm_gbuf_t *gbuf = cbm_gbuf_new(project, repo_path);
    cbm_registry_t *reg = cbm_registry_new();
    atomic_int cancelled;
    atomic_init(&cancelled, 0);

    cbm_pipeline_ctx_t ctx = {
        .project_name = project,
        .repo_path = repo_path,
        .gbuf = gbuf,
        .registry = reg,
        .cancelled = &cancelled,
    };

    cbm_atomic_int64 shared_ids;
    int64_t gbuf_next = cbm_gbuf_next_id(gbuf);
    atomic_init(&shared_ids, gbuf_next);

    CBMFileResult **result_cache = (CBMFileResult **)calloc(file_count, sizeof(CBMFileResult *));

    cbm_init();
    cbm_parallel_extract(&ctx, files, file_count, result_cache, &shared_ids, worker_count);
    cbm_gbuf_set_next_id(gbuf, atomic_load(&shared_ids));

    cbm_build_registry_from_cache(&ctx, files, file_count, result_cache);

    /* Cross-file LSP — mirrors run_parallel_pipeline ordering in pipeline.c.
     * Build the project-wide all_defs[] precondition, then feed it into
     * cbm_parallel_resolve where the fused resolve_worker invokes
     * cbm_pxc_run_one(_ts) per file BEFORE materializing CALLS edges. */
    char **def_modules = (char **)calloc((size_t)file_count, sizeof(char *));
    int def_count = 0;
    CBMLSPDef *all_defs = def_modules
                              ? cbm_pxc_collect_all_defs(&ctx, result_cache, files, file_count,
                                                         ctx.project_name, def_modules, &def_count)
                              : NULL;
    CBMModuleDefIndex *module_def_index =
        all_defs ? cbm_pxc_build_module_def_index(all_defs, def_count) : NULL;

    cbm_parallel_resolve(&ctx, files, file_count, result_cache, &shared_ids, worker_count, all_defs,
                         def_count, def_modules, module_def_index,
                         NULL /* cross_registries — tests use per-file path */);
    cbm_gbuf_set_next_id(gbuf, atomic_load(&shared_ids));

    cbm_pxc_free_module_def_index(module_def_index);
    free(all_defs);
    if (def_modules) {
        for (int i = 0; i < file_count; i++) {
            free(def_modules[i]);
        }
        free(def_modules);
    }

    for (int i = 0; i < file_count; i++)
        if (result_cache[i])
            cbm_free_result(result_cache[i]);
    free(result_cache);

    cbm_registry_free(reg);
    return gbuf;
}

/* ── Parity Tests ─────────────────────────────────────────────────── */

static cbm_gbuf_t *g_seq_gbuf = NULL;
static cbm_gbuf_t *g_par_gbuf = NULL;
static int g_parity_setup_done = 0;

static int ensure_parity_setup(void) {
    if (g_parity_setup_done)
        return 0;

    if (setup_parallel_repo() != 0)
        return -1;

    /* Discover files */
    cbm_discover_opts_t opts = {.mode = CBM_MODE_FULL};
    cbm_file_info_t *files = NULL;
    int file_count = 0;
    if (cbm_discover(g_par_tmpdir, &opts, &files, &file_count) != 0)
        return -1;

    const char *project = "par-test";

    /* Build structure for both (need File/Folder nodes before definitions) */
    /* For parity, we need the structure pass too. Let's just compare
     * definition/call/usage/semantic edge counts. */

    /* Run both modes */
    g_seq_gbuf = run_sequential(project, g_par_tmpdir, files, file_count);
    g_par_gbuf = run_parallel(project, g_par_tmpdir, files, file_count, 2);

    cbm_discover_free(files, file_count);
    g_parity_setup_done = 1;
    return 0;
}

static void parity_teardown(void) {
    if (g_seq_gbuf) {
        cbm_gbuf_free(g_seq_gbuf);
        g_seq_gbuf = NULL;
    }
    if (g_par_gbuf) {
        cbm_gbuf_free(g_par_gbuf);
        g_par_gbuf = NULL;
    }
    teardown_parallel_repo();
    g_parity_setup_done = 0;
}

/* Node count parity */
TEST(parallel_node_count) {
    if (ensure_parity_setup() != 0)
        FAIL("setup failed");
    int seq = cbm_gbuf_node_count(g_seq_gbuf);
    int par = cbm_gbuf_node_count(g_par_gbuf);
    ASSERT_GT(seq, 0);
    ASSERT_EQ(seq, par);
    PASS();
}

/* Edge type parity tests */
static int assert_edge_type_parity(const char *type) {
    if (ensure_parity_setup() != 0)
        return -1;
    int seq = cbm_gbuf_edge_count_by_type(g_seq_gbuf, type);
    int par = cbm_gbuf_edge_count_by_type(g_par_gbuf, type);
    if (seq != par) {
        printf("  FAIL: %s edges: seq=%d par=%d\n", type, seq, par);
        return 1;
    }
    return 0;
}

TEST(parallel_calls_parity) {
    int rc = assert_edge_type_parity("CALLS");
    if (rc == -1)
        FAIL("setup failed");
    ASSERT_EQ(rc, 0);
    PASS();
}

TEST(parallel_defines_parity) {
    int rc = assert_edge_type_parity("DEFINES");
    if (rc == -1)
        FAIL("setup failed");
    ASSERT_EQ(rc, 0);
    PASS();
}

TEST(parallel_defines_method_parity) {
    int rc = assert_edge_type_parity("DEFINES_METHOD");
    if (rc == -1)
        FAIL("setup failed");
    ASSERT_EQ(rc, 0);
    PASS();
}

TEST(parallel_imports_parity) {
    int rc = assert_edge_type_parity("IMPORTS");
    if (rc == -1)
        FAIL("setup failed");
    ASSERT_EQ(rc, 0);
    PASS();
}

TEST(parallel_usage_parity) {
    int rc = assert_edge_type_parity("USAGE");
    if (rc == -1)
        FAIL("setup failed");
    ASSERT_EQ(rc, 0);
    PASS();
}

TEST(parallel_inherits_parity) {
    int rc = assert_edge_type_parity("INHERITS");
    if (rc == -1)
        FAIL("setup failed");
    ASSERT_EQ(rc, 0);
    PASS();
}

TEST(parallel_implements_parity) {
    int rc = assert_edge_type_parity("IMPLEMENTS");
    if (rc == -1)
        FAIL("setup failed");
    ASSERT_EQ(rc, 0);
    PASS();
}

TEST(parallel_total_edges) {
    if (ensure_parity_setup() != 0)
        FAIL("setup failed");
    int seq = cbm_gbuf_edge_count(g_seq_gbuf);
    int par = cbm_gbuf_edge_count(g_par_gbuf);
    ASSERT_GT(seq, 0);
    ASSERT_EQ(seq, par);
    PASS();
}

/* ── Empty file list ──────────────────────────────────────────────── */

TEST(parallel_empty_files) {
    cbm_gbuf_t *gbuf = cbm_gbuf_new("empty-proj", "/tmp");
    cbm_registry_t *reg = cbm_registry_new();
    atomic_int cancelled;
    atomic_init(&cancelled, 0);

    cbm_pipeline_ctx_t ctx = {
        .project_name = "empty-proj",
        .repo_path = "/tmp",
        .gbuf = gbuf,
        .registry = reg,
        .cancelled = &cancelled,
    };

    cbm_atomic_int64 shared_ids;
    atomic_init(&shared_ids, 1);

    CBMFileResult **cache = NULL;
    int rc = cbm_parallel_extract(&ctx, NULL, 0, cache, &shared_ids, 2);
    ASSERT_EQ(rc, 0);
    ASSERT_EQ(cbm_gbuf_node_count(gbuf), 0);

    cbm_registry_free(reg);
    cbm_gbuf_free(gbuf);
    PASS();
}

/* F14 (upstream 5992ea61): a definition's properties buffer was sized for its docstring and
 * variants only. A wide signature (50 annotated parameters) filled the rest of the 2 KB, and the
 * MinHash fingerprint "fp", structural profile "sp" and body tokens "bt" appended behind it were
 * dropped whole: no SIMILAR_TO edge and fewer SEMANTICALLY_RELATED edges for exactly the widest
 * definitions (jellyfin's ImageController actions, 2026-10-18). `small` has the same body and is
 * the control that the fixture produces all three at all. Both resolvers. */
static const char f14_body[] = "    total = 0\n"
                               "    for item in range(10):\n"
                               "        if item % 3 == 0:\n"
                               "            total += item * 2\n"
                               "        elif item % 5 == 1:\n"
                               "            total -= len(str(item))\n"
                               "        else:\n"
                               "            total ^= hash((item, total))\n"
                               "    values = [x * x for x in range(total % 7 + 3)]\n"
                               "    mapping = {str(k): v for k, v in enumerate(values)}\n"
                               "    while total > 100:\n"
                               "        total //= 3\n"
                               "    try:\n"
                               "        result = sorted(mapping.items(), key=lambda kv: kv[1])\n"
                               "    except ValueError as err:\n"
                               "        result = [(\"error\", str(err))]\n"
                               "    return result, total, mapping\n";

static bool f14_props_have(const cbm_gbuf_t *gb, const char *project, const char *name,
                           const char *venue) {
    char *qn = cbm_pipeline_fqn_compute(project, "pkg/wide.py", name);
    const cbm_gbuf_node_t *n = qn ? cbm_gbuf_find_by_qn(gb, qn) : NULL;
    free(qn);
    const char *p = n && n->properties_json ? n->properties_json : "";
    bool fp = strstr(p, "\"fp\":\"") != NULL;
    bool sp = strstr(p, "\"sp\":\"") != NULL;
    bool bt = strstr(p, "\"bt\":\"") != NULL;
    bool sig = strstr(p, "\"signature\":\"") != NULL;
    printf("  f14 %s %s: found=%d len=%zu fp=%d sp=%d bt=%d signature=%d\n", venue, name, n != NULL,
           strlen(p), fp, sp, bt, sig);
    return n && fp && sp && bt && sig;
}

TEST(parallel_wide_definition_keeps_fp_sp_bt_f14) {
    char params[CBM_SZ_4K];
    size_t pos = 0;
    for (int i = 0; i < 50; i++) {
        pos += (size_t)snprintf(params + pos, sizeof(params) - pos,
                                "%sp%02d: Dict[str, int] = None", i ? ", " : "", i);
    }
    char src[CBM_SZ_8K];
    snprintf(src, sizeof(src), "def small(a, b):\n%s\n\ndef wide(%s):\n%s", f14_body, params,
             f14_body);
    const char *project = "cbm_f14";
    char tmpdir[256];
    snprintf(tmpdir, sizeof(tmpdir), "/tmp/cbm_par_f14_XXXXXX");
    if (!cbm_mkdtemp(tmpdir)) {
        FAIL("mkdtemp failed");
    }
    char path[512];
    snprintf(path, sizeof(path), "%s/pkg/wide.py", tmpdir);
    if (th_write_file(path, src) != 0) {
        th_rmtree(tmpdir);
        FAIL("failed to write the F14 fixture");
    }
    cbm_file_info_t files[1] = {};
    files[0].path = path;
    files[0].rel_path = (char *)"pkg/wide.py";
    files[0].language = CBM_LANG_PYTHON;
    cbm_gbuf_t *graphs[2] = {run_sequential(project, tmpdir, files, 1),
                             run_parallel(project, tmpdir, files, 1, 2)};
    ASSERT_NOT_NULL(graphs[0]);
    ASSERT_NOT_NULL(graphs[1]);
    bool all = true;
    for (int g = 0; g < 2; g++) {
        const char *venue = g == 0 ? "sequential" : "parallel";
        bool control = f14_props_have(graphs[g], project, "small", venue);
        bool wide = f14_props_have(graphs[g], project, "wide", venue);
        all = all && control && wide;
    }
    cbm_gbuf_free(graphs[0]);
    cbm_gbuf_free(graphs[1]);
    th_rmtree(tmpdir);
    ASSERT_TRUE(all);
    PASS();
}

/* ── Graph buffer merge tests ─────────────────────────────────────── */

TEST(gbuf_shared_ids_unique) {
    cbm_atomic_int64 shared = 1;
    cbm_gbuf_t *ga = cbm_gbuf_new_shared_ids("proj", "/", &shared);
    cbm_gbuf_t *gb = cbm_gbuf_new_shared_ids("proj", "/", &shared);

    int64_t id1 = cbm_gbuf_upsert_node(ga, "Function", "foo", "proj.foo", "a.go", 1, 5, "{}");
    int64_t id2 = cbm_gbuf_upsert_node(gb, "Function", "bar", "proj.bar", "b.go", 1, 3, "{}");
    ASSERT_GT(id1, 0);
    ASSERT_GT(id2, 0);
    ASSERT_NEQ(id1, id2);

    cbm_gbuf_free(ga);
    cbm_gbuf_free(gb);
    PASS();
}

TEST(gbuf_merge_nodes) {
    cbm_atomic_int64 shared = 1;
    cbm_gbuf_t *dst = cbm_gbuf_new_shared_ids("proj", "/", &shared);
    cbm_gbuf_t *src = cbm_gbuf_new_shared_ids("proj", "/", &shared);

    cbm_gbuf_upsert_node(dst, "Function", "a", "proj.a", "a.go", 1, 5, "{}");
    cbm_gbuf_upsert_node(dst, "Function", "b", "proj.b", "a.go", 6, 10, "{}");
    cbm_gbuf_upsert_node(src, "Function", "c", "proj.c", "b.go", 1, 5, "{}");
    cbm_gbuf_upsert_node(src, "Function", "d", "proj.d", "b.go", 6, 10, "{}");

    ASSERT_EQ(cbm_gbuf_node_count(dst), 2);
    cbm_gbuf_merge(dst, src);
    ASSERT_EQ(cbm_gbuf_node_count(dst), 4);

    ASSERT_NOT_NULL(cbm_gbuf_find_by_qn(dst, "proj.c"));
    ASSERT_NOT_NULL(cbm_gbuf_find_by_qn(dst, "proj.d"));
    /* dst originals still there */
    ASSERT_NOT_NULL(cbm_gbuf_find_by_qn(dst, "proj.a"));
    ASSERT_NOT_NULL(cbm_gbuf_find_by_qn(dst, "proj.b"));

    cbm_gbuf_free(src);
    cbm_gbuf_free(dst);
    PASS();
}

TEST(gbuf_merge_edges) {
    cbm_atomic_int64 shared = 1;
    cbm_gbuf_t *dst = cbm_gbuf_new_shared_ids("proj", "/", &shared);
    cbm_gbuf_t *src = cbm_gbuf_new_shared_ids("proj", "/", &shared);

    int64_t a = cbm_gbuf_upsert_node(dst, "Function", "a", "proj.a", "a.go", 1, 5, "{}");
    int64_t b = cbm_gbuf_upsert_node(dst, "Function", "b", "proj.b", "a.go", 6, 10, "{}");
    /* Put an edge in src that references dst nodes (by ID) */
    cbm_gbuf_insert_edge(src, a, b, "CALLS", "{}");

    cbm_gbuf_merge(dst, src);
    ASSERT_GT(cbm_gbuf_edge_count(dst), 0);

    const cbm_gbuf_edge_t **edges = NULL;
    int count = 0;
    cbm_gbuf_find_edges_by_source_type(dst, a, "CALLS", &edges, &count);
    ASSERT_EQ(count, 1);
    ASSERT_EQ(edges[0]->target_id, b);

    cbm_gbuf_free(src);
    cbm_gbuf_free(dst);
    PASS();
}

TEST(gbuf_merge_empty_src) {
    cbm_atomic_int64 shared = 1;
    cbm_gbuf_t *dst = cbm_gbuf_new_shared_ids("proj", "/", &shared);
    cbm_gbuf_t *src = cbm_gbuf_new_shared_ids("proj", "/", &shared);

    cbm_gbuf_upsert_node(dst, "Function", "a", "proj.a", "a.go", 1, 5, "{}");
    int before = cbm_gbuf_node_count(dst);
    cbm_gbuf_merge(dst, src);
    ASSERT_EQ(cbm_gbuf_node_count(dst), before);

    cbm_gbuf_free(src);
    cbm_gbuf_free(dst);
    PASS();
}

TEST(gbuf_merge_src_free_safe) {
    cbm_atomic_int64 shared = 1;
    cbm_gbuf_t *dst = cbm_gbuf_new_shared_ids("proj", "/", &shared);
    cbm_gbuf_t *src = cbm_gbuf_new_shared_ids("proj", "/", &shared);

    cbm_gbuf_upsert_node(src, "Function", "x", "proj.x", "x.go", 1, 5, "{}");
    cbm_gbuf_merge(dst, src);
    cbm_gbuf_free(src); /* must not crash */

    /* dst node still accessible */
    ASSERT_NOT_NULL(cbm_gbuf_find_by_qn(dst, "proj.x"));
    cbm_gbuf_free(dst);
    PASS();
}

TEST(gbuf_next_id_accessors) {
    cbm_gbuf_t *gb = cbm_gbuf_new("proj", "/");
    ASSERT_EQ(cbm_gbuf_next_id(gb), 1);

    cbm_gbuf_upsert_node(gb, "Function", "foo", "proj.foo", "f.go", 1, 5, "{}");
    ASSERT_GT(cbm_gbuf_next_id(gb), 1);

    cbm_gbuf_set_next_id(gb, 100);
    int64_t id = cbm_gbuf_upsert_node(gb, "Function", "bar", "proj.bar", "f.go", 6, 10, "{}");
    ASSERT_GTE(id, 100);

    cbm_gbuf_free(gb);
    PASS();
}

TEST(gbuf_raise_next_id_never_lowers) {
    cbm_gbuf_t *gb = cbm_gbuf_new("proj", "/");
    cbm_gbuf_raise_next_id(gb, 100);
    ASSERT_EQ(cbm_gbuf_next_id(gb), 100);
    cbm_gbuf_raise_next_id(gb, 40);
    ASSERT_EQ(cbm_gbuf_next_id(gb), 100);
    int64_t id = cbm_gbuf_upsert_node(gb, "Function", "foo", "proj.foo", "f.go", 1, 5, "{}");
    ASSERT_EQ(id, 100);
    cbm_gbuf_free(gb);
    PASS();
}

#ifdef CBM_ENABLE_TEST_SEAMS
/* Edge ids in the main buffer stay unique through the parallel phases
 * (upstream cfab5d75). Merged worker nodes keep their shared ids, and merged
 * edges take fresh ids from the main counter after the highest of them, so
 * the main counter can end above the shared one. The sync after each
 * parallel phase used to set the main counter to the shared value anyway,
 * and later passes reused the merged edges' ids. Where the counter ends
 * depends on worker timing, so the seam pins it: right before each sync the
 * hook takes ID_SYNC_PUSH edge ids from the main buffer. */
enum { ID_FILES = 64, ID_SYNC_PUSH = 3 };

typedef struct {
    bool push;
    int syncs;
} id_sync_probe_t;

static void id_sync_hook(cbm_gbuf_t *gb, void *ctx) {
    auto *probe = static_cast<id_sync_probe_t *>(ctx);
    probe->syncs++;
    const cbm_gbuf_node_t **fns = NULL;
    int n = 0;
    if (!probe->push || cbm_gbuf_find_by_label(gb, "Function", &fns, &n) != 0 || n < 2) {
        return;
    }
    char props[CBM_SZ_64];
    for (int i = 0; i < ID_SYNC_PUSH; i++) {
        snprintf(props, sizeof(props), "{\"id_sync_probe\":%d}", (probe->syncs * ID_SYNC_PUSH) + i);
        cbm_gbuf_insert_edge(gb, fns[0]->id, fns[1]->id, "CALLS", props);
    }
}

typedef struct {
    int edges;
    int duplicates;
} edge_id_probe_t;

static void probe_edge_ids(const cbm_gbuf_t *gb, void *ctx) {
    auto *probe = static_cast<edge_id_probe_t *>(ctx);
    probe->edges = cbm_gbuf_edge_count(gb);
    probe->duplicates = cbm_gbuf_duplicate_edge_ids(gb);
}

/* `count` Go files; each function calls the next file's. `bump` changes the
 * bodies so a rerun sees every file as changed. */
static bool write_id_fixture(const char *repo, int count, int bump) {
    char path[512];
    char source[256];
    for (int i = 0; i < count; i++) {
        snprintf(path, sizeof(path), "%s/f%02d.go", repo, i);
        snprintf(source, sizeof(source),
                 "package main\n\nfunc F%02d() int {\n\treturn F%02d() + %d\n}\n", i,
                 (i + 1) % count, 1 + bump);
        if (th_write_file(path, source) != 0) {
            return false;
        }
    }
    return true;
}

TEST(parallel_full_index_keeps_edge_ids_unique) {
    if (cbm_default_worker_count(true) <= 1) {
        PASS(); /* the parallel route needs more than one worker */
    }
    char repo[256];
    snprintf(repo, sizeof(repo), "/tmp/cbm_par_ids_XXXXXX");
    ASSERT_NOT_NULL(cbm_mkdtemp(repo));
    /* More files than MIN_FILES_FOR_PARALLEL (50): the parallel route. */
    if (!write_id_fixture(repo, ID_FILES, 0)) {
        th_rmtree(repo);
        FAIL("failed to write the edge-id fixture");
    }
    char db_path[512];
    snprintf(db_path, sizeof(db_path), "%s/ids.db", repo);

    id_sync_probe_t syncs = {.push = true, .syncs = 0};
    edge_id_probe_t probe = {0, 0};
    cbm_pipeline_set_id_sync_hook_for_tests(id_sync_hook, &syncs);
    cbm_pipeline_set_before_dump_hook_for_tests(probe_edge_ids, &probe);
    cbm_pipeline_t *p = cbm_pipeline_new(repo, db_path, CBM_MODE_FULL);
    int rc = CBM_NOT_FOUND;
    if (p) {
        rc = cbm_pipeline_run(p);
        cbm_pipeline_free(p);
    }
    cbm_pipeline_set_before_dump_hook_for_tests(NULL, NULL);

    /* Rerun with every file changed: the incremental route's two parallel
     * syncs go through the same helper. */
    id_sync_probe_t incr_syncs = {.push = false, .syncs = 0};
    bool rewrote = write_id_fixture(repo, ID_FILES, 1);
    cbm_pipeline_set_id_sync_hook_for_tests(id_sync_hook, &incr_syncs);
    cbm_pipeline_t *second = rewrote ? cbm_pipeline_new(repo, db_path, CBM_MODE_FULL) : NULL;
    int second_rc = second ? cbm_pipeline_run(second) : CBM_NOT_FOUND;
    cbm_pipeline_free(second);
    cbm_pipeline_set_id_sync_hook_for_tests(NULL, NULL);
    th_rmtree(repo);

    ASSERT_EQ(rc, 0);
    /* Both full-route syncs (after extract, after resolve) go through the helper. */
    ASSERT_EQ(syncs.syncs, 2);
    ASSERT_GT(probe.edges, ID_FILES);
    ASSERT_EQ(probe.duplicates, 0);
    ASSERT_EQ(second_rc, 0);
    ASSERT_EQ(incr_syncs.syncs, 2);
    PASS();
}
#endif

/* ── Parallel-pipeline LSP-override regression ────────────────────── */
/* Pin the wiring fix that unified pass_calls.c (sequential) and
 * pass_parallel.c (parallel) on cbm_pipeline_find_lsp_resolution +
 * CBM_LSP_CONFIDENCE_FLOOR (lsp_resolve.h). Before the unification, the
 * parallel path carried its own lsp_override_resolution_pp at floor 0.5
 * while the sequential path used find_lsp_resolution at floor 0.6, so a
 * project produced different CALLS edge attributions depending on which
 * pipeline mode kicked in. This test indexes a small Python repo via
 * the parallel pipeline and asserts at least one resulting CALLS edge
 * carries an "lsp_*" strategy — proof the parallel path consults
 * result->resolved_calls and emits LSP-attributed edges. */

typedef struct {
    int lsp_strategy_count;
    int total_calls;
} lsp_edge_count_ctx_t;

static void count_lsp_call_edges(const cbm_gbuf_edge_t *edge, void *ud) {
    lsp_edge_count_ctx_t *c = (lsp_edge_count_ctx_t *)ud;
    if (!edge || !edge->type || strcmp(edge->type, "CALLS") != 0) {
        return;
    }
    c->total_calls++;
    if (edge->properties_json && strstr(edge->properties_json, "\"strategy\":\"lsp")) {
        c->lsp_strategy_count++;
    }
}

TEST(parallel_python_lsp_override_emits_lsp_strategy_edges) {
    char tmpdir[256];
    snprintf(tmpdir, sizeof(tmpdir), "/tmp/cbm_par_pylsp_XXXXXX");
    if (!cbm_mkdtemp(tmpdir)) {
        FAIL("mkdtemp failed");
    }

    /* Single-file scenario: pins the in-file LSP path where py_lsp
     * registers Greeter from the file's own defs, types `g = Greeter()`
     * as NAMED("…Greeter"), and resolves `g.hello()` to Greeter.hello
     * via attribute lookup. callee_qn matches the gbuf QN directly. The
     * cross-file equivalent is covered by
     * parallel_python_lsp_override_cross_file_emits_lsp_strategy_edges,
     * which exercises the project-prefix fallback in
     * cbm_pipeline_lsp_target_node. */
    char fpath0[512];
    snprintf(fpath0, sizeof(fpath0), "%s/app.py", tmpdir);
    FILE *f = fopen(fpath0, "w");
    if (!f) {
        FAIL("fopen app.py failed");
    }
    fprintf(f, "class Greeter:\n"
               "    def hello(self):\n"
               "        return 'hi'\n"
               "\n"
               "def main():\n"
               "    g = Greeter()\n"
               "    g.hello()\n");
    fclose(f);

    cbm_file_info_t files[1] = {0};
    files[0].path = fpath0;
    files[0].rel_path = (char *)"app.py";
    files[0].language = CBM_LANG_PYTHON;

    cbm_gbuf_t *gbuf = run_parallel("cbm_par_pylsp", tmpdir, files, 1, 1);
    ASSERT_NOT_NULL(gbuf);

    lsp_edge_count_ctx_t c = {0};
    cbm_gbuf_foreach_edge(gbuf, count_lsp_call_edges, &c);

    /* Sanity: extraction produced at least one call edge. */
    ASSERT_GT(c.total_calls, 0);
    /* The parallel pipeline must surface at least one LSP-attributed
     * CALLS edge. This proves the unified cbm_pipeline_find_lsp_resolution
     * (shared with pass_calls.c at floor 0.6) is actually consulted in
     * the parallel pipeline, and that the resulting edge is emitted with
     * the LSP strategy intact rather than overwritten by the registry
     * fallback. */
    ASSERT_GT(c.lsp_strategy_count, 0);

    cbm_gbuf_free(gbuf);

    unlink(fpath0);
    rmdir(tmpdir);
    PASS();
}

/* Cross-file regression for the QN-mismatch bug: py_lsp's per-file mode
 * emits resolved_calls.callee_qn as the raw import-module path (e.g.
 * `greeter.Greeter` from `from greeter import Greeter`) rather than the
 * project-qualified QN the gbuf stores (`<project>.greeter.Greeter`).
 * Before cbm_pipeline_lsp_target_node added the project-prefix fallback,
 * the LSP match succeeded (lsp_overrides counter incremented) but the
 * downstream cbm_gbuf_find_by_qn lookup missed silently, dropping the
 * edge. With the fallback in place, the cross-file `g.hello()` call is
 * attributed to <project>.greeter.Greeter.hello with an lsp_* strategy.
 *
 * Two-file scenario: greeter.py defines Greeter; app.py imports it and
 * calls hello() — same shape as the original failing reproduction. */
TEST(parallel_python_lsp_override_cross_file_emits_lsp_strategy_edges) {
    char tmpdir[256];
    snprintf(tmpdir, sizeof(tmpdir), "/tmp/cbm_par_pylsp_xf_XXXXXX");
    if (!cbm_mkdtemp(tmpdir)) {
        FAIL("mkdtemp failed");
    }

    char gpath[512];
    snprintf(gpath, sizeof(gpath), "%s/greeter.py", tmpdir);
    FILE *gf = fopen(gpath, "w");
    if (!gf) {
        FAIL("fopen greeter.py failed");
    }
    fprintf(gf, "class Greeter:\n"
                "    def hello(self):\n"
                "        return 'hi'\n");
    fclose(gf);

    char apath[512];
    snprintf(apath, sizeof(apath), "%s/app.py", tmpdir);
    FILE *af = fopen(apath, "w");
    if (!af) {
        unlink(gpath);
        rmdir(tmpdir);
        FAIL("fopen app.py failed");
    }
    fprintf(af, "from greeter import Greeter\n"
                "\n"
                "def main():\n"
                "    g = Greeter()\n"
                "    g.hello()\n");
    fclose(af);

    cbm_file_info_t files[2] = {0};
    files[0].path = gpath;
    files[0].rel_path = (char *)"greeter.py";
    files[0].language = CBM_LANG_PYTHON;
    files[1].path = apath;
    files[1].rel_path = (char *)"app.py";
    files[1].language = CBM_LANG_PYTHON;

    cbm_gbuf_t *gbuf = run_parallel("cbm_par_pylsp_xf", tmpdir, files, 2, 2);
    ASSERT_NOT_NULL(gbuf);

    lsp_edge_count_ctx_t c = {0};
    cbm_gbuf_foreach_edge(gbuf, count_lsp_call_edges, &c);

    ASSERT_GT(c.total_calls, 0);
    /* The cross-file LSP override must produce at least one lsp_*
     * CALLS edge. Without the project-prefix fallback in
     * cbm_pipeline_lsp_target_node this assertion would fail because the
     * raw module-path callee_qn doesn't match the project-qualified
     * gbuf node QN. */
    ASSERT_GT(c.lsp_strategy_count, 0);

    cbm_gbuf_free(gbuf);

    unlink(apath);
    unlink(gpath);
    rmdir(tmpdir);
    PASS();
}

/* issue #294: gRPC service-name extraction must (a) preserve the canonical
 * proto service name (FooServiceClient → FooService, not Foo) and (b) only
 * match real stub/client types — ordinary receiver vars must NOT produce
 * phantom __grpc__ Routes. */
TEST(grpc_service_name_preserves_service_suffix_issue294) {
    char svc[256];
    char meth[256];

    /* Generated client class keeps the "Service" part of the name. */
    ASSERT_TRUE(extract_grpc_service_method("pb.NewFooServiceClient.GetBar", svc, sizeof(svc), meth,
                                            sizeof(meth)));
    ASSERT_STR_EQ(svc, "FooService");
    ASSERT_STR_EQ(meth, "GetBar");

    /* Java-style ...ServiceGrpc strips only "Grpc". */
    ASSERT_TRUE(extract_grpc_service_method("CartServiceGrpc.getCart", svc, sizeof(svc), meth,
                                            sizeof(meth)));
    ASSERT_STR_EQ(svc, "CartService");

    /* BlockingStub wins over Stub (longest-suffix-first). */
    ASSERT_TRUE(extract_grpc_service_method("CartServiceBlockingStub.getCart", svc, sizeof(svc),
                                            meth, sizeof(meth)));
    ASSERT_STR_EQ(svc, "CartService");

    /* A resolved QN keeps its project and package path out of the name
     * (upstream 35370fa8); "New" is cut off as a constructor's prefix only. */
    ASSERT_TRUE(extract_grpc_service_method("shop.gen.cartpb.CartServiceClient.GetCart", svc,
                                            sizeof(svc), meth, sizeof(meth)));
    ASSERT_STR_EQ(svc, "CartService");
    ASSERT_TRUE(extract_grpc_service_method("gen.NewsServiceClient.List", svc, sizeof(svc), meth,
                                            sizeof(meth)));
    ASSERT_STR_EQ(svc, "NewsService");
    /* Python's Servicer is the serving side (upstream d96fdba8). */
    ASSERT_FALSE(extract_grpc_service_method("shop.srv.cart.CartServicer._load", svc, sizeof(svc),
                                             meth, sizeof(meth)));
    PASS();
}

TEST(grpc_no_phantom_route_from_plain_var_issue294) {
    char svc[256];
    char meth[256];

    /* Ordinary receiver vars carry no gRPC stub suffix → must NOT match,
     * so no phantom __grpc__provider/... or __grpc__builder/... Route. */
    ASSERT_FALSE(
        extract_grpc_service_method("_provider.GetGroup", svc, sizeof(svc), meth, sizeof(meth)));
    ASSERT_FALSE(extract_grpc_service_method("_builder.AddSomeService", svc, sizeof(svc), meth,
                                             sizeof(meth)));
    ASSERT_FALSE(extract_grpc_service_method("logger.Info", svc, sizeof(svc), meth, sizeof(meth)));
    PASS();
}

/* ── Suite Registration ──────────────────────────────────────────── */

/* #2053 contract for cbm_pipeline_rust_external_target: only a Rust row whose
 * strategy names a registered target, and whose QN lies outside the project
 * prefix, counts as external. The end-to-end probes live in test_pipeline.cpp
 * (pipeline_rust_std_receiver_never_binds_project_method*). */
TEST(parallel_rust_external_target_contract) {
    const char *proj = "proj";
    ASSERT_TRUE(cbm_pipeline_rust_external_target(CBM_LANG_RUST, "lsp_method_dispatch",
                                                  "std.path.Path.join", proj));
    ASSERT_TRUE(cbm_pipeline_rust_external_target(CBM_LANG_RUST, "lsp_deref_dispatch",
                                                  "std.path.Path.join", proj));
    ASSERT_TRUE(cbm_pipeline_rust_external_target(CBM_LANG_RUST, "lsp_constructor",
                                                  "core.sync.atomic.AtomicUsize.new", proj));
    /* A prefix that is not a whole segment is still outside the project. */
    ASSERT_TRUE(
        cbm_pipeline_rust_external_target(CBM_LANG_RUST, "lsp_direct", "projx.helper", proj));
    /* Project-prefixed targets keep the registry fallback. */
    ASSERT_FALSE(cbm_pipeline_rust_external_target(CBM_LANG_RUST, "lsp_method_dispatch",
                                                   "proj.src.lib.EvidenceTier.join", proj));
    /* Synthesized / non-registered strategies are not evidence. */
    ASSERT_FALSE(cbm_pipeline_rust_external_target(CBM_LANG_RUST, "lsp_prelude_trait",
                                                   "std.path.PathBuf.clone", proj));
    ASSERT_FALSE(
        cbm_pipeline_rust_external_target(CBM_LANG_RUST, "lsp_unresolved", "root.join", proj));
    /* Per-language: no other language is affected. */
    ASSERT_FALSE(cbm_pipeline_rust_external_target(CBM_LANG_GO, "lsp_method_dispatch",
                                                   "std.path.Path.join", proj));
    /* Defensive NULL/empty inputs. */
    ASSERT_FALSE(cbm_pipeline_rust_external_target(CBM_LANG_RUST, NULL, "std.x", proj));
    ASSERT_FALSE(cbm_pipeline_rust_external_target(CBM_LANG_RUST, "lsp_direct", "std.x", NULL));
    ASSERT_FALSE(cbm_pipeline_rust_external_target(CBM_LANG_RUST, "lsp_direct", "", proj));
    PASS();
}

TEST(parallel_rust_external_call_path_contract) {
    ASSERT_TRUE(cbm_pipeline_rust_external_call_path(CBM_LANG_RUST, "std::path::absolute"));
    ASSERT_TRUE(cbm_pipeline_rust_external_call_path(CBM_LANG_RUST, "core::fmt::write"));
    ASSERT_TRUE(cbm_pipeline_rust_external_call_path(CBM_LANG_RUST, "alloc::string::String::from"));
    ASSERT_TRUE(cbm_pipeline_rust_external_call_path(CBM_LANG_RUST, "proc_macro::x::y"));
    ASSERT_FALSE(cbm_pipeline_rust_external_call_path(CBM_LANG_RUST, "crate::helper::absolute"));
    ASSERT_FALSE(cbm_pipeline_rust_external_call_path(CBM_LANG_RUST, "self::absolute"));
    ASSERT_FALSE(cbm_pipeline_rust_external_call_path(CBM_LANG_RUST, "super::absolute"));
    ASSERT_FALSE(cbm_pipeline_rust_external_call_path(CBM_LANG_RUST, "myproj::helper::absolute"));
    ASSERT_FALSE(cbm_pipeline_rust_external_call_path(CBM_LANG_RUST, "stdx::absolute"));
    ASSERT_FALSE(cbm_pipeline_rust_external_call_path(CBM_LANG_RUST, "absolute"));
    ASSERT_FALSE(cbm_pipeline_rust_external_call_path(CBM_LANG_RUST, "::absolute"));
    /* One leading `::` means "external crate" (Rust 2018+); more is garbage. */
    ASSERT_TRUE(cbm_pipeline_rust_external_call_path(CBM_LANG_RUST, "::std::path::absolute"));
    ASSERT_TRUE(cbm_pipeline_rust_external_call_path(CBM_LANG_RUST, "::core::fmt::write"));
    ASSERT_FALSE(cbm_pipeline_rust_external_call_path(CBM_LANG_RUST, "::"));
    ASSERT_FALSE(cbm_pipeline_rust_external_call_path(CBM_LANG_RUST, "::::std::x"));
    ASSERT_FALSE(cbm_pipeline_rust_external_call_path(CBM_LANG_RUST, "::crate::helper::absolute"));
    ASSERT_FALSE(cbm_pipeline_rust_external_call_path(CBM_LANG_RUST, ""));
    ASSERT_FALSE(cbm_pipeline_rust_external_call_path(CBM_LANG_GO, "std::path::absolute"));
    ASSERT_FALSE(cbm_pipeline_rust_external_call_path(CBM_LANG_RUST, NULL));
    PASS();
}

SUITE(parallel) {
    RUN_TEST(parallel_wide_definition_keeps_fp_sp_bt_f14);
    RUN_TEST(parallel_rust_external_target_contract);
    RUN_TEST(parallel_rust_external_call_path_contract);
    RUN_TEST(grpc_service_name_preserves_service_suffix_issue294);
    RUN_TEST(grpc_no_phantom_route_from_plain_var_issue294);
    /* Graph buffer merge/shared-ID tests */
    RUN_TEST(gbuf_shared_ids_unique);
    RUN_TEST(gbuf_merge_nodes);
    RUN_TEST(gbuf_merge_edges);
    RUN_TEST(gbuf_merge_empty_src);
    RUN_TEST(gbuf_merge_src_free_safe);
    RUN_TEST(gbuf_next_id_accessors);
    RUN_TEST(gbuf_raise_next_id_never_lowers);
#ifdef CBM_ENABLE_TEST_SEAMS
    RUN_TEST(parallel_full_index_keeps_edge_ids_unique);
#endif

    /* Parallel pipeline parity tests */
    RUN_TEST(parallel_node_count);
    RUN_TEST(parallel_python_lsp_override_emits_lsp_strategy_edges);
    RUN_TEST(parallel_python_lsp_override_cross_file_emits_lsp_strategy_edges);
    RUN_TEST(parallel_calls_parity);
    RUN_TEST(parallel_defines_parity);
    RUN_TEST(parallel_defines_method_parity);
    RUN_TEST(parallel_imports_parity);
    RUN_TEST(parallel_usage_parity);
    RUN_TEST(parallel_inherits_parity);
    RUN_TEST(parallel_implements_parity);
    RUN_TEST(parallel_total_edges);
    RUN_TEST(parallel_empty_files);

    /* Cleanup shared state */
    parity_teardown();
}
