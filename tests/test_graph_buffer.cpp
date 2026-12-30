/*
 * test_graph_buffer.c — Tests for in-memory graph buffer.
 *
 * RED phase: Tests define expected behavior for node/edge insertion,
 * lookup, dedup, delete, and dump to SQLite.
 */
#include "test_framework.h"
#include "graph_buffer/graph_buffer.h"
#include "store/store.h"
#include "../src/foundation/compat.h"
#include "foundation/compat_fs.h"
#include "foundation/log.h"
#include <stdio.h>
#include <string.h>

#include <atomic>
#include <string>
#include <algorithm>
#include <vector>

/* ── Node operations ───────────────────────────────────────────── */

TEST(gbuf_create_free) {
    cbm_gbuf_t *gb = cbm_gbuf_new("test-proj", "/tmp/repo");
    ASSERT_NOT_NULL(gb);
    ASSERT_EQ(cbm_gbuf_node_count(gb), 0);
    ASSERT_EQ(cbm_gbuf_edge_count(gb), 0);
    cbm_gbuf_free(gb);
    PASS();
}

TEST(gbuf_free_null) {
    cbm_gbuf_free(NULL); /* should not crash */
    PASS();
}

TEST(gbuf_upsert_node) {
    cbm_gbuf_t *gb = cbm_gbuf_new("test", "/tmp");
    int64_t id = cbm_gbuf_upsert_node(gb, "Function", "main", "pkg.main", "main.go", 1, 10, "{}");
    ASSERT_GT(id, 0);
    ASSERT_EQ(cbm_gbuf_node_count(gb), 1);

    const cbm_gbuf_node_t *n = cbm_gbuf_find_by_qn(gb, "pkg.main");
    ASSERT_NOT_NULL(n);
    ASSERT_STR_EQ(n->label, "Function");
    ASSERT_STR_EQ(n->name, "main");
    ASSERT_STR_EQ(n->qualified_name, "pkg.main");
    ASSERT_STR_EQ(n->file_path, "main.go");
    ASSERT_EQ(n->start_line, 1);
    ASSERT_EQ(n->end_line, 10);
    ASSERT_EQ(n->id, id);

    cbm_gbuf_free(gb);
    PASS();
}

TEST(gbuf_upsert_updates) {
    cbm_gbuf_t *gb = cbm_gbuf_new("test", "/tmp");
    int64_t id1 = cbm_gbuf_upsert_node(gb, "Function", "main", "pkg.main", "main.go", 1, 10, "{}");
    /* Upsert same QN with different fields */
    int64_t id2 = cbm_gbuf_upsert_node(gb, "Method", "main", "pkg.main", "main.go", 5, 20,
                                       "{\"key\":\"val\"}");
    ASSERT_EQ(id1, id2);                   /* same temp ID */
    ASSERT_EQ(cbm_gbuf_node_count(gb), 1); /* still one node */

    const cbm_gbuf_node_t *n = cbm_gbuf_find_by_qn(gb, "pkg.main");
    ASSERT_NOT_NULL(n);
    ASSERT_STR_EQ(n->label, "Method"); /* updated */
    ASSERT_EQ(n->end_line, 20);        /* updated */

    cbm_gbuf_free(gb);
    PASS();
}

TEST(gbuf_find_by_id) {
    cbm_gbuf_t *gb = cbm_gbuf_new("test", "/tmp");
    int64_t id = cbm_gbuf_upsert_node(gb, "Function", "foo", "pkg.foo", "foo.go", 1, 5, "{}");

    const cbm_gbuf_node_t *n = cbm_gbuf_find_by_id(gb, id);
    ASSERT_NOT_NULL(n);
    ASSERT_STR_EQ(n->name, "foo");

    /* Not found */
    ASSERT_NULL(cbm_gbuf_find_by_id(gb, 999));

    cbm_gbuf_free(gb);
    PASS();
}

TEST(gbuf_find_by_label) {
    cbm_gbuf_t *gb = cbm_gbuf_new("test", "/tmp");
    cbm_gbuf_upsert_node(gb, "Function", "foo", "pkg.foo", "f.go", 1, 5, "{}");
    cbm_gbuf_upsert_node(gb, "Function", "bar", "pkg.bar", "f.go", 6, 10, "{}");
    cbm_gbuf_upsert_node(gb, "Class", "Baz", "pkg.Baz", "f.go", 11, 20, "{}");

    const cbm_gbuf_node_t **nodes = NULL;
    int count = 0;
    int rc = cbm_gbuf_find_by_label(gb, "Function", &nodes, &count);
    ASSERT_EQ(rc, 0);
    ASSERT_EQ(count, 2);

    rc = cbm_gbuf_find_by_label(gb, "Class", &nodes, &count);
    ASSERT_EQ(rc, 0);
    ASSERT_EQ(count, 1);

    rc = cbm_gbuf_find_by_label(gb, "Module", &nodes, &count);
    ASSERT_EQ(rc, 0);
    ASSERT_EQ(count, 0);

    cbm_gbuf_free(gb);
    PASS();
}

TEST(gbuf_find_by_name) {
    cbm_gbuf_t *gb = cbm_gbuf_new("test", "/tmp");
    cbm_gbuf_upsert_node(gb, "Function", "main", "a.main", "a.go", 1, 5, "{}");
    cbm_gbuf_upsert_node(gb, "Function", "main", "b.main", "b.go", 1, 5, "{}");

    const cbm_gbuf_node_t **nodes = NULL;
    int count = 0;
    int rc = cbm_gbuf_find_by_name(gb, "main", &nodes, &count);
    ASSERT_EQ(rc, 0);
    ASSERT_EQ(count, 2);

    cbm_gbuf_free(gb);
    PASS();
}

TEST(gbuf_delete_by_label) {
    cbm_gbuf_t *gb = cbm_gbuf_new("test", "/tmp");
    int64_t f1 = cbm_gbuf_upsert_node(gb, "Function", "foo", "pkg.foo", "f.go", 1, 5, "{}");
    int64_t f2 = cbm_gbuf_upsert_node(gb, "Function", "bar", "pkg.bar", "f.go", 6, 10, "{}");
    cbm_gbuf_upsert_node(gb, "Class", "Baz", "pkg.Baz", "f.go", 11, 20, "{}");

    /* Add edge between functions */
    cbm_gbuf_insert_edge(gb, f1, f2, "CALLS", "{}");
    ASSERT_EQ(cbm_gbuf_edge_count(gb), 1);

    /* Delete all functions — should cascade-delete the CALLS edge */
    cbm_gbuf_delete_by_label(gb, "Function");
    ASSERT_EQ(cbm_gbuf_node_count(gb), 1); /* only Class remains */
    ASSERT_EQ(cbm_gbuf_edge_count(gb), 0); /* edge cascade-deleted */

    ASSERT_NULL(cbm_gbuf_find_by_qn(gb, "pkg.foo"));
    ASSERT_NULL(cbm_gbuf_find_by_qn(gb, "pkg.bar"));
    ASSERT_NOT_NULL(cbm_gbuf_find_by_qn(gb, "pkg.Baz"));

    cbm_gbuf_free(gb);
    PASS();
}

/* ── Edge operations ───────────────────────────────────────────── */

TEST(gbuf_insert_edge) {
    cbm_gbuf_t *gb = cbm_gbuf_new("test", "/tmp");
    int64_t n1 = cbm_gbuf_upsert_node(gb, "Function", "a", "pkg.a", "f.go", 1, 5, "{}");
    int64_t n2 = cbm_gbuf_upsert_node(gb, "Function", "b", "pkg.b", "f.go", 6, 10, "{}");

    int64_t eid = cbm_gbuf_insert_edge(gb, n1, n2, "CALLS", "{}");
    ASSERT_GT(eid, 0);
    ASSERT_EQ(cbm_gbuf_edge_count(gb), 1);

    cbm_gbuf_free(gb);
    PASS();
}

#ifdef CBM_ENABLE_TEST_SEAMS
TEST(gbuf_edge_append_oom_is_not_success) {
    cbm_gbuf_t *gb = cbm_gbuf_new("test", "/tmp");
    ASSERT_NOT_NULL(gb);
    int64_t source = cbm_gbuf_upsert_node(gb, "Function", "a", "pkg.a", "f.go", 1, 5, "{}");
    int64_t target = cbm_gbuf_upsert_node(gb, "Function", "b", "pkg.b", "f.go", 6, 10, "{}");
    ASSERT_GT(source, 0);
    ASSERT_GT(target, 0);
    ASSERT_EQ(cbm_gbuf_edge_count(gb), 0);

    /* The first edge insertion must append to the primary edge array before
     * registering any secondary edge index; make that append fail. */
    cbm_gbuf_fail_next_edge_append_for_testing();
    int64_t failed = cbm_gbuf_insert_edge(gb, source, target, "CALLS", "{}");
    bool injected = cbm_gbuf_reset_edge_append_failure_for_testing();
    int after_failure = cbm_gbuf_edge_count(gb);
    const cbm_gbuf_edge_t **found = NULL;
    int found_count = -1;
    cbm_gbuf_find_edges_by_source_type(gb, source, "CALLS", &found, &found_count);

    /* A failed append must not leave a dedup entry that makes retry appear to
     * succeed while the array used by dump still contains no edge. */
    int64_t retry = cbm_gbuf_insert_edge(gb, source, target, "CALLS", "{}");
    int after_retry = cbm_gbuf_edge_count(gb);
    cbm_gbuf_free(gb);

    ASSERT(injected);
    ASSERT_EQ(failed, 0);
    ASSERT_EQ(after_failure, 0);
    ASSERT_EQ(found_count, 0);
    ASSERT_GT(retry, 0);
    ASSERT_EQ(after_retry, 1);
    PASS();
}
#endif

TEST(gbuf_edge_dedup) {
    cbm_gbuf_t *gb = cbm_gbuf_new("test", "/tmp");
    int64_t n1 = cbm_gbuf_upsert_node(gb, "Function", "a", "pkg.a", "f.go", 1, 5, "{}");
    int64_t n2 = cbm_gbuf_upsert_node(gb, "Function", "b", "pkg.b", "f.go", 6, 10, "{}");

    int64_t eid1 = cbm_gbuf_insert_edge(gb, n1, n2, "CALLS", "{}");
    int64_t eid2 = cbm_gbuf_insert_edge(gb, n1, n2, "CALLS", "{\"weight\":5}");
    ASSERT_EQ(eid1, eid2); /* same edge, deduped */
    ASSERT_EQ(cbm_gbuf_edge_count(gb), 1);

    /* Different type = different edge */
    int64_t eid3 = cbm_gbuf_insert_edge(gb, n1, n2, "IMPORTS", "{}");
    ASSERT_NEQ(eid1, eid3);
    ASSERT_EQ(cbm_gbuf_edge_count(gb), 2);

    cbm_gbuf_free(gb);
    PASS();
}

/* Properties on a deduped edge must not depend on arrival order.
 *
 * confidence/strategy/via are not part of the edge key, and the same logical
 * CALLS edge is legitimately minted by two strategies (LSP resolution and
 * registry-textual matching) carrying different values. Per-worker edge buffers
 * merge in worker-slot order, so an arrival-order-dependent merge makes the
 * stored attributes a function of thread scheduling. Insert the same pair of
 * blobs in both orders; the stored properties must match. */
TEST(gbuf_edge_props_merge_is_order_independent) {
    const char *lsp = "{\"callee\":\"f\",\"confidence\":0.95,\"strategy\":\"lsp\"}";
    const char *txt = "{\"callee\":\"f\",\"confidence\":0.40,\"strategy\":\"registry\"}";

    cbm_gbuf_t *fwd = cbm_gbuf_new("test", "/tmp");
    int64_t a1 = cbm_gbuf_upsert_node(fwd, "Function", "a", "pkg.a", "f.go", 1, 5, "{}");
    int64_t b1 = cbm_gbuf_upsert_node(fwd, "Function", "b", "pkg.b", "f.go", 6, 10, "{}");
    cbm_gbuf_insert_edge(fwd, a1, b1, "CALLS", lsp);
    cbm_gbuf_insert_edge(fwd, a1, b1, "CALLS", txt);

    cbm_gbuf_t *rev = cbm_gbuf_new("test", "/tmp");
    int64_t a2 = cbm_gbuf_upsert_node(rev, "Function", "a", "pkg.a", "f.go", 1, 5, "{}");
    int64_t b2 = cbm_gbuf_upsert_node(rev, "Function", "b", "pkg.b", "f.go", 6, 10, "{}");
    cbm_gbuf_insert_edge(rev, a2, b2, "CALLS", txt);
    cbm_gbuf_insert_edge(rev, a2, b2, "CALLS", lsp);

    const cbm_gbuf_edge_t **fe = NULL;
    const cbm_gbuf_edge_t **re = NULL;
    int fc = 0;
    int rc = 0;
    cbm_gbuf_find_edges_by_type(fwd, "CALLS", &fe, &fc);
    cbm_gbuf_find_edges_by_type(rev, "CALLS", &re, &rc);
    ASSERT_EQ(fc, 1);
    ASSERT_EQ(rc, 1);
    ASSERT_STR_EQ(fe[0]->properties_json, re[0]->properties_json);

    cbm_gbuf_free(fwd);
    cbm_gbuf_free(rev);
    PASS();
}

