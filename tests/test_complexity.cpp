/*
 * test_complexity.cpp — growth guards for extraction and LSP work.
 *
 * Ported from upstream tests/test_complexity.c (0a61c594, d5ff4229, 835c806d).
 * Each test extracts one generated file at a size and at twice that size and
 * compares counted work (lsp/lsp_work.h), never time: work that grows linearly
 * shows about 2x, a scan per row about 4x. Seam builds only: product builds
 * compile the counters out.
 */
#include "test_framework.h"
#include "cbm.h"
#include "lsp/lsp_work.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef CBM_ENABLE_TEST_SEAMS

#define CX_RATIO_LO 1.45
#define CX_RATIO_HI 2.75

enum { CX_BINDING_LINES = 1500, CX_BINDING_LINE_ROOM = 160 };

typedef const char *(*CxLineFn)(char *out, size_t cap, int i);

static double cx_ratio(double num, double den) {
    return den > 0.0 ? num / den : 0.0;
}

static char *cx_lines_text(const char *head, CxLineFn line, const char *tail, int lines) {
    size_t room = strlen(head) + strlen(tail) + (size_t)lines * CX_BINDING_LINE_ROOM + 1;
    char *source = (char *)malloc(room);
    if (!source)
        return NULL;
    size_t length = (size_t)snprintf(source, room, "%s", head);
    for (int i = 0; i < lines; i++) {
        char row[CX_BINDING_LINE_ROOM];
        length += (size_t)snprintf(source + length, room - length, "%s", line(row, sizeof(row), i));
    }
    (void)snprintf(source + length, room - length, "%s", tail);
    return source;
}

/* Syntax steps (CBM_SYNTAX_WORK) of extracting the shape with `lines` rows; 0 on failure. */
static uint64_t cx_extract_syntax_work(CBMLanguage language, const char *path, const char *head,
                                       CxLineFn line, const char *tail, int lines) {
    char *source = cx_lines_text(head, line, tail, lines);
    if (!source)
        return 0;
    (void)cbm_syntax_work_take();
    CBMFileResult *result =
        cbm_extract_file(source, (int)strlen(source), language, "test", path, 0, NULL, NULL);
    uint64_t work = cbm_syntax_work_take();
    if (!result)
        work = 0;
    else
        cbm_free_result(result);
    free(source);
    return work;
}

/* Work at twice the rows over work at CX_BINDING_LINES rows; *base gets the latter. */
static double cx_extract_ratio(CBMLanguage language, const char *path, const char *head,
                               CxLineFn line, const char *tail, uint64_t *base) {
    uint64_t first = cx_extract_syntax_work(language, path, head, line, tail, CX_BINDING_LINES);
    uint64_t second =
        cx_extract_syntax_work(language, path, head, line, tail, CX_BINDING_LINES * 2);
    double ratio = cx_ratio((double)second, (double)first);
    printf("    %s syntax steps %llu -> %llu (ratio %.2f)\n", path, (unsigned long long)first,
           (unsigned long long)second, ratio);
    *base = first;
    return ratio;
}

/* ── Upstream 0a61c594: the doc memo keeps a wide root cached ───────────
 * A definition's parent comes through a short list of cached children; the
 * wide root has to stay on that list while its narrow children come and go,
 * or it is listed again every few definitions. */
static const char *cx_line_erlang_function(char *out, size_t cap, int i) {
    snprintf(out, cap, "%% doc %d\nf_%d(A) -> g_%d(A).\ng_%d(B) -> B.\n", i, i, i, i);
    return out;
}
TEST(complexity_doc_lookup_keeps_a_wide_root_cached) {
    uint64_t base = 0;
    double ratio = cx_extract_ratio(CBM_LANG_ERLANG, "funcs.erl", "-module(m).\n",
                                    cx_line_erlang_function, "", &base);
    ASSERT_GTE(base, (uint64_t)CX_BINDING_LINES);
    ASSERT_TRUE(ratio >= CX_RATIO_LO && ratio <= CX_RATIO_HI);
    PASS();
}

/* ── Upstream d5ff4229: Go route bindings ───────────────────────────────
 * For every route call the receiver's binding was found by walking back over
 * all earlier statements in the block. A block's bindings are now read once;
 * each question is a binary search. A receiver that is a parameter (no
 * binding at all), a local bound once, and a group bound per route. */
static const char *cx_line_go_route(char *out, size_t cap, int i) {
    snprintf(out, cap, "  r.GET(\"/p%d\", h)\n", i);
    return out;
}
static const char *cx_line_go_group(char *out, size_t cap, int i) {
    snprintf(out, cap, "  g%d := r.Group(\"/g%d\")\n  g%d.GET(\"/x\", h)\n", i, i, i);
    return out;
}
TEST(complexity_go_route_bindings_are_near_linear) {
    static const char head_param[] = "package main\nimport \"github.com/gin-gonic/gin\"\n"
                                     "func h(c *gin.Context) {}\n"
                                     "func routes(r *gin.Engine) {\n";
    static const char head_local[] = "package main\nimport \"github.com/gin-gonic/gin\"\n"
                                     "func h(c *gin.Context) {}\n"
                                     "func main() {\n  r := gin.Default()\n";
    uint64_t param_base = 0, local_base = 0, group_base = 0;
    double param_ratio =
        cx_extract_ratio(CBM_LANG_GO, "param.go", head_param, cx_line_go_route, "}\n", &param_base);
    double local_ratio =
        cx_extract_ratio(CBM_LANG_GO, "local.go", head_local, cx_line_go_route, "}\n", &local_base);
    double group_ratio =
        cx_extract_ratio(CBM_LANG_GO, "group.go", head_local, cx_line_go_group, "}\n", &group_base);
    ASSERT_GTE(param_base, (uint64_t)CX_BINDING_LINES);
    ASSERT_GTE(local_base, (uint64_t)CX_BINDING_LINES);
    ASSERT_GTE(group_base, (uint64_t)CX_BINDING_LINES);
    ASSERT_TRUE(param_ratio >= CX_RATIO_LO && param_ratio <= CX_RATIO_HI);
    ASSERT_TRUE(local_ratio >= CX_RATIO_LO && local_ratio <= CX_RATIO_HI);
    ASSERT_TRUE(group_ratio >= CX_RATIO_LO && group_ratio <= CX_RATIO_HI);
    PASS();
}

#endif /* CBM_ENABLE_TEST_SEAMS */

SUITE(complexity) {
#ifdef CBM_ENABLE_TEST_SEAMS
    RUN_TEST(complexity_doc_lookup_keeps_a_wide_root_cached);
    RUN_TEST(complexity_go_route_bindings_are_near_linear);
#endif
}