/* The order-independent winner is also the semantically right one: a
 * higher-confidence discovery outranks a lower-confidence one regardless of
 * which arrived first. */
TEST(gbuf_edge_props_merge_prefers_higher_confidence) {
    const char *lsp = "{\"callee\":\"f\",\"confidence\":0.95,\"strategy\":\"lsp\"}";
    const char *txt = "{\"callee\":\"f\",\"confidence\":0.40,\"strategy\":\"registry\"}";

    cbm_gbuf_t *gb = cbm_gbuf_new("test", "/tmp");
    int64_t a = cbm_gbuf_upsert_node(gb, "Function", "a", "pkg.a", "f.go", 1, 5, "{}");
    int64_t b = cbm_gbuf_upsert_node(gb, "Function", "b", "pkg.b", "f.go", 6, 10, "{}");
    cbm_gbuf_insert_edge(gb, a, b, "CALLS", lsp);
    cbm_gbuf_insert_edge(gb, a, b, "CALLS", txt); /* lower confidence, arrives last */

    const cbm_gbuf_edge_t **edges = NULL;
    int count = 0;
    cbm_gbuf_find_edges_by_type(gb, "CALLS", &edges, &count);
    ASSERT_EQ(count, 1);
    ASSERT_TRUE(strstr(edges[0]->properties_json, "\"strategy\":\"lsp\"") != NULL);

    cbm_gbuf_free(gb);
    PASS();
}

/* A confidence the code cannot read is not evidence of anything, so it must
 * not outrank an edge that simply carries no confidence at all.
 *
 * edge_props_confidence answers -1 for "absent" so that any real confidence
 * beats it. strtod answers 0.0 for text it cannot read, so an unreadable
 * value used to come back as a real confidence of zero -- which beats -1 and
 * displaced the stored blob. */
TEST(gbuf_edge_props_unreadable_confidence_does_not_displace_absent) {
    const char *no_conf = "{\"callee\":\"f\",\"strategy\":\"lsp\"}";
    const char *bad_conf = "{\"callee\":\"f\",\"confidence\":null,\"strategy\":\"registry\"}";

    cbm_gbuf_t *gb = cbm_gbuf_new("test", "/tmp");
    int64_t a = cbm_gbuf_upsert_node(gb, "Function", "a", "pkg.a", "f.go", 1, 5, "{}");
    int64_t b = cbm_gbuf_upsert_node(gb, "Function", "b", "pkg.b", "f.go", 6, 10, "{}");
    cbm_gbuf_insert_edge(gb, a, b, "CALLS", no_conf);
    cbm_gbuf_insert_edge(gb, a, b, "CALLS", bad_conf); /* unreadable, arrives last */

    const cbm_gbuf_edge_t **edges = NULL;
    int count = 0;
    cbm_gbuf_find_edges_by_type(gb, "CALLS", &edges, &count);
    ASSERT_EQ(count, 1);
    ASSERT_TRUE(strstr(edges[0]->properties_json, "\"strategy\":\"lsp\"") != NULL);

    cbm_gbuf_free(gb);
    PASS();
}

/* Repeat call sites of one callee collapse into one CALLS edge, and the kept
 * blob carries that site's "line" and "args". On equal confidence the
 * earliest call site must win, whatever the arrival order and whichever blob
 * layout wrote it: the sequential pass (pass_calls.c calls_emit_edge) puts
 * "line" before "args", the parallel pass (cbm_pipeline_close_call_props)
 * after. A plain string compare kept "line":20 over "line":10 in the first
 * layout and the call with the greater args in the second. */
TEST(gbuf_calls_edge_keeps_earliest_call_site) {
    const char *seq_10 = "{\"callee\":\"Helper\",\"confidence\":0.95,\"strategy\":\"same_module\","
                         "\"candidates\":1,\"line\":10,\"args\":[{\"i\":0,\"e\":\"a\"}]}";
    const char *seq_20 = "{\"callee\":\"Helper\",\"confidence\":0.95,\"strategy\":\"same_module\","
                         "\"candidates\":1,\"line\":20,\"args\":[{\"i\":0,\"e\":\"b\"}]}";
    const char *par_10 = "{\"callee\":\"Helper\",\"confidence\":0.95,\"strategy\":\"same_module\","
                         "\"candidates\":1,\"args\":[{\"i\":0,\"e\":\"a\"}],\"line\":10}";
    const char *par_20 = "{\"callee\":\"Helper\",\"confidence\":0.95,\"strategy\":\"same_module\","
                         "\"candidates\":1,\"args\":[{\"i\":0,\"e\":\"b\"}],\"line\":20}";
    const char *pairs[][2] = {{seq_10, seq_20}, {seq_20, seq_10}, {par_10, par_20}, {par_20, par_10}};
    const char *want[] = {seq_10, seq_10, par_10, par_10};

    for (int i = 0; i < 4; i++) {
        cbm_gbuf_t *gb = cbm_gbuf_new("test", "/tmp");
        int64_t a = cbm_gbuf_upsert_node(gb, "Function", "Main", "pkg.Main", "f.go", 1, 30, "{}");
        int64_t b = cbm_gbuf_upsert_node(gb, "Function", "Helper", "pkg.Helper", "f.go", 31, 35,
                                         "{}");
        cbm_gbuf_insert_edge(gb, a, b, "CALLS", pairs[i][0]);
        cbm_gbuf_insert_edge(gb, a, b, "CALLS", pairs[i][1]);

        const cbm_gbuf_edge_t **edges = NULL;
        int count = 0;
        cbm_gbuf_find_edges_by_type(gb, "CALLS", &edges, &count);
        ASSERT_EQ(count, 1);
        /* the winner's own keys, then the lines of both sites */
        std::string expected(want[i], strlen(want[i]) - 1);
        expected += ",\"call_lines\":[10,20]}";
        ASSERT_STR_EQ(edges[0]->properties_json, expected.c_str());
        cbm_gbuf_free(gb);
    }
    PASS();
}

/* A higher confidence still outranks an earlier line. */
TEST(gbuf_calls_edge_confidence_outranks_line) {
    const char *early = "{\"callee\":\"f\",\"confidence\":0.40,\"strategy\":\"registry\",\"line\":3}";
    const char *late = "{\"callee\":\"f\",\"confidence\":0.95,\"strategy\":\"lsp\",\"line\":40}";

    cbm_gbuf_t *gb = cbm_gbuf_new("test", "/tmp");
    int64_t a = cbm_gbuf_upsert_node(gb, "Function", "a", "pkg.a", "f.go", 1, 50, "{}");
    int64_t b = cbm_gbuf_upsert_node(gb, "Function", "b", "pkg.b", "f.go", 51, 60, "{}");
    cbm_gbuf_insert_edge(gb, a, b, "CALLS", late);
    cbm_gbuf_insert_edge(gb, a, b, "CALLS", early);

    const cbm_gbuf_edge_t **edges = NULL;
    int count = 0;
    cbm_gbuf_find_edges_by_type(gb, "CALLS", &edges, &count);
    ASSERT_EQ(count, 1);
    ASSERT_TRUE(strstr(edges[0]->properties_json, "\"strategy\":\"lsp\"") != NULL);
    ASSERT_TRUE(strstr(edges[0]->properties_json, "\"line\":40") != NULL);

    cbm_gbuf_free(gb);
    PASS();
}

/* An empty incoming blob must never displace real stored properties. */
TEST(gbuf_edge_props_merge_keeps_existing_on_empty) {
    const char *lsp = "{\"callee\":\"f\",\"confidence\":0.95,\"strategy\":\"lsp\"}";

    cbm_gbuf_t *gb = cbm_gbuf_new("test", "/tmp");
    int64_t a = cbm_gbuf_upsert_node(gb, "Function", "a", "pkg.a", "f.go", 1, 5, "{}");
    int64_t b = cbm_gbuf_upsert_node(gb, "Function", "b", "pkg.b", "f.go", 6, 10, "{}");
    cbm_gbuf_insert_edge(gb, a, b, "CALLS", lsp);
    cbm_gbuf_insert_edge(gb, a, b, "CALLS", "{}");

    const cbm_gbuf_edge_t **edges = NULL;
    int count = 0;
    cbm_gbuf_find_edges_by_type(gb, "CALLS", &edges, &count);
    ASSERT_EQ(count, 1);
    ASSERT_TRUE(strstr(edges[0]->properties_json, "\"strategy\":\"lsp\"") != NULL);

    cbm_gbuf_free(gb);
    PASS();
}

TEST(gbuf_call_lines_survive_order_and_worker_merge) {
    const char *props[] = {
        "{\"confidence\":0.95,\"strategy\":\"lsp\",\"line\":3}",
        "{\"confidence\":0.75,\"strategy\":\"unique_name\",\"line\":4}",
        "{\"confidence\":0.95,\"strategy\":\"lsp\",\"line\":8}",
    };
    int order[] = {0, 1, 2};
    std::string expected;
    do {
        for (bool partitioned : {false, true}) {
            cbm_gbuf_t *gb = cbm_gbuf_new("test", "/tmp");
            int64_t a = cbm_gbuf_upsert_node(gb, "Function", "a", "a", "a.c", 1, 9, "{}");
            int64_t b = cbm_gbuf_upsert_node(gb, "Function", "b", "b", "a.c", 10, 11, "{}");
            cbm_gbuf_insert_edge(gb, a, b, "CALLS", props[order[0]]);
            if (partitioned) {
                cbm_gbuf_t *worker = cbm_gbuf_new("test", "/tmp");
                int64_t wa = cbm_gbuf_upsert_node(worker, "Function", "a", "a", "a.c", 1, 9, "{}");
                int64_t wb = cbm_gbuf_upsert_node(worker, "Function", "b", "b", "a.c", 10, 11, "{}");
                cbm_gbuf_insert_edge(worker, wa, wb, "CALLS", props[order[1]]);
                cbm_gbuf_insert_edge(worker, wa, wb, "CALLS", props[order[2]]);
                cbm_gbuf_merge(gb, worker);
                cbm_gbuf_free(worker);
            } else {
                cbm_gbuf_insert_edge(gb, a, b, "CALLS", props[order[1]]);
                cbm_gbuf_insert_edge(gb, a, b, "CALLS", props[order[2]]);
            }
            cbm_gbuf_insert_edge(gb, a, b, "CALLS", props[order[0]]);
            cbm_gbuf_insert_edge(gb, a, b, "CALLS", "{}");
            const cbm_gbuf_edge_t **edges = nullptr;
            int count = 0;
            cbm_gbuf_find_edges_by_type(gb, "CALLS", &edges, &count);
            ASSERT_EQ(count, 1);
            ASSERT_NOT_NULL(strstr(edges[0]->properties_json, "\"call_lines\":[3,4,8]"));
            ASSERT_NOT_NULL(strstr(edges[0]->properties_json, "\"strategy\":\"lsp\""));
            ASSERT_NOT_NULL(strstr(edges[0]->properties_json, "\"line\":3"));
            if (expected.empty()) {
                expected = edges[0]->properties_json;
            }
            ASSERT_STR_EQ(expected.c_str(), edges[0]->properties_json);
            cbm_gbuf_free(gb);
        }
    } while (std::next_permutation(order, order + 3));
    PASS();
}

TEST(gbuf_call_lines_keep_site_when_metadata_has_no_line) {
    cbm_gbuf_t *gb = cbm_gbuf_new("test", "/tmp");
    cbm_gbuf_insert_edge(gb, 1, 2, "CALLS", "{\"confidence\":0.75,\"line\":3}");
    cbm_gbuf_insert_edge(gb, 1, 2, "CALLS", "{\"confidence\":0.95}");
    cbm_gbuf_insert_edge(gb, 1, 2, "CALLS",
                         "{\"call_lines\":[0,-1,3,3,4,4.5,\"5\",2147483648]}");
    const cbm_gbuf_edge_t **edges = nullptr;
    int count = 0;
    cbm_gbuf_find_edges_by_type(gb, "CALLS", &edges, &count);
    ASSERT_EQ(count, 1);
    ASSERT_NOT_NULL(strstr(edges[0]->properties_json, "\"call_lines\":[3,4]"));
    ASSERT_NOT_NULL(strstr(edges[0]->properties_json, "\"confidence\":0.95"));
    cbm_gbuf_free(gb);
    PASS();
}

TEST(gbuf_find_edges_by_source_type) {
    cbm_gbuf_t *gb = cbm_gbuf_new("test", "/tmp");
    int64_t a = cbm_gbuf_upsert_node(gb, "Function", "a", "pkg.a", "f.go", 1, 5, "{}");
    int64_t b = cbm_gbuf_upsert_node(gb, "Function", "b", "pkg.b", "f.go", 6, 10, "{}");
    int64_t c = cbm_gbuf_upsert_node(gb, "Function", "c", "pkg.c", "f.go", 11, 15, "{}");

    cbm_gbuf_insert_edge(gb, a, b, "CALLS", "{}");
    cbm_gbuf_insert_edge(gb, a, c, "CALLS", "{}");
    cbm_gbuf_insert_edge(gb, a, b, "IMPORTS", "{}");

    const cbm_gbuf_edge_t **edges = NULL;
    int count = 0;
    cbm_gbuf_find_edges_by_source_type(gb, a, "CALLS", &edges, &count);
    ASSERT_EQ(count, 2);

    cbm_gbuf_find_edges_by_source_type(gb, a, "IMPORTS", &edges, &count);
    ASSERT_EQ(count, 1);

    cbm_gbuf_find_edges_by_source_type(gb, b, "CALLS", &edges, &count);
    ASSERT_EQ(count, 0);

    cbm_gbuf_free(gb);
    PASS();
}

TEST(gbuf_find_edges_by_target_type) {
    cbm_gbuf_t *gb = cbm_gbuf_new("test", "/tmp");
    int64_t a = cbm_gbuf_upsert_node(gb, "Function", "a", "pkg.a", "f.go", 1, 5, "{}");
    int64_t b = cbm_gbuf_upsert_node(gb, "Function", "b", "pkg.b", "f.go", 6, 10, "{}");

    cbm_gbuf_insert_edge(gb, a, b, "CALLS", "{}");

    const cbm_gbuf_edge_t **edges = NULL;
    int count = 0;
    cbm_gbuf_find_edges_by_target_type(gb, b, "CALLS", &edges, &count);
    ASSERT_EQ(count, 1);

    cbm_gbuf_find_edges_by_target_type(gb, a, "CALLS", &edges, &count);
    ASSERT_EQ(count, 0);

    cbm_gbuf_free(gb);
    PASS();
}

TEST(gbuf_find_edges_by_type) {
    cbm_gbuf_t *gb = cbm_gbuf_new("test", "/tmp");
    int64_t a = cbm_gbuf_upsert_node(gb, "Function", "a", "pkg.a", "f.go", 1, 5, "{}");
    int64_t b = cbm_gbuf_upsert_node(gb, "Function", "b", "pkg.b", "f.go", 6, 10, "{}");

    cbm_gbuf_insert_edge(gb, a, b, "CALLS", "{}");
    cbm_gbuf_insert_edge(gb, b, a, "CALLS", "{}");

    const cbm_gbuf_edge_t **edges = NULL;
    int count = 0;
    cbm_gbuf_find_edges_by_type(gb, "CALLS", &edges, &count);
    ASSERT_EQ(count, 2);

    cbm_gbuf_find_edges_by_type(gb, "IMPORTS", &edges, &count);
    ASSERT_EQ(count, 0);

    cbm_gbuf_free(gb);
    PASS();
}

TEST(gbuf_delete_edges_by_type) {
    cbm_gbuf_t *gb = cbm_gbuf_new("test", "/tmp");
    int64_t a = cbm_gbuf_upsert_node(gb, "Function", "a", "pkg.a", "f.go", 1, 5, "{}");
    int64_t b = cbm_gbuf_upsert_node(gb, "Function", "b", "pkg.b", "f.go", 6, 10, "{}");

    cbm_gbuf_insert_edge(gb, a, b, "CALLS", "{}");
    cbm_gbuf_insert_edge(gb, a, b, "IMPORTS", "{}");
    ASSERT_EQ(cbm_gbuf_edge_count(gb), 2);

    cbm_gbuf_delete_edges_by_type(gb, "CALLS");
    ASSERT_EQ(cbm_gbuf_edge_count(gb), 1);
    ASSERT_EQ(cbm_gbuf_edge_count_by_type(gb, "CALLS"), 0);
    ASSERT_EQ(cbm_gbuf_edge_count_by_type(gb, "IMPORTS"), 1);

    cbm_gbuf_free(gb);
    PASS();
}

TEST(gbuf_edge_count_by_type) {
    cbm_gbuf_t *gb = cbm_gbuf_new("test", "/tmp");
    int64_t a = cbm_gbuf_upsert_node(gb, "Function", "a", "pkg.a", "f.go", 1, 5, "{}");
    int64_t b = cbm_gbuf_upsert_node(gb, "Function", "b", "pkg.b", "f.go", 6, 10, "{}");
    int64_t c = cbm_gbuf_upsert_node(gb, "Function", "c", "pkg.c", "f.go", 11, 15, "{}");

    cbm_gbuf_insert_edge(gb, a, b, "CALLS", "{}");
    cbm_gbuf_insert_edge(gb, a, c, "CALLS", "{}");
    cbm_gbuf_insert_edge(gb, b, c, "IMPORTS", "{}");

    ASSERT_EQ(cbm_gbuf_edge_count_by_type(gb, "CALLS"), 2);
    ASSERT_EQ(cbm_gbuf_edge_count_by_type(gb, "IMPORTS"), 1);
    ASSERT_EQ(cbm_gbuf_edge_count_by_type(gb, "HTTP_CALLS"), 0);

    cbm_gbuf_free(gb);
    PASS();
}

/* ── Dump to SQLite ────────────────────────────────────────────── */

TEST(gbuf_dump_empty) {
    cbm_gbuf_t *gb = cbm_gbuf_new("test", "/tmp");

    /* Dump empty buffer should succeed */
    int rc = cbm_gbuf_flush_to_store(gb, NULL);
    /* NULL store should be handled gracefully — we just skip */
    (void)rc;

    cbm_gbuf_free(gb);
    PASS();
}

TEST(gbuf_flush_to_store) {
    /* Create a buffer with some data */
    cbm_gbuf_t *gb = cbm_gbuf_new("test-proj", "/tmp/repo");
    int64_t n1 = cbm_gbuf_upsert_node(gb, "Function", "main", "test-proj::main.go::main", "main.go",
                                      1, 10, "{}");
    int64_t n2 = cbm_gbuf_upsert_node(gb, "Function", "helper", "test-proj::helper.go::helper",
                                      "helper.go", 1, 5, "{}");
    cbm_gbuf_insert_edge(gb, n1, n2, "CALLS", "{}");

    /* Open an in-memory store and flush */
    cbm_store_t *store = cbm_store_open_memory();
    ASSERT_NOT_NULL(store);

    int rc = cbm_gbuf_flush_to_store(gb, store);
    ASSERT_EQ(rc, 0);

    /* Verify data landed in store */
    int node_count = cbm_store_count_nodes(store, "test-proj");
    ASSERT_EQ(node_count, 2);

    int edge_count = cbm_store_count_edges(store, "test-proj");
    ASSERT_EQ(edge_count, 1);

    cbm_store_close(store);
    cbm_gbuf_free(gb);
    PASS();
}

TEST(gbuf_many_nodes) {
    cbm_gbuf_t *gb = cbm_gbuf_new("test", "/tmp");

    /* Insert 1000 nodes */
    for (int i = 0; i < 1000; i++) {
        char name[32], qn[64];
        snprintf(name, sizeof(name), "func_%d", i);
        snprintf(qn, sizeof(qn), "pkg.func_%d", i);
        int64_t id = cbm_gbuf_upsert_node(gb, "Function", name, qn, "f.go", i, i + 5, "{}");
        ASSERT_GT(id, 0);
    }
    ASSERT_EQ(cbm_gbuf_node_count(gb), 1000);

    /* Verify lookup */
    const cbm_gbuf_node_t *n = cbm_gbuf_find_by_qn(gb, "pkg.func_500");
    ASSERT_NOT_NULL(n);
    ASSERT_STR_EQ(n->name, "func_500");

    cbm_gbuf_free(gb);
    PASS();
}

/* ── Node edge cases ───────────────────────────────────────────── */

TEST(gbuf_upsert_null_qn) {
    cbm_gbuf_t *gb = cbm_gbuf_new("test", "/tmp");
    /* NULL qualified_name → returns 0 (error), no node inserted */
    int64_t id = cbm_gbuf_upsert_node(gb, "Function", "foo", NULL, "f.go", 1, 5, "{}");
    ASSERT_EQ(id, 0);
    ASSERT_EQ(cbm_gbuf_node_count(gb), 0);
    cbm_gbuf_free(gb);
    PASS();
}

TEST(gbuf_upsert_empty_qn) {
    cbm_gbuf_t *gb = cbm_gbuf_new("test", "/tmp");
    /* Empty string QN is valid — it's a non-NULL key */
    int64_t id = cbm_gbuf_upsert_node(gb, "Function", "anon", "", "f.go", 1, 5, "{}");
    ASSERT_GT(id, 0);
    ASSERT_EQ(cbm_gbuf_node_count(gb), 1);

    const cbm_gbuf_node_t *n = cbm_gbuf_find_by_qn(gb, "");
    ASSERT_NOT_NULL(n);
    ASSERT_STR_EQ(n->qualified_name, "");

    cbm_gbuf_free(gb);
    PASS();
}

TEST(gbuf_upsert_same_qn_updates_all_fields) {
    cbm_gbuf_t *gb = cbm_gbuf_new("test", "/tmp");
    int64_t id1 = cbm_gbuf_upsert_node(gb, "Function", "old_name", "pkg.fn", "old.go", 1, 10,
                                       "{\"k\":\"v1\"}");
    int64_t id2 = cbm_gbuf_upsert_node(gb, "Method", "new_name", "pkg.fn", "new.go", 20, 30,
                                       "{\"k\":\"v2\"}");
    ASSERT_EQ(id1, id2);
    ASSERT_EQ(cbm_gbuf_node_count(gb), 1);

    const cbm_gbuf_node_t *n = cbm_gbuf_find_by_qn(gb, "pkg.fn");
    ASSERT_NOT_NULL(n);
    ASSERT_STR_EQ(n->label, "Method");
    ASSERT_STR_EQ(n->name, "new_name");
    ASSERT_STR_EQ(n->file_path, "new.go");
    ASSERT_EQ(n->start_line, 20);
    ASSERT_EQ(n->end_line, 30);
    ASSERT_STR_EQ(n->properties_json, "{\"k\":\"v2\"}");

    cbm_gbuf_free(gb);
    PASS();
}

TEST(gbuf_upsert_long_qn) {
    cbm_gbuf_t *gb = cbm_gbuf_new("test", "/tmp");

    /* Build a 1200-char QN */
    char long_qn[1201];
    memset(long_qn, 'a', 1200);
    long_qn[1200] = '\0';

    int64_t id = cbm_gbuf_upsert_node(gb, "Function", "long", long_qn, "f.go", 1, 5, "{}");
    ASSERT_GT(id, 0);

    const cbm_gbuf_node_t *n = cbm_gbuf_find_by_qn(gb, long_qn);
    ASSERT_NOT_NULL(n);
    ASSERT_EQ(strlen(n->qualified_name), 1200);

    cbm_gbuf_free(gb);
    PASS();
}

TEST(gbuf_find_by_qn_missing) {
    cbm_gbuf_t *gb = cbm_gbuf_new("test", "/tmp");
    cbm_gbuf_upsert_node(gb, "Function", "foo", "pkg.foo", "f.go", 1, 5, "{}");

    ASSERT_NULL(cbm_gbuf_find_by_qn(gb, "does.not.exist"));
    ASSERT_NULL(cbm_gbuf_find_by_qn(gb, ""));
    ASSERT_NULL(cbm_gbuf_find_by_qn(gb, "pkg.FOO")); /* case sensitive */

    cbm_gbuf_free(gb);
    PASS();
}

TEST(gbuf_find_by_id_missing) {
    cbm_gbuf_t *gb = cbm_gbuf_new("test", "/tmp");
    cbm_gbuf_upsert_node(gb, "Function", "foo", "pkg.foo", "f.go", 1, 5, "{}");

    ASSERT_NULL(cbm_gbuf_find_by_id(gb, 0));
    ASSERT_NULL(cbm_gbuf_find_by_id(gb, -1));
    ASSERT_NULL(cbm_gbuf_find_by_id(gb, 999));
    ASSERT_NULL(cbm_gbuf_find_by_id(gb, INT64_MAX));

    cbm_gbuf_free(gb);
    PASS();
}

TEST(gbuf_find_by_label_no_matches) {
    cbm_gbuf_t *gb = cbm_gbuf_new("test", "/tmp");
    cbm_gbuf_upsert_node(gb, "Function", "foo", "pkg.foo", "f.go", 1, 5, "{}");

    const cbm_gbuf_node_t **nodes = NULL;
    int count = 0;
    int rc = cbm_gbuf_find_by_label(gb, "Route", &nodes, &count);
    ASSERT_EQ(rc, 0);
    ASSERT_EQ(count, 0);

    cbm_gbuf_free(gb);
    PASS();
}

TEST(gbuf_find_by_name_multiple) {
    cbm_gbuf_t *gb = cbm_gbuf_new("test", "/tmp");
    cbm_gbuf_upsert_node(gb, "Function", "init", "a.init", "a.go", 1, 5, "{}");
    cbm_gbuf_upsert_node(gb, "Function", "init", "b.init", "b.go", 1, 5, "{}");
    cbm_gbuf_upsert_node(gb, "Method", "init", "c.S.init", "c.go", 1, 5, "{}");
    cbm_gbuf_upsert_node(gb, "Function", "other", "d.other", "d.go", 1, 5, "{}");

    const cbm_gbuf_node_t **nodes = NULL;
    int count = 0;
    int rc = cbm_gbuf_find_by_name(gb, "init", &nodes, &count);
    ASSERT_EQ(rc, 0);
    ASSERT_EQ(count, 3);

    rc = cbm_gbuf_find_by_name(gb, "other", &nodes, &count);
    ASSERT_EQ(rc, 0);
    ASSERT_EQ(count, 1);

    rc = cbm_gbuf_find_by_name(gb, "missing", &nodes, &count);
    ASSERT_EQ(rc, 0);
    ASSERT_EQ(count, 0);

    cbm_gbuf_free(gb);
    PASS();
}

TEST(gbuf_delete_by_label_cascades_edges) {
    cbm_gbuf_t *gb = cbm_gbuf_new("test", "/tmp");
    int64_t f = cbm_gbuf_upsert_node(gb, "Function", "fn", "pkg.fn", "f.go", 1, 5, "{}");
    int64_t c = cbm_gbuf_upsert_node(gb, "Class", "Cls", "pkg.Cls", "f.go", 10, 20, "{}");
    int64_t m = cbm_gbuf_upsert_node(gb, "Method", "meth", "pkg.Cls.meth", "f.go", 12, 18, "{}");

    /* Edges: fn→Cls, fn→meth, meth→fn */
    cbm_gbuf_insert_edge(gb, f, c, "CALLS", "{}");
    cbm_gbuf_insert_edge(gb, f, m, "CALLS", "{}");
    cbm_gbuf_insert_edge(gb, m, f, "CALLS", "{}");
    ASSERT_EQ(cbm_gbuf_edge_count(gb), 3);

    /* Delete all Class nodes — should remove fn→Cls edge only */
    cbm_gbuf_delete_by_label(gb, "Class");
    ASSERT_EQ(cbm_gbuf_node_count(gb), 2);
    ASSERT_EQ(cbm_gbuf_edge_count(gb), 2); /* fn→meth and meth→fn survive */

    /* Verify edge source/target type lookups are consistent after cascade */
    const cbm_gbuf_edge_t **edges = NULL;
    int ecount = 0;
    cbm_gbuf_find_edges_by_source_type(gb, f, "CALLS", &edges, &ecount);
    ASSERT_EQ(ecount, 1); /* only fn→meth remains */

    cbm_gbuf_free(gb);
    PASS();
}

TEST(gbuf_node_count_empty) {
    cbm_gbuf_t *gb = cbm_gbuf_new("test", "/tmp");
    ASSERT_EQ(cbm_gbuf_node_count(gb), 0);
    ASSERT_EQ(cbm_gbuf_node_count(NULL), 0);
    cbm_gbuf_free(gb);
    PASS();
}

TEST(gbuf_upsert_100_nodes_stress) {
    cbm_gbuf_t *gb = cbm_gbuf_new("test", "/tmp");
    for (int i = 0; i < 100; i++) {
        char name[32], qn[64];
        snprintf(name, sizeof(name), "f%d", i);
        snprintf(qn, sizeof(qn), "pkg.f%d", i);
        int64_t id = cbm_gbuf_upsert_node(gb, "Function", name, qn, "f.go", i, i + 1, "{}");
        ASSERT_GT(id, 0);
    }
    ASSERT_EQ(cbm_gbuf_node_count(gb), 100);

    /* Verify each node is findable */
    for (int i = 0; i < 100; i++) {
        char qn[64];
        snprintf(qn, sizeof(qn), "pkg.f%d", i);
        ASSERT_NOT_NULL(cbm_gbuf_find_by_qn(gb, qn));
    }

    cbm_gbuf_free(gb);
    PASS();
}

/* ── Edge edge cases ──────────────────────────────────────────── */

TEST(gbuf_edge_nonexistent_endpoints) {
    cbm_gbuf_t *gb = cbm_gbuf_new("test", "/tmp");
    /* Edges with non-existent source/target IDs are accepted (no FK validation
     * in the buffer — validation happens at flush time when remapping IDs) */
    int64_t eid = cbm_gbuf_insert_edge(gb, 9999, 8888, "CALLS", "{}");
    ASSERT_GT(eid, 0);
    ASSERT_EQ(cbm_gbuf_edge_count(gb), 1);
    cbm_gbuf_free(gb);
    PASS();
}

TEST(gbuf_edge_dedup_merges_properties) {
    cbm_gbuf_t *gb = cbm_gbuf_new("test", "/tmp");
    int64_t a = cbm_gbuf_upsert_node(gb, "Function", "a", "pkg.a", "f.go", 1, 5, "{}");
    int64_t b = cbm_gbuf_upsert_node(gb, "Function", "b", "pkg.b", "f.go", 6, 10, "{}");

    int64_t eid1 = cbm_gbuf_insert_edge(gb, a, b, "CALLS", "{\"weight\":1}");
    int64_t eid2 = cbm_gbuf_insert_edge(gb, a, b, "CALLS", "{\"weight\":5}");
    ASSERT_EQ(eid1, eid2);
    ASSERT_EQ(cbm_gbuf_edge_count(gb), 1);

    /* Neither blob carries a "confidence", so the merge falls through to the
     * lexicographic tie-break: {"weight":5} > {"weight":1}. */
    const cbm_gbuf_edge_t **edges = NULL;
    int count = 0;
    cbm_gbuf_find_edges_by_source_type(gb, a, "CALLS", &edges, &count);
    ASSERT_EQ(count, 1);
    ASSERT_STR_EQ(edges[0]->properties_json, "{\"weight\":5}");

    cbm_gbuf_free(gb);
    PASS();
}

TEST(gbuf_edge_count_empty) {
    cbm_gbuf_t *gb = cbm_gbuf_new("test", "/tmp");
    ASSERT_EQ(cbm_gbuf_edge_count(gb), 0);
    ASSERT_EQ(cbm_gbuf_edge_count(NULL), 0);
    cbm_gbuf_free(gb);
    PASS();
}

TEST(gbuf_edge_count_by_type_missing) {
    cbm_gbuf_t *gb = cbm_gbuf_new("test", "/tmp");
    ASSERT_EQ(cbm_gbuf_edge_count_by_type(gb, "CALLS"), 0);
    ASSERT_EQ(cbm_gbuf_edge_count_by_type(gb, "UNKNOWN"), 0);
    ASSERT_EQ(cbm_gbuf_edge_count_by_type(gb, ""), 0);
    cbm_gbuf_free(gb);
    PASS();
}

TEST(gbuf_delete_edges_preserves_other_types) {
    cbm_gbuf_t *gb = cbm_gbuf_new("test", "/tmp");
    int64_t a = cbm_gbuf_upsert_node(gb, "Function", "a", "pkg.a", "f.go", 1, 5, "{}");
    int64_t b = cbm_gbuf_upsert_node(gb, "Function", "b", "pkg.b", "f.go", 6, 10, "{}");
    int64_t c = cbm_gbuf_upsert_node(gb, "Function", "c", "pkg.c", "f.go", 11, 15, "{}");

    cbm_gbuf_insert_edge(gb, a, b, "CALLS", "{}");
    cbm_gbuf_insert_edge(gb, b, c, "CALLS", "{}");
    cbm_gbuf_insert_edge(gb, a, b, "IMPORTS", "{}");
    cbm_gbuf_insert_edge(gb, a, c, "HTTP_CALLS", "{}");
    ASSERT_EQ(cbm_gbuf_edge_count(gb), 4);

    cbm_gbuf_delete_edges_by_type(gb, "CALLS");
    ASSERT_EQ(cbm_gbuf_edge_count(gb), 2);
    ASSERT_EQ(cbm_gbuf_edge_count_by_type(gb, "CALLS"), 0);
    ASSERT_EQ(cbm_gbuf_edge_count_by_type(gb, "IMPORTS"), 1);
    ASSERT_EQ(cbm_gbuf_edge_count_by_type(gb, "HTTP_CALLS"), 1);

    /* Verify secondary indexes are consistent after rebuild */
    const cbm_gbuf_edge_t **edges = NULL;
    int count = 0;
    cbm_gbuf_find_edges_by_source_type(gb, a, "IMPORTS", &edges, &count);
    ASSERT_EQ(count, 1);
    cbm_gbuf_find_edges_by_target_type(gb, c, "HTTP_CALLS", &edges, &count);
    ASSERT_EQ(count, 1);

    cbm_gbuf_free(gb);
    PASS();
}

TEST(gbuf_find_edges_by_target_type_multiple) {
    cbm_gbuf_t *gb = cbm_gbuf_new("test", "/tmp");
    int64_t a = cbm_gbuf_upsert_node(gb, "Function", "a", "pkg.a", "f.go", 1, 5, "{}");
    int64_t b = cbm_gbuf_upsert_node(gb, "Function", "b", "pkg.b", "f.go", 6, 10, "{}");
    int64_t c = cbm_gbuf_upsert_node(gb, "Function", "c", "pkg.c", "f.go", 11, 15, "{}");

    /* Both a and c call b */
    cbm_gbuf_insert_edge(gb, a, b, "CALLS", "{}");
    cbm_gbuf_insert_edge(gb, c, b, "CALLS", "{}");

    const cbm_gbuf_edge_t **edges = NULL;
    int count = 0;
    cbm_gbuf_find_edges_by_target_type(gb, b, "CALLS", &edges, &count);
    ASSERT_EQ(count, 2);

    /* No IMPORTS edges targeting b */
    cbm_gbuf_find_edges_by_target_type(gb, b, "IMPORTS", &edges, &count);
    ASSERT_EQ(count, 0);

    cbm_gbuf_free(gb);
    PASS();
}

/* ── Merge tests ──────────────────────────────────────────────── */

TEST(gbuf_merge_overlapping_qns) {
    cbm_gbuf_t *dst = cbm_gbuf_new("test", "/tmp");
    cbm_gbuf_t *src = cbm_gbuf_new("test", "/tmp");

    /* dst has node with QN "pkg.fn" */
    cbm_gbuf_upsert_node(dst, "Function", "fn_old", "pkg.fn", "old.go", 1, 10,
                         "{\"from\":\"dst\"}");
    cbm_gbuf_upsert_node(dst, "Function", "unique_dst", "pkg.unique_dst", "u.go", 1, 5, "{}");

    /* src has same QN with different fields — src should win */
    cbm_gbuf_upsert_node(src, "Method", "fn_new", "pkg.fn", "new.go", 20, 30, "{\"from\":\"src\"}");
    cbm_gbuf_upsert_node(src, "Function", "unique_src", "pkg.unique_src", "s.go", 1, 5, "{}");

    int rc = cbm_gbuf_merge(dst, src);
    ASSERT_EQ(rc, 0);

    /* Total: 3 nodes (1 merged + 1 dst-only + 1 src-only) */
    ASSERT_EQ(cbm_gbuf_node_count(dst), 3);

    /* Verify src fields won for the overlapping QN */
    const cbm_gbuf_node_t *n = cbm_gbuf_find_by_qn(dst, "pkg.fn");
    ASSERT_NOT_NULL(n);
    ASSERT_STR_EQ(n->label, "Method");
    ASSERT_STR_EQ(n->name, "fn_new");
    ASSERT_STR_EQ(n->file_path, "new.go");
    ASSERT_EQ(n->start_line, 20);
    ASSERT_STR_EQ(n->properties_json, "{\"from\":\"src\"}");

    /* Both unique nodes present */
    ASSERT_NOT_NULL(cbm_gbuf_find_by_qn(dst, "pkg.unique_dst"));
    ASSERT_NOT_NULL(cbm_gbuf_find_by_qn(dst, "pkg.unique_src"));

    cbm_gbuf_free(dst);
    cbm_gbuf_free(src);
    PASS();
}

TEST(gbuf_merge_edge_dedup) {
    cbm_atomic_int64 shared = 1;
    cbm_gbuf_t *dst = cbm_gbuf_new_shared_ids("test", "/tmp", &shared);
    cbm_gbuf_t *src = cbm_gbuf_new_shared_ids("test", "/tmp", &shared);

    int64_t a = cbm_gbuf_upsert_node(dst, "Function", "a", "pkg.a", "f.go", 1, 5, "{}");
    int64_t b = cbm_gbuf_upsert_node(dst, "Function", "b", "pkg.b", "f.go", 6, 10, "{}");
    cbm_gbuf_insert_edge(dst, a, b, "CALLS", "{}");

    /* src has same nodes (by QN) and same edge */
    cbm_gbuf_upsert_node(src, "Function", "a", "pkg.a", "f.go", 1, 5, "{}");
    cbm_gbuf_upsert_node(src, "Function", "b", "pkg.b", "f.go", 6, 10, "{}");
    /* This edge's src/target IDs differ from dst's, but after merge remap
     * it becomes the same (src, tgt, type) tuple → deduped */
    int64_t sa = cbm_gbuf_find_by_qn(src, "pkg.a")->id;
    int64_t sb = cbm_gbuf_find_by_qn(src, "pkg.b")->id;
    cbm_gbuf_insert_edge(src, sa, sb, "CALLS", "{}");

    int rc = cbm_gbuf_merge(dst, src);
    ASSERT_EQ(rc, 0);

    ASSERT_EQ(cbm_gbuf_node_count(dst), 2);
    ASSERT_EQ(cbm_gbuf_edge_count(dst), 1); /* deduped */

    cbm_gbuf_free(dst);
    cbm_gbuf_free(src);
    PASS();
}

TEST(gbuf_merge_empty_src_into_populated_dst) {
    cbm_gbuf_t *dst = cbm_gbuf_new("test", "/tmp");
    cbm_gbuf_t *src = cbm_gbuf_new("test", "/tmp");

    cbm_gbuf_upsert_node(dst, "Function", "foo", "pkg.foo", "f.go", 1, 5, "{}");
    cbm_gbuf_upsert_node(dst, "Function", "bar", "pkg.bar", "f.go", 6, 10, "{}");

    int rc = cbm_gbuf_merge(dst, src);
    ASSERT_EQ(rc, 0);
    ASSERT_EQ(cbm_gbuf_node_count(dst), 2); /* unchanged */

    cbm_gbuf_free(dst);
    cbm_gbuf_free(src);
    PASS();
}

TEST(gbuf_merge_populated_src_into_empty_dst) {
    cbm_gbuf_t *dst = cbm_gbuf_new("test", "/tmp");
    cbm_gbuf_t *src = cbm_gbuf_new("test", "/tmp");

    int64_t a = cbm_gbuf_upsert_node(src, "Function", "foo", "pkg.foo", "f.go", 1, 5, "{}");
    int64_t b = cbm_gbuf_upsert_node(src, "Function", "bar", "pkg.bar", "f.go", 6, 10, "{}");
    cbm_gbuf_insert_edge(src, a, b, "CALLS", "{}");

    int rc = cbm_gbuf_merge(dst, src);
    ASSERT_EQ(rc, 0);
    ASSERT_EQ(cbm_gbuf_node_count(dst), 2);
    ASSERT_EQ(cbm_gbuf_edge_count(dst), 1);

    /* Verify nodes are findable in dst */
    ASSERT_NOT_NULL(cbm_gbuf_find_by_qn(dst, "pkg.foo"));
    ASSERT_NOT_NULL(cbm_gbuf_find_by_qn(dst, "pkg.bar"));

    cbm_gbuf_free(dst);
    cbm_gbuf_free(src);
    PASS();
}

TEST(gbuf_merge_null_args) {
    cbm_gbuf_t *gb = cbm_gbuf_new("test", "/tmp");
    ASSERT_EQ(cbm_gbuf_merge(NULL, gb), -1);
    ASSERT_EQ(cbm_gbuf_merge(gb, NULL), -1);
    ASSERT_EQ(cbm_gbuf_merge(NULL, NULL), -1);
    cbm_gbuf_free(gb);
    PASS();
}

/* ── Flush / merge-into-store tests ───────────────────────────── */

TEST(gbuf_flush_to_store_null) {
    cbm_gbuf_t *gb = cbm_gbuf_new("test", "/tmp");
    /* NULL store returns -1 */
    ASSERT_EQ(cbm_gbuf_flush_to_store(gb, NULL), -1);
    /* NULL gbuf returns -1 */
    cbm_store_t *store = cbm_store_open_memory();
    ASSERT_EQ(cbm_gbuf_flush_to_store(NULL, store), -1);
    cbm_store_close(store);
    cbm_gbuf_free(gb);
    PASS();
}

TEST(gbuf_flush_verify_store_data) {
    cbm_gbuf_t *gb = cbm_gbuf_new("proj", "/tmp/repo");
    int64_t n1 = cbm_gbuf_upsert_node(gb, "Function", "alpha", "proj::alpha", "a.go", 1, 10, "{}");
    int64_t n2 = cbm_gbuf_upsert_node(gb, "Class", "Beta", "proj::Beta", "b.go", 1, 20, "{}");
    int64_t n3 = cbm_gbuf_upsert_node(gb, "Function", "gamma", "proj::gamma", "c.go", 1, 5, "{}");
    cbm_gbuf_insert_edge(gb, n1, n2, "CALLS", "{}");
    cbm_gbuf_insert_edge(gb, n1, n3, "IMPORTS", "{}");

    cbm_store_t *store = cbm_store_open_memory();
    ASSERT_NOT_NULL(store);
    int rc = cbm_gbuf_flush_to_store(gb, store);
    ASSERT_EQ(rc, 0);

    /* Verify counts */
    ASSERT_EQ(cbm_store_count_nodes(store, "proj"), 3);
    ASSERT_EQ(cbm_store_count_edges(store, "proj"), 2);

    /* Verify node lookup by QN */
    cbm_node_t out;
    rc = cbm_store_find_node_by_qn(store, "proj", "proj::alpha", &out);
    ASSERT_EQ(rc, CBM_STORE_OK);
    ASSERT_STR_EQ(out.name, "alpha");
    ASSERT_STR_EQ(out.label, "Function");
    cbm_node_free_fields(&out);

    rc = cbm_store_find_node_by_qn(store, "proj", "proj::Beta", &out);
    ASSERT_EQ(rc, CBM_STORE_OK);
    ASSERT_STR_EQ(out.label, "Class");
    cbm_node_free_fields(&out);

    cbm_store_close(store);
    cbm_gbuf_free(gb);
    PASS();
}

TEST(gbuf_merge_into_store_preserves) {
    /* First, flush initial data via flush_to_store */
    cbm_gbuf_t *gb1 = cbm_gbuf_new("proj", "/tmp/repo");
    cbm_gbuf_upsert_node(gb1, "Function", "existing", "proj::existing", "e.go", 1, 10, "{}");

    cbm_store_t *store = cbm_store_open_memory();
    ASSERT_NOT_NULL(store);
    cbm_store_upsert_project(store, "proj", "/tmp/repo");
    int rc = cbm_gbuf_flush_to_store(gb1, store);
    ASSERT_EQ(rc, 0);
    ASSERT_EQ(cbm_store_count_nodes(store, "proj"), 1);

    /* Now merge_into_store with new data — should NOT delete existing */
    cbm_gbuf_t *gb2 = cbm_gbuf_new("proj", "/tmp/repo");
    cbm_gbuf_upsert_node(gb2, "Function", "newone", "proj::newone", "n.go", 1, 5, "{}");

    rc = cbm_gbuf_merge_into_store(gb2, store);
    ASSERT_EQ(rc, 0);

    /* Both nodes should exist */
    ASSERT_EQ(cbm_store_count_nodes(store, "proj"), 2);

    cbm_node_t out;
    rc = cbm_store_find_node_by_qn(store, "proj", "proj::existing", &out);
    ASSERT_EQ(rc, CBM_STORE_OK);
    cbm_node_free_fields(&out);

    rc = cbm_store_find_node_by_qn(store, "proj", "proj::newone", &out);
    ASSERT_EQ(rc, CBM_STORE_OK);
    cbm_node_free_fields(&out);

    cbm_store_close(store);
    cbm_gbuf_free(gb1);
    cbm_gbuf_free(gb2);
    PASS();
}

/* ── Shared ID tests ──────────────────────────────────────────── */

TEST(gbuf_shared_ids_unique) {
    cbm_atomic_int64 shared = 1;
    cbm_gbuf_t *gb1 = cbm_gbuf_new_shared_ids("test", "/tmp", &shared);
    cbm_gbuf_t *gb2 = cbm_gbuf_new_shared_ids("test", "/tmp", &shared);

    int64_t id1 = cbm_gbuf_upsert_node(gb1, "Function", "a", "pkg.a", "f.go", 1, 5, "{}");
    int64_t id2 = cbm_gbuf_upsert_node(gb2, "Function", "b", "pkg.b", "f.go", 6, 10, "{}");
    int64_t id3 = cbm_gbuf_upsert_node(gb1, "Function", "c", "pkg.c", "f.go", 11, 15, "{}");
    int64_t id4 = cbm_gbuf_upsert_node(gb2, "Function", "d", "pkg.d", "f.go", 16, 20, "{}");

    /* All IDs must be unique */
    ASSERT_NEQ(id1, id2);
    ASSERT_NEQ(id1, id3);
    ASSERT_NEQ(id1, id4);
    ASSERT_NEQ(id2, id3);
    ASSERT_NEQ(id2, id4);
    ASSERT_NEQ(id3, id4);

    /* IDs should be sequential from the shared source */
    ASSERT_EQ(id1, 1);
    ASSERT_EQ(id2, 2);
    ASSERT_EQ(id3, 3);
    ASSERT_EQ(id4, 4);

    cbm_gbuf_free(gb1);
    cbm_gbuf_free(gb2);
    PASS();
}

TEST(gbuf_shared_ids_null_fallback) {
    /* NULL id_source → behaves like cbm_gbuf_new() */
    cbm_gbuf_t *gb = cbm_gbuf_new_shared_ids("test", "/tmp", NULL);
    ASSERT_NOT_NULL(gb);
    int64_t id = cbm_gbuf_upsert_node(gb, "Function", "a", "pkg.a", "f.go", 1, 5, "{}");
    ASSERT_EQ(id, 1);
    cbm_gbuf_free(gb);
    PASS();
}

TEST(gbuf_next_id_set_next_id_roundtrip) {
    cbm_gbuf_t *gb = cbm_gbuf_new("test", "/tmp");

    /* Initial next_id is 1 */
    ASSERT_EQ(cbm_gbuf_next_id(gb), 1);

    /* Insert a node, next_id advances */
    cbm_gbuf_upsert_node(gb, "Function", "a", "pkg.a", "f.go", 1, 5, "{}");
    ASSERT_EQ(cbm_gbuf_next_id(gb), 2);

    /* Set next_id to an arbitrary value */
    cbm_gbuf_set_next_id(gb, 100);
    ASSERT_EQ(cbm_gbuf_next_id(gb), 100);

    /* Next insert uses the new base */
    int64_t id = cbm_gbuf_upsert_node(gb, "Function", "b", "pkg.b", "f.go", 6, 10, "{}");
    ASSERT_EQ(id, 100);
    ASSERT_EQ(cbm_gbuf_next_id(gb), 101);

    cbm_gbuf_free(gb);
    PASS();
}

TEST(gbuf_next_id_null_safe) {
    /* next_id on NULL returns 1 (default) */
    ASSERT_EQ(cbm_gbuf_next_id(NULL), 1);
    /* set_next_id on NULL should not crash */
    cbm_gbuf_set_next_id(NULL, 42);
    PASS();
}

/* ── Flush edge case: orphan edges skipped ────────────────────── */

TEST(gbuf_flush_skips_orphan_edges) {
    cbm_gbuf_t *gb = cbm_gbuf_new("proj", "/tmp/repo");
    int64_t n1 = cbm_gbuf_upsert_node(gb, "Function", "real", "proj::real", "f.go", 1, 5, "{}");

    /* Valid edge */
    cbm_gbuf_insert_edge(gb, n1, n1, "CALLS", "{}");
    /* Orphan edge — target ID 9999 does not map to any node */
    cbm_gbuf_insert_edge(gb, n1, 9999, "CALLS", "{}");

    cbm_store_t *store = cbm_store_open_memory();
    ASSERT_NOT_NULL(store);
    int rc = cbm_gbuf_flush_to_store(gb, store);
    ASSERT_EQ(rc, 0);

    /* Only the valid edge should land in the store */
    ASSERT_EQ(cbm_store_count_nodes(store, "proj"), 1);
    ASSERT_EQ(cbm_store_count_edges(store, "proj"), 1);

    cbm_store_close(store);
    cbm_gbuf_free(gb);
    PASS();
}

/* ── Canonical ordering ────────────────────────────────────────── */

/* Record the order of every ordered view of a buffer into one string, so two
 * buffers built from the same data can be compared with one assertion. */
static void canon_collect_node(const cbm_gbuf_node_t *n, void *ud) {
    std::string *out = (std::string *)ud;
    *out += n->qualified_name;
    *out += ";";
}

static void canon_collect_edge(const cbm_gbuf_edge_t *e, void *ud) {
    std::string *out = (std::string *)ud;
    *out += e->type;
    *out += ":";
    *out += e->properties_json;
    *out += ";";
}

static std::string canon_order_signature(const cbm_gbuf_t *gb) {
    std::string sig;
    cbm_gbuf_foreach_node(gb, canon_collect_node, &sig);
    sig += "|";
    const cbm_gbuf_node_t **byl = NULL;
    int n = 0;
    cbm_gbuf_find_by_label(gb, "Function", &byl, &n);
    for (int i = 0; i < n; i++) {
        sig += byl[i]->qualified_name;
        sig += ",";
    }
    sig += "|";
    cbm_gbuf_foreach_edge(gb, canon_collect_edge, &sig);
    return sig;
}

/* Insert the same graph in one of two orders. `flip` reverses the node order
 * and interleaves the edges differently — the stand-in for two runs whose
 * extract workers finished in a different order. */
static cbm_gbuf_t *canon_build(bool flip) {
    static const char *const qns[] = {"p.zeta", "p.alpha", "p.mid", "p.beta"};
    static const char *const files[] = {"z.go", "a.go", "m.go", "b.go"};
    cbm_gbuf_t *gb = cbm_gbuf_new("p", "/tmp");
    int64_t ids[4];
    for (int k = 0; k < 4; k++) {
        int i = flip ? 3 - k : k;
        ids[i] =
            cbm_gbuf_upsert_node(gb, "Function", qns[i] + 2, qns[i], files[i], i + 1, i + 2, "{}");
    }
    if (flip) {
        cbm_gbuf_insert_edge(gb, ids[3], ids[0], "CALLS", "{\"n\":3}");
        cbm_gbuf_insert_edge(gb, ids[0], ids[2], "CALLS", "{\"n\":1}");
        cbm_gbuf_insert_edge(gb, ids[2], ids[1], "CALLS", "{\"n\":2}");
    } else {
        cbm_gbuf_insert_edge(gb, ids[0], ids[2], "CALLS", "{\"n\":1}");
        cbm_gbuf_insert_edge(gb, ids[2], ids[1], "CALLS", "{\"n\":2}");
        cbm_gbuf_insert_edge(gb, ids[3], ids[0], "CALLS", "{\"n\":3}");
    }
    return gb;
}

TEST(gbuf_canonicalize_erases_insertion_order) {
    cbm_gbuf_t *a = canon_build(false);
    cbm_gbuf_t *b = canon_build(true);

    /* Precondition: the two orders really do differ before canonicalizing —
     * otherwise the assertion below would pass for the wrong reason. */
    ASSERT_TRUE(canon_order_signature(a) != canon_order_signature(b));

    cbm_gbuf_canonicalize(a);
    cbm_gbuf_canonicalize(b);
    ASSERT_TRUE(canon_order_signature(a) == canon_order_signature(b));

    /* Nodes come out in qualified-name order, which is what makes the final
     * IDs the dump assigns a function of content alone. */
    std::string sig = canon_order_signature(a);
    ASSERT_TRUE(sig.rfind("p.alpha;p.beta;p.mid;p.zeta;", 0) == 0);

    /* Idempotent: a second pass must not move anything. */
    cbm_gbuf_canonicalize(a);
    ASSERT_TRUE(canon_order_signature(a) == sig);

    cbm_gbuf_free(a);
    cbm_gbuf_free(b);
    PASS();
}

TEST(gbuf_canonicalize_null_safe) {
    cbm_gbuf_canonicalize(NULL); /* should not crash */
    cbm_gbuf_t *gb = cbm_gbuf_new("p", "/tmp");
    cbm_gbuf_canonicalize(gb); /* empty buffer */
    ASSERT_EQ(cbm_gbuf_node_count(gb), 0);
    cbm_gbuf_free(gb);
    PASS();
}

TEST(gbuf_secondary_indexes_grow_delete_and_reinsert) {
    cbm_gbuf_t *gb = cbm_gbuf_new("test", "/tmp");
    int64_t hub = cbm_gbuf_upsert_node(gb, "Class", "hub", "pkg.hub", "hub.cpp", 1, 2, "{}");
    int64_t peers[17];
    for (int i = 0; i < 17; ++i) {
        std::string qn = "pkg.peer" + std::to_string(i);
        std::string file = "peer" + std::to_string(i) + ".cpp";
        peers[i] = cbm_gbuf_upsert_node(gb, "Function", "peer", qn.c_str(), file.c_str(), 1, 2, "{}");
        cbm_gbuf_insert_edge(gb, hub, peers[i], "CALLS", "{}");
        cbm_gbuf_insert_edge(gb, peers[i], hub, "CALLS", "{}");
        const cbm_gbuf_node_t **nodes = nullptr;
        const cbm_gbuf_edge_t **edges = nullptr;
        int count = 0;
        cbm_gbuf_find_by_name(gb, "peer", &nodes, &count);
        ASSERT_EQ(count, i + 1);
        for (int j = 0; j <= i; ++j) ASSERT_EQ(nodes[j]->id, peers[j]);
        cbm_gbuf_find_edges_by_source_type(gb, hub, "CALLS", &edges, &count);
        ASSERT_EQ(count, i + 1);
        for (int j = 0; j <= i; ++j) ASSERT_EQ(edges[j]->target_id, peers[j]);
        cbm_gbuf_find_edges_by_target_type(gb, hub, "CALLS", &edges, &count);
        ASSERT_EQ(count, i + 1);
        for (int j = 0; j <= i; ++j) ASSERT_EQ(edges[j]->source_id, peers[j]);
    }
    cbm_gbuf_delete_by_file(gb, "peer0.cpp");
    const cbm_gbuf_node_t **nodes = nullptr;
    const cbm_gbuf_edge_t **edges = nullptr;
    int count = 0;
    cbm_gbuf_find_by_name(gb, "peer", &nodes, &count);
    ASSERT_EQ(count, 16);
    for (int i = 0; i < count; ++i) ASSERT_NEQ(nodes[i]->id, peers[0]);
    cbm_gbuf_find_edges_by_source_type(gb, hub, "CALLS", &edges, &count);
    ASSERT_EQ(count, 16);
    cbm_gbuf_find_edges_by_target_type(gb, hub, "CALLS", &edges, &count);
    ASSERT_EQ(count, 16);
    cbm_gbuf_delete_edges_by_type(gb, "CALLS");
    ASSERT_EQ(cbm_gbuf_edge_count(gb), 0);
    cbm_gbuf_insert_edge(gb, hub, peers[1], "CALLS", "{}");
    cbm_gbuf_find_edges_by_type(gb, "CALLS", &edges, &count);
    ASSERT_EQ(count, 1);
    ASSERT_EQ(edges[0]->source_id, hub);
    ASSERT_EQ(edges[0]->target_id, peers[1]);
    cbm_gbuf_free(gb);
    PASS();
}

/* cbm_gbuf_delete_by_files must leave the buffer the per-file deletion leaves,
 * indexes and their order included, however the paths are given. */
TEST(gbuf_delete_by_files_matches_one_by_one) {
    std::vector<std::string> seen[2];
    for (int batch = 0; batch < 2; batch++) {
        cbm_gbuf_t *gb = cbm_gbuf_new("test", "/tmp");
        int64_t ids[24];
        for (int i = 0; i < 24; i++) {
            std::string qn = "p.n" + std::to_string(i);
            std::string file = "f" + std::to_string(i % 6) + ".c";
            ids[i] = cbm_gbuf_upsert_node(gb, i % 2 ? "Function" : "Class", "n", qn.c_str(),
                                          file.c_str(), 1, 2, "{}");
        }
        for (int i = 0; i < 24; i++) {
            cbm_gbuf_insert_edge(gb, ids[i], ids[(i + 1) % 24], "CALLS", "{}");
            cbm_gbuf_insert_edge(gb, ids[i], ids[(i * 7 + 3) % 24], "USAGE", "{}");
        }
        const char *paths[] = {"f1.c", NULL, "f4.c", "absent.c", "f1.c"};
        int deleted = 0;
        if (batch) {
            deleted = cbm_gbuf_delete_by_files(gb, paths, 5);
        } else {
            for (const char *path : paths) {
                int n = cbm_gbuf_delete_by_file(gb, path);
                deleted += n > 0 ? n : 0;
            }
        }
        ASSERT_EQ(deleted, 8);
        ASSERT_EQ(cbm_gbuf_node_count(gb), 16);
        const cbm_gbuf_node_t **nodes = NULL;
        const cbm_gbuf_edge_t **edges = NULL;
        int count = 0;
        for (const char *label : {"Function", "Class"}) {
            cbm_gbuf_find_by_label(gb, label, &nodes, &count);
            for (int i = 0; i < count; i++) {
                seen[batch].push_back(nodes[i]->qualified_name);
            }
        }
        for (const char *type : {"CALLS", "USAGE"}) {
            cbm_gbuf_find_edges_by_type(gb, type, &edges, &count);
            for (int i = 0; i < count; i++) {
                const cbm_gbuf_node_t *a = cbm_gbuf_find_by_id(gb, edges[i]->source_id);
                const cbm_gbuf_node_t *b = cbm_gbuf_find_by_id(gb, edges[i]->target_id);
                ASSERT_NOT_NULL(a);
                ASSERT_NOT_NULL(b);
                seen[batch].push_back(std::string(type) + a->qualified_name + b->qualified_name);
            }
        }
        /* A deleted name can come back. */
        ASSERT_GT(cbm_gbuf_upsert_node(gb, "Function", "n", "p.n1", "f1.c", 1, 2, "{}"), 0);
        ASSERT_EQ(cbm_gbuf_node_count(gb), 17);
        cbm_gbuf_free(gb);
    }
    ASSERT_GT(seen[0].size(), 16u);
    ASSERT_TRUE(seen[0] == seen[1]);
    PASS();
}

/* An edge written for a file that is not its source node's names its writers;
 * the names do not depend on the order the writers come in, nor on whether
 * they meet in one buffer or in a merge. */
TEST(gbuf_edge_names_the_files_that_write_it) {
    for (int order = 0; order < 2; order++) {
        cbm_gbuf_t *gb = cbm_gbuf_new("test", "/tmp");
        int64_t ty = cbm_gbuf_upsert_node(gb, "Struct", "Ty", "p.Ty", "ty.rs", 1, 1, "{}");
        int64_t tr = cbm_gbuf_upsert_node(gb, "Trait", "Tr", "p.Tr", "tr.rs", 1, 1, "{}");
        int64_t fn = cbm_gbuf_upsert_node(gb, "Method", "m", "p.Ty.m", "imp.rs", 1, 1, "{}");
        const char *writers[2] = {order ? "imp.rs" : "ty.rs", order ? "ty.rs" : "imp.rs"};
        for (const char *writer : writers) {
            cbm_gbuf_set_edge_writer(gb, NULL, writer);
            cbm_gbuf_insert_edge(gb, ty, tr, "IMPLEMENTS", "{\"k\":1}");
        }
        /* The method's file writes it: said by the type, never by the property. */
        cbm_gbuf_set_edge_writer(gb, NULL, "imp.rs");
        cbm_gbuf_insert_edge(gb, ty, fn, "DEFINES_METHOD", "{}");
        cbm_gbuf_set_edge_writer(gb, NULL, "ty.rs");
        cbm_gbuf_insert_edge(gb, ty, fn, "USES_TYPE", "{}");
        cbm_gbuf_set_edge_writer(gb, NULL, NULL);
        cbm_gbuf_insert_edge(gb, tr, fn, "USES_TYPE", "{}");

        const cbm_gbuf_edge_t **e = NULL;
        int n = 0;
        cbm_gbuf_find_edges_by_type(gb, "IMPLEMENTS", &e, &n);
        ASSERT_EQ(n, 1);
        ASSERT_STR_EQ(e[0]->properties_json,
                      "{\"k\":1,\"written_by\":[\"imp.rs\",\"ty.rs\"]}");
        cbm_gbuf_find_edges_by_type(gb, "DEFINES_METHOD", &e, &n);
        ASSERT_EQ(n, 1);
        ASSERT_STR_EQ(e[0]->properties_json, "{}");
        cbm_gbuf_find_edges_by_type(gb, "USES_TYPE", &e, &n);
        ASSERT_EQ(n, 2);
        ASSERT_STR_EQ(e[0]->properties_json, "{}");
        ASSERT_STR_EQ(e[1]->properties_json, "{}");

        /* A worker buffer: node ids of the main one, merged into it. */
        std::atomic<int64_t> ids(cbm_gbuf_next_id(gb));
        cbm_gbuf_t *local = cbm_gbuf_new_shared_ids("test", "/tmp", &ids);
        cbm_gbuf_set_edge_writer(local, gb, "zz.rs");
        cbm_gbuf_insert_edge(local, ty, tr, "IMPLEMENTS", "{\"k\":1}");
        ASSERT_EQ(cbm_gbuf_merge(gb, local), 0);
        cbm_gbuf_free(local);
        cbm_gbuf_find_edges_by_type(gb, "IMPLEMENTS", &e, &n);
        ASSERT_EQ(n, 1);
        ASSERT_STR_EQ(e[0]->properties_json,
                      "{\"k\":1,\"written_by\":[\"imp.rs\",\"ty.rs\",\"zz.rs\"]}");
        cbm_gbuf_free(gb);
    }
    PASS();
}

/* ── Publish failure reporting ───────────────────────────────── */

static char g_log_capture[4096];
static CBMLogLevel g_prev_log_level;
static CBMLogFormat g_prev_log_format;

static void capture_log_sink(const char *line) {
    size_t used = strlen(g_log_capture);
    size_t avail = sizeof(g_log_capture) - used;
    if (avail <= 1) {
        return;
    }
    int n = snprintf(g_log_capture + used, avail, "%s\n", line);
    if (n < 0 || (size_t)n >= avail) {
        g_log_capture[sizeof(g_log_capture) - 1] = '\0';
    }
}

static void capture_logs_start(void) {
    g_log_capture[0] = '\0';
    g_prev_log_level = cbm_log_get_level();
    g_prev_log_format = cbm_log_get_format();
    cbm_log_set_level(CBM_LOG_DEBUG);
    /* The assertions read the text encoding, so pin it rather than inherit
     * whatever CBM_LOG_FORMAT left set. */
    cbm_log_set_format(CBM_LOG_FORMAT_TEXT);
    cbm_log_set_sink(capture_log_sink);
}

static const char *capture_logs_end(void) {
    cbm_log_set_sink(NULL);
    cbm_log_set_level(g_prev_log_level);
    cbm_log_set_format(g_prev_log_format);
    return g_log_capture;
}

/* A dump that publishes nothing has to say so, and say why (#1620). Renaming
 * onto an existing directory forces the publish to fail; it stands in for any
 * host that denies the rename. */
TEST(gbuf_dump_failure_logs_reason) {
    char dir[256];
    snprintf(dir, sizeof(dir), "/tmp/cbm_gbuf_pub_XXXXXX");
    ASSERT_NOT_NULL(cbm_mkdtemp(dir));

    cbm_gbuf_t *gb = cbm_gbuf_new("test", "/tmp/repo");
    ASSERT_NOT_NULL(gb);
    int64_t id = cbm_gbuf_upsert_node(gb, "Function", "main", "pkg.main", "main.go", 1, 10, "{}");
    ASSERT_GT(id, 0);

    capture_logs_start();
    int rc = cbm_gbuf_dump_to_sqlite(gb, dir);
    const char *logs = capture_logs_end();

    ASSERT(rc != 0);
    ASSERT_NOT_NULL(strstr(logs, "gbuf.dump_failed"));
    /* The reason survived the cleanup unlink. */
    ASSERT_NOT_NULL(strstr(logs, "errno="));
    ASSERT(strstr(logs, "errno=0 ") == NULL);
    /* And the run is not also reported as a successful dump. */
    ASSERT(strstr(logs, "msg=gbuf.dump ") == NULL);

    cbm_gbuf_free(gb);
    cbm_rmdir(dir);
    PASS();
}

/* ── Suite ─────────────────────────────────────────────────────── */

/* The dedup key is a 128-bit hash of (source, target, type) plus, for IMPORTS
 * edges, the imported symbol's local_name (#768). Two named imports from the
 * same specifier share a (source, target, type) tuple and must both survive;
 * a genuinely identical edge must still collapse. The local_name is hashed at
 * full length, so two names sharing a prefix longer than the old 256-byte key
 * buffer stay distinct instead of being re-keyed or truncated together. */
TEST(gbuf_edge_dedup_keys_on_import_local_name) {
    cbm_gbuf_t *gb = cbm_gbuf_new("test", "/tmp");
    int64_t f = cbm_gbuf_upsert_node(gb, "File", "a.ts", "p.a", "a.ts", 1, 1, "{}");
    int64_t m = cbm_gbuf_upsert_node(gb, "Module", "lib", "p.lib", "lib.ts", 1, 1, "{}");

    /* Same (source, target, type), different local_name → two edges. */
    cbm_gbuf_insert_edge(gb, f, m, "IMPORTS", "{\"local_name\":\"alpha\"}");
    cbm_gbuf_insert_edge(gb, f, m, "IMPORTS", "{\"local_name\":\"beta\"}");
    ASSERT_EQ(cbm_gbuf_edge_count(gb), 2);

    /* Identical edge (same local_name) → deduped onto the first. */
    cbm_gbuf_insert_edge(gb, f, m, "IMPORTS", "{\"local_name\":\"alpha\"}");
    ASSERT_EQ(cbm_gbuf_edge_count(gb), 2);

    /* Two local_names sharing a 400-char prefix: longer than the old key
     * buffer, distinct only in the last character. */
    std::string prefix(400, 'x');
    std::string long_a = "{\"local_name\":\"" + prefix + "A\"}";
    std::string long_b = "{\"local_name\":\"" + prefix + "B\"}";
    cbm_gbuf_insert_edge(gb, f, m, "IMPORTS", long_a.c_str());
    cbm_gbuf_insert_edge(gb, f, m, "IMPORTS", long_b.c_str());
    ASSERT_EQ(cbm_gbuf_edge_count(gb), 4);
    cbm_gbuf_insert_edge(gb, f, m, "IMPORTS", long_a.c_str());
    ASSERT_EQ(cbm_gbuf_edge_count(gb), 4);

    /* Non-IMPORTS edges ignore the properties: repeat CALLS collapse. */
    cbm_gbuf_insert_edge(gb, f, m, "CALLS", "{\"line\":1}");
    cbm_gbuf_insert_edge(gb, f, m, "CALLS", "{\"line\":9}");
    ASSERT_EQ(cbm_gbuf_edge_count(gb), 5);

    /* Deleting a type unindexes its keys (backward-shift deletion); the
     * IMPORTS edges keep deduping afterwards. */
    ASSERT_EQ(cbm_gbuf_delete_edges_by_type(gb, "CALLS"), 0);
    ASSERT_EQ(cbm_gbuf_edge_count(gb), 4);
    cbm_gbuf_insert_edge(gb, f, m, "IMPORTS", "{\"local_name\":\"beta\"}");
    ASSERT_EQ(cbm_gbuf_edge_count(gb), 4);
    cbm_gbuf_insert_edge(gb, f, m, "CALLS", "{\"line\":1}");
    ASSERT_EQ(cbm_gbuf_edge_count(gb), 5);

    cbm_gbuf_free(gb);
    PASS();
}

/* The dedup index must survive many inserts and deletes: growth re-homes every
 * live slot, deletion shifts probe runs backwards. Insert well past several
 * growth steps, delete half, and check every survivor still dedups and every
 * deleted key can be re-inserted exactly once. */
TEST(gbuf_edge_dedup_index_survives_growth_and_deletion) {
    enum { EDGE_N = 4096 };
    cbm_gbuf_t *gb = cbm_gbuf_new("test", "/tmp");
    int64_t src = cbm_gbuf_upsert_node(gb, "File", "a.ts", "p.a", "a.ts", 1, 1, "{}");
    for (int i = 0; i < EDGE_N; i++) {
        std::string qn = "p.t" + std::to_string(i);
        int64_t tgt = cbm_gbuf_upsert_node(gb, "Module", "t", qn.c_str(), "t.ts", 1, 1, "{}");
        cbm_gbuf_insert_edge(gb, src, tgt, i % 2 == 0 ? "CALLS" : "IMPORTS", "{}");
    }
    ASSERT_EQ(cbm_gbuf_edge_count(gb), EDGE_N);

    ASSERT_EQ(cbm_gbuf_delete_edges_by_type(gb, "CALLS"), 0);
    ASSERT_EQ(cbm_gbuf_edge_count(gb), EDGE_N / 2);

    /* Survivors still dedup; the deleted keys insert again, once each. */
    for (int i = 0; i < EDGE_N; i++) {
        std::string qn = "p.t" + std::to_string(i);
        int64_t tgt = cbm_gbuf_find_by_qn(gb, qn.c_str())->id;
        cbm_gbuf_insert_edge(gb, src, tgt, i % 2 == 0 ? "CALLS" : "IMPORTS", "{}");
        cbm_gbuf_insert_edge(gb, src, tgt, i % 2 == 0 ? "CALLS" : "IMPORTS", "{}");
    }
    ASSERT_EQ(cbm_gbuf_edge_count(gb), EDGE_N);

    cbm_gbuf_free(gb);
    PASS();
}

/* A worker buffer draws its ids from the shared counter, so a dense id → node
 * array in it spans the whole GLOBAL id space: 18 workers × (next power of two
 * above the highest id) × 8 B, doubling in lockstep — a 1 GB step inside one
 * memory-gate interval on a kernel-sized repo at 8M ids (upstream, 2026-09-14).
 * A worker buffer is never asked by id before the merge, so it keeps no such
 * array; the main buffer it merges into still answers by id. One node at id 2M
 * would cost a 32 MB array; the index accounting must not grow by even 1 MB. */
TEST(gbuf_worker_buffer_keeps_no_by_id_array) {
    cbm_atomic_int64 ids = (int64_t)1 << 21;
    cbm_gbuf_t *w = cbm_gbuf_new_worker("p", "/r", &ids);
    ASSERT_NOT_NULL(w);

    cbm_gbuf_mem_t before;
    cbm_gbuf_mem_stats(w, &before);
    int64_t id = cbm_gbuf_upsert_node(w, "Function", "f", "p.f", "a.c", 1, 2, "{}");
    ASSERT_TRUE(id >= ((int64_t)1 << 21));
    cbm_gbuf_mem_t after;
    cbm_gbuf_mem_stats(w, &after);
    size_t grown = after.indexes > before.indexes ? after.indexes - before.indexes : 0;
    ASSERT_TRUE(grown < ((size_t)1 << 20));

    /* The worker answers by QN, never by id, label or name. */
    ASSERT_TRUE(cbm_gbuf_find_by_id(w, id) == NULL);
    ASSERT_NOT_NULL(cbm_gbuf_find_by_qn(w, "p.f"));
    const cbm_gbuf_node_t **found = NULL;
    int found_count = -1;
    ASSERT_EQ(cbm_gbuf_find_by_label(w, "Function", &found, &found_count), 0);
    ASSERT_EQ(found_count, 0);
    ASSERT_EQ(cbm_gbuf_find_by_name(w, "f", &found, &found_count), 0);
    ASSERT_EQ(found_count, 0);

    /* Edges still dedup inside the worker, and their secondary indexes are
     * absent there but present in the main buffer after the merge. */
    int64_t other = cbm_gbuf_upsert_node(w, "Function", "g", "p.g", "a.c", 4, 5, "{}");
    cbm_gbuf_insert_edge(w, id, other, "CALLS", "{}");
    cbm_gbuf_insert_edge(w, id, other, "CALLS", "{}");
    ASSERT_EQ(cbm_gbuf_edge_count(w), 1);
    const cbm_gbuf_edge_t **edges = NULL;
    int edge_count = -1;
    ASSERT_EQ(cbm_gbuf_find_edges_by_source_type(w, id, "CALLS", &edges, &edge_count), 0);
    ASSERT_EQ(edge_count, 0);

    cbm_gbuf_t *main_gb = cbm_gbuf_new("p", "/r");
    ASSERT_NOT_NULL(main_gb);
    ASSERT_EQ(cbm_gbuf_merge(main_gb, w), 0);
    ASSERT_NOT_NULL(cbm_gbuf_find_by_id(main_gb, id));
    ASSERT_EQ(cbm_gbuf_find_by_label(main_gb, "Function", &found, &found_count), 0);
    ASSERT_EQ(found_count, 2);
    ASSERT_EQ(cbm_gbuf_find_edges_by_source_type(main_gb, id, "CALLS", &edges, &edge_count), 0);
    ASSERT_EQ(edge_count, 1);

    cbm_gbuf_free(w);
    cbm_gbuf_free(main_gb);
    PASS();
}

/* PR C1: when a Macro and a definition share a QN, the definition owns it whichever
 * line comes first; before, the later line won. C-preprocessor macros no longer get
 * here (their QN ends in "#macro" and cannot equal a definition's). Chialisp does:
 * `defmacro` / `defmac` defs are labelled Macro under a plain QN, so a macro and a
 * `defun` of one name collide in one file or in a same-stem .clsp / .clib pair. */
TEST(gbuf_upsert_definition_beats_same_qn_macro_c1) {
    cbm_gbuf_t *gb = cbm_gbuf_new("test", "/tmp");
    /* macro AFTER the function */
    cbm_gbuf_upsert_node(gb, "Function", "assert", "p.cond.assert", "cond.clsp", 742, 779, "{}");
    cbm_gbuf_upsert_node(gb, "Macro", "assert", "p.cond.assert", "cond.clsp", 781, 782, "{}");
    /* macro BEFORE the definition */
    cbm_gbuf_upsert_node(gb, "Macro", "curry", "p.util.curry", "util.clib", 464, 465, "{}");
    cbm_gbuf_upsert_node(gb, "Function", "curry", "p.util.curry", "util.clib", 3193, 3209, "{}");
    /* a macro in the smaller path (.clib sorts before .clsp) still loses */
    cbm_gbuf_upsert_node(gb, "Constant", "limit", "p.x.limit", "x.clsp", 653, 653, "{}");
    cbm_gbuf_upsert_node(gb, "Macro", "limit", "p.x.limit", "x.clib", 9, 10, "{}");
    /* two macros: the classic contract (later line wins) is unchanged */
    cbm_gbuf_upsert_node(gb, "Macro", "M", "p.m.M", "m.clib", 1, 2, "{}");
    cbm_gbuf_upsert_node(gb, "Macro", "M", "p.m.M", "m.clib", 9, 10, "{}");

    const cbm_gbuf_node_t *n = cbm_gbuf_find_by_qn(gb, "p.cond.assert");
    ASSERT_NOT_NULL(n);
    ASSERT_STR_EQ(n->label, "Function");
    ASSERT_EQ(n->start_line, 742);
    n = cbm_gbuf_find_by_qn(gb, "p.util.curry");
    ASSERT_NOT_NULL(n);
    ASSERT_STR_EQ(n->label, "Function");
    ASSERT_EQ(n->start_line, 3193);
    n = cbm_gbuf_find_by_qn(gb, "p.x.limit");
    ASSERT_NOT_NULL(n);
    ASSERT_STR_EQ(n->label, "Constant");
    ASSERT_STR_EQ(n->file_path, "x.clsp");
    n = cbm_gbuf_find_by_qn(gb, "p.m.M");
    ASSERT_NOT_NULL(n);
    ASSERT_EQ(n->start_line, 9);
    /* the label index follows the survivor: only the macro-vs-macro QN keeps one */
    const cbm_gbuf_node_t **macros = NULL;
    int macro_count = -1;
    ASSERT_EQ(cbm_gbuf_find_by_label(gb, "Macro", &macros, &macro_count), 0);
    ASSERT_EQ(macro_count, 1);
    cbm_gbuf_free(gb);
    PASS();
}

/* The parallel merge (worker gbuf -> main gbuf) applies the same rule in both
 * directions, so the survivor never depends on worker merge order. */
TEST(gbuf_merge_definition_beats_same_qn_macro_c1) {
    for (int order = 0; order < 2; order++) {
        cbm_gbuf_t *dst = cbm_gbuf_new("test", "/tmp");
        cbm_gbuf_t *src = cbm_gbuf_new("test", "/tmp");
        cbm_gbuf_t *with_fn = order == 0 ? dst : src;
        cbm_gbuf_t *with_macro = order == 0 ? src : dst;
        cbm_gbuf_upsert_node(with_fn, "Function", "f", "p.a.f", "a.clsp", 10, 20, "{}");
        cbm_gbuf_upsert_node(with_macro, "Macro", "f", "p.a.f", "a.clsp", 30, 31, "{}");
        ASSERT_EQ(cbm_gbuf_merge(dst, src), 0);
        const cbm_gbuf_node_t *n = cbm_gbuf_find_by_qn(dst, "p.a.f");
        ASSERT_NOT_NULL(n);
        ASSERT_STR_EQ(n->label, "Function");
        ASSERT_EQ(n->start_line, 10);
        cbm_gbuf_free(dst);
        cbm_gbuf_free(src);
    }
    PASS();
}


SUITE(graph_buffer) {
    RUN_TEST(gbuf_edge_dedup_keys_on_import_local_name);
    RUN_TEST(gbuf_edge_dedup_index_survives_growth_and_deletion);
    RUN_TEST(gbuf_worker_buffer_keeps_no_by_id_array);
    RUN_TEST(gbuf_secondary_indexes_grow_delete_and_reinsert);
    RUN_TEST(gbuf_delete_by_files_matches_one_by_one);
    RUN_TEST(gbuf_edge_names_the_files_that_write_it);
    /* Original tests */
    RUN_TEST(gbuf_create_free);
    RUN_TEST(gbuf_free_null);
    RUN_TEST(gbuf_upsert_node);
    RUN_TEST(gbuf_upsert_updates);
    RUN_TEST(gbuf_find_by_id);
    RUN_TEST(gbuf_find_by_label);
    RUN_TEST(gbuf_find_by_name);
    RUN_TEST(gbuf_delete_by_label);
    RUN_TEST(gbuf_insert_edge);
#ifdef CBM_ENABLE_TEST_SEAMS
    RUN_TEST(gbuf_edge_append_oom_is_not_success);
#endif
    RUN_TEST(gbuf_edge_dedup);
    RUN_TEST(gbuf_find_edges_by_source_type);
    RUN_TEST(gbuf_find_edges_by_target_type);
    RUN_TEST(gbuf_find_edges_by_type);
    RUN_TEST(gbuf_delete_edges_by_type);
    RUN_TEST(gbuf_edge_count_by_type);
    RUN_TEST(gbuf_dump_empty);
    RUN_TEST(gbuf_flush_to_store);
    RUN_TEST(gbuf_many_nodes);

    /* Node edge cases */
    RUN_TEST(gbuf_upsert_null_qn);
    RUN_TEST(gbuf_upsert_empty_qn);
    RUN_TEST(gbuf_upsert_same_qn_updates_all_fields);
    RUN_TEST(gbuf_upsert_long_qn);
    RUN_TEST(gbuf_find_by_qn_missing);
    RUN_TEST(gbuf_find_by_id_missing);
    RUN_TEST(gbuf_find_by_label_no_matches);
    RUN_TEST(gbuf_find_by_name_multiple);
    RUN_TEST(gbuf_delete_by_label_cascades_edges);
    RUN_TEST(gbuf_node_count_empty);
    RUN_TEST(gbuf_upsert_100_nodes_stress);

    /* Edge edge cases */
    RUN_TEST(gbuf_edge_nonexistent_endpoints);
    RUN_TEST(gbuf_edge_dedup_merges_properties);
    RUN_TEST(gbuf_edge_count_empty);
    RUN_TEST(gbuf_edge_count_by_type_missing);
    RUN_TEST(gbuf_delete_edges_preserves_other_types);
    RUN_TEST(gbuf_find_edges_by_target_type_multiple);

    /* Merge tests */
    RUN_TEST(gbuf_merge_overlapping_qns);
    RUN_TEST(gbuf_merge_edge_dedup);
    RUN_TEST(gbuf_merge_empty_src_into_populated_dst);
    RUN_TEST(gbuf_merge_populated_src_into_empty_dst);
    RUN_TEST(gbuf_merge_null_args);

    /* Flush/merge-into-store tests */
    RUN_TEST(gbuf_flush_to_store_null);
    RUN_TEST(gbuf_flush_verify_store_data);
    RUN_TEST(gbuf_merge_into_store_preserves);
    RUN_TEST(gbuf_flush_skips_orphan_edges);

    /* Edge property merge determinism */
    RUN_TEST(gbuf_edge_props_merge_is_order_independent);
    RUN_TEST(gbuf_edge_props_merge_prefers_higher_confidence);
    RUN_TEST(gbuf_edge_props_unreadable_confidence_does_not_displace_absent);
    RUN_TEST(gbuf_calls_edge_keeps_earliest_call_site);
    RUN_TEST(gbuf_calls_edge_confidence_outranks_line);
    RUN_TEST(gbuf_edge_props_merge_keeps_existing_on_empty);
    RUN_TEST(gbuf_call_lines_survive_order_and_worker_merge);
    RUN_TEST(gbuf_call_lines_keep_site_when_metadata_has_no_line);

    /* Canonical ordering */
    RUN_TEST(gbuf_canonicalize_erases_insertion_order);
    RUN_TEST(gbuf_canonicalize_null_safe);

    /* Shared ID tests */
    RUN_TEST(gbuf_shared_ids_unique);
    RUN_TEST(gbuf_shared_ids_null_fallback);
    RUN_TEST(gbuf_next_id_set_next_id_roundtrip);
    RUN_TEST(gbuf_next_id_null_safe);

    /* Publish failure reporting */
    RUN_TEST(gbuf_dump_failure_logs_reason);
    RUN_TEST(gbuf_upsert_definition_beats_same_qn_macro_c1);
    RUN_TEST(gbuf_merge_definition_beats_same_qn_macro_c1);
}
