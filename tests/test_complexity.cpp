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
#include "lsp/lsp_name_rows.h"
#include "lsp/lsp_work.h"
#include "lsp/type_registry.h"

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

/* ── Upstream 782c1e9b: the top-level object of a malformed JSON file ────
 * It parses into one flat ERROR root that holds every token, and the module
 * description's search for a top-level object walked that root by index. */
static const char *cx_line_json_open_array(char *out, size_t cap, int i) {
    (void)i;
    snprintf(out, cap, "[");
    return out;
}
static const char *cx_line_json_open_array_object(char *out, size_t cap, int i) {
    (void)i;
    snprintf(out, cap, "[{\"\":");
    return out;
}
TEST(complexity_json_toplevel_object_lookup_is_linear) {
    uint64_t arrays_base = 0;
    uint64_t objects_base = 0;
    double arrays = cx_extract_ratio(CBM_LANG_JSON, "open_arrays.json", "", cx_line_json_open_array,
                                     "", &arrays_base);
    double objects = cx_extract_ratio(CBM_LANG_JSON, "open_objects.json", "",
                                      cx_line_json_open_array_object, "", &objects_base);
    /* Non-vacuous: every token of the flat root was stepped over at least once. */
    ASSERT_GTE(arrays_base, (uint64_t)CX_BINDING_LINES);
    ASSERT_GTE(objects_base, (uint64_t)CX_BINDING_LINES * 4);
    ASSERT_TRUE(arrays >= CX_RATIO_LO && arrays <= CX_RATIO_HI);
    ASSERT_TRUE(objects >= CX_RATIO_LO && objects <= CX_RATIO_HI);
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

/* ── Upstream 835c806d: language passes find imports and registrations by name ──
 * Extraction runs the file's own language pass in-process. Its searches of the
 * import table and the registry charge lsp_work.h, one step per row compared or
 * copied, so a pass that searches per definition or per use shows about 4x when
 * the rows double, and one that asks by name about 2x. */
static uint64_t cx_fnv(uint64_t hash, const char *text) {
    for (const char *at = text ? text : "\x01"; *at; at++)
        hash = (hash ^ (unsigned char)*at) * UINT64_C(0x100000001B3);
    return (hash ^ 0xff) * UINT64_C(0x100000001B3);
}

/* What the pass resolved, in order: a change of answer changes this digest. */
static uint64_t cx_resolved_digest(const CBMResolvedCallArray *calls) {
    uint64_t hash = UINT64_C(0xcbf29ce484222325);
    for (int i = 0; i < calls->count; i++) {
        const CBMResolvedCall *call = &calls->items[i];
        char numbers[64];
        snprintf(numbers, sizeof(numbers), "%u:%.3f", call->source_byte, (double)call->confidence);
        hash = cx_fnv(hash, call->caller_qn);
        hash = cx_fnv(hash, call->callee_qn);
        hash = cx_fnv(hash, call->strategy);
        hash = cx_fnv(hash, call->reason);
        hash = cx_fnv(hash, numbers);
    }
    return hash;
}

static uint64_t cx_lsp_steps_of(CBMLanguage language, const char *path, const char *source,
                                int *resolved, uint64_t *digest) {
    (void)cbm_lsp_work_take();
    CBMFileResult *result =
        cbm_extract_file(source, (int)strlen(source), language, "test", path, 0, NULL, NULL);
    uint64_t work = cbm_lsp_work_take();
    *resolved = result ? result->resolved_calls.count : -1;
    *digest = result ? cx_resolved_digest(&result->resolved_calls) : 0;
    if (!result || result->lsp_skipped)
        work = 0;
    if (result)
        cbm_free_result(result);
    return work;
}

static uint64_t cx_extract_lsp_steps(CBMLanguage language, const char *path, const char *head,
                                     CxLineFn line, const char *tail, int lines, int *resolved,
                                     uint64_t *digest) {
    char *source = cx_lines_text(head, line, tail, lines);
    if (!source)
        return 0;
    uint64_t work = cx_lsp_steps_of(language, path, source, resolved, digest);
    free(source);
    return work;
}

/* Steps at twice the rows over steps at `lines` rows; *base gets the latter. */
static double cx_pass_ratio_at(CBMLanguage language, const char *path, const char *head,
                               CxLineFn line, const char *tail, int lines, uint64_t *base) {
    int resolved[2];
    uint64_t digest[2];
    uint64_t first =
        cx_extract_lsp_steps(language, path, head, line, tail, lines, &resolved[0], &digest[0]);
    uint64_t second =
        cx_extract_lsp_steps(language, path, head, line, tail, lines * 2, &resolved[1], &digest[1]);
    double ratio = cx_ratio((double)second, (double)first);
    printf("    %s lsp steps %llu -> %llu (ratio %.2f); resolved %d/%016llx, %d/%016llx\n", path,
           (unsigned long long)first, (unsigned long long)second, ratio, resolved[0],
           (unsigned long long)digest[0], resolved[1], (unsigned long long)digest[1]);
    *base = first;
    return ratio;
}

static double cx_pass_ratio(CBMLanguage language, const char *path, const char *head, CxLineFn line,
                            const char *tail, uint64_t *base) {
    return cx_pass_ratio_at(language, path, head, line, tail, CX_BINDING_LINES, base);
}

/* The table says the same whichever way a name is found. */
TEST(complexity_name_rows_answer_as_a_scan_does) {
    enum { COUNT = 64 };
    const char *names[COUNT];
    char storage[COUNT][8];
    for (int i = 0; i < COUNT; i++) {
        snprintf(storage[i], sizeof(storage[i]), "n%d", i % 7);
        names[i] = i % 11 == 5 ? NULL : storage[i];
    }
    CBMArena arena;
    cbm_arena_init(&arena);
    CBMNameRows rows;
    memset(&rows, 0, sizeof(rows));
    bool same = true;
    bool chained = false;
    /* Both short of the threshold and past it; the table may grow between questions. */
    for (int count = 1; count <= COUNT; count++) {
        for (int v = 0; v < 8; v++) {
            char name[8];
            snprintf(name, sizeof(name), "n%d", v);
            int expected = -1;
            for (int i = 0; i < count && expected < 0; i++)
                if (names[i] && !strcmp(names[i], name))
                    expected = i;
            int got = cbm_name_rows_first(&rows, &arena, names, count, name);
            chained = chained || cbm_name_rows_chained(&rows, count);
            while (same && expected >= 0) {
                same = got == expected;
                int after = -1;
                for (int i = expected + 1; i < count && after < 0; i++)
                    if (names[i] && !strcmp(names[i], name))
                        after = i;
                got = cbm_name_rows_next(&rows, names, count, name, got);
                expected = after;
            }
            same = same && got == -1;
        }
    }
    cbm_arena_destroy(&arena);
    ASSERT_TRUE(chained);
    ASSERT_TRUE(same);
    PASS();
}

/* An arena that cannot allocate leaves every question to the scan, with the same answers. */
TEST(complexity_name_rows_fall_back_to_the_scan_without_memory) {
    enum { COUNT = 40 };
    const char *names[COUNT];
    char storage[COUNT][8];
    for (int i = 0; i < COUNT; i++) {
        snprintf(storage[i], sizeof(storage[i]), "n%d", i % 5);
        names[i] = storage[i];
    }
    CBMArena closed;
    memset(&closed, 0, sizeof(closed)); /* a zeroed arena hands out nothing */
    CBMNameRows rows;
    memset(&rows, 0, sizeof(rows));
    int got = cbm_name_rows_first(&rows, &closed, names, COUNT, "n3");
    ASSERT_EQ(got, 3);
    ASSERT_TRUE(rows.failed);
    ASSERT_EQ(cbm_name_rows_next(&rows, names, COUNT, "n3", got), 8);
    ASSERT_EQ(cbm_name_rows_first(&rows, &closed, names, COUNT, "missing"), -1);
    PASS();
}

/* The tail index must answer what the scan answers, duplicates and later indexes included. */
static int cx_type_row(const CBMTypeRegistry *reg, const char *name) {
    const CBMRegisteredType *found = cbm_registry_lookup_type(reg, name);
    return found ? (int)(found - reg->types) : -1;
}
static int cx_func_row(const CBMTypeRegistry *reg, const char *name) {
    const CBMRegisteredFunc *found = cbm_registry_lookup_func(reg, name);
    return found ? (int)(found - reg->funcs) : -1;
}
TEST(complexity_registry_tail_answers_as_a_scan_does) {
    enum { ROWS = 600, NAMES = 250, INDEX_AT = 200, PROBE_STEP = 37 };
    CBMArena arena, tail_arena, idx_arena;
    cbm_arena_init(&arena);
    cbm_arena_init(&tail_arena);
    cbm_arena_init(&idx_arena);
    CBMTypeRegistry with, without;
    cbm_registry_init(&with, &arena);
    cbm_registry_init(&without, &arena);
    with.tail_arena = &tail_arena;
    bool memo_used = false;
    bool func_memo_used = false;
    for (int i = 0; i < ROWS; i++) {
        char name[CX_BINDING_LINE_ROOM];
        snprintf(name, sizeof(name), "t%d", i % NAMES);
        const char *qn = cbm_arena_strdup(&arena, name);
        CBMRegisteredType type;
        memset(&type, 0, sizeof(type));
        type.qualified_name = qn;
        type.short_name = qn;
        CBMRegisteredFunc func;
        memset(&func, 0, sizeof(func));
        func.qualified_name = qn;
        func.short_name = qn;
        /* Every seventh function also answers to a family name, as C++ overloads do. */
        if (i % 7 == 3) {
            char family[CX_BINDING_LINE_ROOM];
            snprintf(family, sizeof(family), "t%d", (i + 11) % NAMES);
            func.lookup_qn = cbm_arena_strdup(&arena, family);
        }
        cbm_registry_add_type(&with, type);
        cbm_registry_add_type(&without, type);
        cbm_registry_add_func(&with, func);
        cbm_registry_add_func(&without, func);
        if (i == INDEX_AT) {
            cbm_registry_finalize_into(&with, &idx_arena);
            cbm_registry_finalize_into(&without, &idx_arena);
        }
        memo_used = memo_used || with.type_tail.synced > with.type_tail.start;
        func_memo_used = func_memo_used || with.func_tail.synced > with.func_tail.start;
        for (int probe = 0; probe < NAMES + PROBE_STEP; probe += PROBE_STEP) {
            char ask[CX_BINDING_LINE_ROOM];
            snprintf(ask, sizeof(ask), "t%d", probe);
            ASSERT_EQ(cx_type_row(&with, ask), cx_type_row(&without, ask));
            ASSERT_EQ(cx_func_row(&with, ask), cx_func_row(&without, ask));
            const CBMRegisteredType *own_with = cbm_registry_first_own_type(&with, ask);
            const CBMRegisteredType *own_without = cbm_registry_first_own_type(&without, ask);
            ASSERT_EQ(own_with ? (int)(own_with - with.types) : -1,
                      own_without ? (int)(own_without - without.types) : -1);
            const CBMRegisteredFunc *fn_with = cbm_registry_first_own_func(&with, ask);
            const CBMRegisteredFunc *fn_without = cbm_registry_first_own_func(&without, ask);
            ASSERT_EQ(fn_with ? (int)(fn_with - with.funcs) : -1,
                      fn_without ? (int)(fn_without - without.funcs) : -1);
            /* first_own_func matches the qualified name only, whatever the tail memo holds. */
            int scan = -1;
            for (int r = 0; r < without.func_count && scan < 0; r++)
                if (!strcmp(without.funcs[r].qualified_name, ask))
                    scan = r;
            ASSERT_EQ(fn_with ? (int)(fn_with - with.funcs) : -1, scan);
        }
    }
    ASSERT_TRUE(memo_used);
    ASSERT_TRUE(func_memo_used);
    cbm_arena_destroy(&idx_arena);
    cbm_arena_destroy(&tail_arena);
    cbm_arena_destroy(&arena);
    PASS();
}

/* Python's own pass copied its import table on every import. */
static const char *cx_line_py_import_pair(char *out, size_t cap, int i) {
    snprintf(out, cap, "import pkg_%d.part\nfrom mod_%d import name_%d\nname_%d()\n", i, i, i, i);
    return out;
}
TEST(complexity_python_pass_import_table_is_linear) {
    uint64_t base = 0;
    double ratio =
        cx_pass_ratio(CBM_LANG_PYTHON, "pairs.py", "", cx_line_py_import_pair, "", &base);
    ASSERT_GTE(base, (uint64_t)CX_BINDING_LINES);
    ASSERT_TRUE(ratio >= CX_RATIO_LO && ratio <= CX_RATIO_HI);
    PASS();
}

/* Imports, then a use of each: every use scanned the imports. */
typedef struct {
    CBMLanguage language;
    const char *path, *head, *imported, *middle, *used, *tail;
} CxImportShape;

static void cx_append_row(char *source, size_t room, size_t *length, const char *format, int i) {
    /* Each format names its row number once or twice. */
    *length += (size_t)snprintf(source + *length, room - *length, format, i, i);
}

static uint64_t cx_import_shape_steps(const CxImportShape *shape, int lines, int *resolved,
                                      uint64_t *digest) {
    size_t room = strlen(shape->head) + strlen(shape->middle) + strlen(shape->tail) +
                  (size_t)lines * CX_BINDING_LINE_ROOM * 2 + 1;
    char *source = (char *)malloc(room);
    if (!source)
        return 0;
    size_t length = (size_t)snprintf(source, room, "%s", shape->head);
    for (int i = 0; i < lines; i++)
        cx_append_row(source, room, &length, shape->imported, i);
    length += (size_t)snprintf(source + length, room - length, "%s", shape->middle);
    for (int i = 0; i < lines; i++)
        cx_append_row(source, room, &length, shape->used, i);
    (void)snprintf(source + length, room - length, "%s", shape->tail);
    uint64_t work = cx_lsp_steps_of(shape->language, shape->path, source, resolved, digest);
    free(source);
    return work;
}

static double cx_import_shape_ratio(const CxImportShape *shape, int lines, uint64_t *base) {
    int resolved[2];
    uint64_t digest[2];
    uint64_t first = cx_import_shape_steps(shape, lines, &resolved[0], &digest[0]);
    uint64_t second = cx_import_shape_steps(shape, lines * 2, &resolved[1], &digest[1]);
    double ratio = cx_ratio((double)second, (double)first);
    printf("    %s lsp steps %llu -> %llu (ratio %.2f); resolved %d/%016llx, %d/%016llx\n",
           shape->path, (unsigned long long)first, (unsigned long long)second, ratio, resolved[0],
           (unsigned long long)digest[0], resolved[1], (unsigned long long)digest[1]);
    *base = first;
    return ratio;
}

static bool cx_import_shape_is_linear(const CxImportShape *shape, int lines) {
    uint64_t base = 0;
    double ratio = cx_import_shape_ratio(shape, lines, &base);
    return base >= (uint64_t)lines && ratio >= CX_RATIO_LO && ratio <= CX_RATIO_HI;
}

TEST(complexity_import_uses_are_linear) {
    static const CxImportShape shapes[] = {
        {CBM_LANG_GO, "uses.go", "package p\nimport (\n", "\tq%d \"example.com/q%d\"\n",
         ")\nfunc F() {\n", "\tq%d.G()\n", "}\n"},
        {CBM_LANG_JAVA, "Uses.java", "", "import p.q%d.R%d;\n", "public class Uses { void f() {\n",
         "  R%d.call();\n", "} }\n"},
        {CBM_LANG_KOTLIN, "uses.kt", "package p\n", "import q.r%d.S%d\n", "fun f() {\n",
         "  S%d.call()\n", "}\n"},
        {CBM_LANG_TYPESCRIPT, "uses.ts", "", "import { n_%d } from './m_%d';\n", "", "n_%d();\n",
         ""},
        {CBM_LANG_JAVASCRIPT, "uses.js", "", "import { n_%d } from './m_%d.js';\n", "",
         "n_%d();\n", ""},
        {CBM_LANG_RUST, "uses.rs", "", "use crate::m%d::f%d;\n", "fn run() {\n", "    f%d();\n",
         "}\n"},
        {CBM_LANG_PHP, "uses.php", "<?php\nnamespace App;\n", "use Lib\\A%d;\n",
         "function f() {\n", "  A%d::go();\n", "}\n"},
    };
    bool all = true;
    for (size_t i = 0; i < sizeof(shapes) / sizeof(shapes[0]); i++)
        all = cx_import_shape_is_linear(&shapes[i], CX_BINDING_LINES) && all;
    ASSERT_TRUE(all);
    PASS();
}

/* Each call also does work that does not grow with the file (it asks the standard
 * library), so the static imports' scan only dominates at a larger size. */
TEST(complexity_java_static_import_uses_are_linear) {
    enum { STATIC_IMPORT_LINES = 4500 };
    static const CxImportShape shape = {CBM_LANG_JAVA,
                                        "Statics.java",
                                        "",
                                        "import static p.Q%d.m%d;\n",
                                        "public class Statics { void f() {\n",
                                        "  m%d();\n",
                                        "} }\n"};
    ASSERT_TRUE(cx_import_shape_is_linear(&shape, STATIC_IMPORT_LINES));
    PASS();
}

/* Go's own pass looked for each method's receiver among all the file's types, and
 * patched each alias, interface and struct after a scan of the registry. */
static const char *cx_line_go_types(char *out, size_t cap, int i) {
    snprintf(out, cap,
             "type T%d struct{ A int }\ntype U%d = T%d\ntype I%d interface{ M%d() int }\n"
             "func (t T%d) M%d() int { return t.A }\n",
             i, i, i, i, i, i, i);
    return out;
}
TEST(complexity_go_pass_registration_is_linear) {
    uint64_t base = 0;
    double ratio =
        cx_pass_ratio(CBM_LANG_GO, "types.go", "package p\n", cx_line_go_types, "", &base);
    ASSERT_GTE(base, (uint64_t)CX_BINDING_LINES);
    ASSERT_TRUE(ratio >= CX_RATIO_LO && ratio <= CX_RATIO_HI);
    PASS();
}

/* Each generic function patched the first registration of its name after a scan.
 * The scan also covered the Go stdlib's functions, a fixed cost per question, so
 * the file's own rows only dominate at a larger size. */
static const char *cx_line_go_generic(char *out, size_t cap, int i) {
    snprintf(out, cap, "func F%d[T any](a T) T { return a }\n", i);
    return out;
}
TEST(complexity_go_generic_registration_is_linear) {
    enum { GENERIC_LINES = 4500 };
    uint64_t base = 0;
    double ratio = cx_pass_ratio_at(CBM_LANG_GO, "generic.go", "package p\n", cx_line_go_generic,
                                    "", GENERIC_LINES, &base);
    ASSERT_GTE(base, (uint64_t)GENERIC_LINES);
    ASSERT_TRUE(ratio >= CX_RATIO_LO && ratio <= CX_RATIO_HI);
    PASS();
}

/* Java's own pass looked for each class among all registered types to fill its
 * bases and fields, and for each method among all registered functions. */
static const char *cx_line_java_class(char *out, size_t cap, int i) {
    snprintf(out, cap, "class C%d extends B { int f; void m(int a) { } }\n", i);
    return out;
}
TEST(complexity_java_class_registration_is_linear) {
    uint64_t base = 0;
    double ratio = cx_pass_ratio(CBM_LANG_JAVA, "Classes.java", "", cx_line_java_class, "", &base);
    ASSERT_GTE(base, (uint64_t)CX_BINDING_LINES);
    ASSERT_TRUE(ratio >= CX_RATIO_LO && ratio <= CX_RATIO_HI);
    PASS();
}

/* A type name no import explains looked through every registered type. */
static const char *cx_line_java_unknown_type(char *out, size_t cap, int i) {
    snprintf(out, cap, "class A%d { Unknown%d field; Unknown%d get() { return field; } }\n", i, i,
             i);
    return out;
}
TEST(complexity_java_short_name_fallback_is_linear) {
    uint64_t base = 0;
    double ratio =
        cx_pass_ratio(CBM_LANG_JAVA, "Types.java", "", cx_line_java_unknown_type, "", &base);
    ASSERT_GTE(base, (uint64_t)CX_BINDING_LINES);
    ASSERT_TRUE(ratio >= CX_RATIO_LO && ratio <= CX_RATIO_HI);
    PASS();
}

/* A file of classes: each one's registration looked at all that were registered before. */
static const char *cx_line_kotlin_class(char *out, size_t cap, int i) {
    snprintf(out, cap, "class C%d { val x: Int = 1\n fun f(a: Int): Int = a }\n", i);
    return out;
}
TEST(complexity_kotlin_class_registration_is_linear) {
    uint64_t base = 0;
    double ratio = cx_pass_ratio(CBM_LANG_KOTLIN, "classes.kt", "package p\n", cx_line_kotlin_class,
                                 "", &base);
    ASSERT_GTE(base, (uint64_t)CX_BINDING_LINES);
    ASSERT_TRUE(ratio >= CX_RATIO_LO && ratio <= CX_RATIO_HI);
    PASS();
}

/* TypeScript's own pass listed each type's methods by scanning every function,
 * and patched each class, alias, JSDoc signature and inferred return after a
 * scan of the registry. */
static const char *cx_line_ts_class(char *out, size_t cap, int i) {
    snprintf(out, cap,
             "export class C%d { x: number = 1; m(a: number): number { return a; } }\n"
             "type A%d = C%d;\n",
             i, i, i);
    return out;
}
TEST(complexity_ts_class_registration_is_linear) {
    uint64_t base = 0;
    double ratio =
        cx_pass_ratio(CBM_LANG_TYPESCRIPT, "classes.ts", "", cx_line_ts_class, "", &base);
    ASSERT_GTE(base, (uint64_t)CX_BINDING_LINES);
    ASSERT_TRUE(ratio >= CX_RATIO_LO && ratio <= CX_RATIO_HI);
    PASS();
}
static const char *cx_line_js_function_pair(char *out, size_t cap, int i) {
    snprintf(out, cap,
             "/** @returns {number} */\nfunction f_%d(a) { return g_%d(a); }\n"
             "function g_%d(b) { return b; }\n",
             i, i, i);
    return out;
}
TEST(complexity_js_pass_registry_lookups_are_linear) {
    uint64_t base = 0;
    double ratio = cx_pass_ratio(CBM_LANG_JAVASCRIPT, "pairs.js", "export {};\n",
                                 cx_line_js_function_pair, "", &base);
    ASSERT_GTE(base, (uint64_t)CX_BINDING_LINES);
    ASSERT_TRUE(ratio >= CX_RATIO_LO && ratio <= CX_RATIO_HI);
    PASS();
}

/* Rust's registry build looked up each impl method's receiver, trait and free
 * function among every registered type or function. */
static const char *cx_line_rust_items(char *out, size_t cap, int i) {
    snprintf(out, cap,
             "pub trait T%d { fn m(&self); }\nimpl S%d { pub fn n(&self) -> i32 { 1 } }\n"
             "fn f%d() -> i32 { 1 }\n",
             i, i, i);
    return out;
}
TEST(complexity_rust_pass_registration_is_linear) {
    uint64_t base = 0;
    double ratio = cx_pass_ratio(CBM_LANG_RUST, "items.rs", "", cx_line_rust_items, "", &base);
    ASSERT_GTE(base, (uint64_t)CX_BINDING_LINES);
    ASSERT_TRUE(ratio >= CX_RATIO_LO && ratio <= CX_RATIO_HI);
    PASS();
}

/* C#'s own pass patched each method's return type, and each class's fields,
 * after a scan of every registered function or type. The classes sit in
 * namespace blocks of a hundred: the fork's method walk keeps a fixed stack of
 * 512 and skips the children of a wider node, so one flat list would not grow. */
enum { CX_CS_CLASS_GROUP = 100 };
static const char *cx_line_csharp_methods(char *out, size_t cap, int i) {
    int at = 0;
    if (i > 0 && i % CX_CS_CLASS_GROUP == 0)
        at = snprintf(out, cap, "}\nnamespace N%d {\n", i / CX_CS_CLASS_GROUP);
    snprintf(out + at, cap - (size_t)at,
             "class C%d { public int X; int F(int a) { return a; } int G() { return 1; } "
             "int H() { return 1; } }\n",
             i);
    return out;
}
TEST(complexity_csharp_pass_registration_is_linear) {
    uint64_t base = 0;
    double ratio = cx_pass_ratio_at(CBM_LANG_CSHARP, "methods.cs", "namespace N0 {\n",
                                    cx_line_csharp_methods, "}\n", 3000, &base);
    ASSERT_GTE(base, (uint64_t)3000);
    ASSERT_TRUE(ratio >= CX_RATIO_LO && ratio <= CX_RATIO_HI);
    PASS();
}

/* A call to a name nothing declares looked through every registered function. */
static const char *cx_line_php_unknown_call(char *out, size_t cap, int i) {
    snprintf(out, cap, "function f_%d() { return g_%d(); }\n", i, i);
    return out;
}
TEST(complexity_php_short_name_fallback_is_linear) {
    uint64_t base = 0;
    double ratio =
        cx_pass_ratio(CBM_LANG_PHP, "calls.php", "<?php\n", cx_line_php_unknown_call, "", &base);
    ASSERT_GTE(base, (uint64_t)CX_BINDING_LINES);
    ASSERT_TRUE(ratio >= CX_RATIO_LO && ratio <= CX_RATIO_HI);
    PASS();
}

/* Each method's declared or documented return type patched its registration after
 * a scan of every registered function. The classes sit in namespace blocks of a
 * hundred: the class walk's fixed stack skips the children of a node wider than
 * it holds, so one flat list would not grow. */
enum { CX_PHP_CLASS_GROUP = 100 };
static const char *cx_line_php_returns(char *out, size_t cap, int i) {
    int at = 0;
    if (i > 0 && i % CX_PHP_CLASS_GROUP == 0)
        at = snprintf(out, cap, "}\nnamespace N%d {\n", i / CX_PHP_CLASS_GROUP);
    snprintf(out + at, cap - (size_t)at,
             "class C%d { function m(): int { return 1; }\n/** @return int */\n"
             "function n() { return 1; } }\n",
             i);
    return out;
}
TEST(complexity_php_method_returns_are_linear) {
    uint64_t base = 0;
    double ratio = cx_pass_ratio(CBM_LANG_PHP, "returns.php", "<?php\nnamespace N0 {\n",
                                 cx_line_php_returns, "}\n", &base);
    ASSERT_GTE(base, (uint64_t)CX_BINDING_LINES);
    ASSERT_TRUE(ratio >= CX_RATIO_LO && ratio <= CX_RATIO_HI);
    PASS();
}

#endif /* CBM_ENABLE_TEST_SEAMS */

SUITE(complexity) {
#ifdef CBM_ENABLE_TEST_SEAMS
    RUN_TEST(complexity_doc_lookup_keeps_a_wide_root_cached);
    RUN_TEST(complexity_json_toplevel_object_lookup_is_linear);
    RUN_TEST(complexity_go_route_bindings_are_near_linear);
    RUN_TEST(complexity_name_rows_answer_as_a_scan_does);
    RUN_TEST(complexity_name_rows_fall_back_to_the_scan_without_memory);
    RUN_TEST(complexity_registry_tail_answers_as_a_scan_does);
    RUN_TEST(complexity_python_pass_import_table_is_linear);
    RUN_TEST(complexity_import_uses_are_linear);
    RUN_TEST(complexity_java_static_import_uses_are_linear);
    RUN_TEST(complexity_go_pass_registration_is_linear);
    RUN_TEST(complexity_go_generic_registration_is_linear);
    RUN_TEST(complexity_java_class_registration_is_linear);
    RUN_TEST(complexity_java_short_name_fallback_is_linear);
    RUN_TEST(complexity_kotlin_class_registration_is_linear);
    RUN_TEST(complexity_ts_class_registration_is_linear);
    RUN_TEST(complexity_js_pass_registry_lookups_are_linear);
    RUN_TEST(complexity_rust_pass_registration_is_linear);
    RUN_TEST(complexity_csharp_pass_registration_is_linear);
    RUN_TEST(complexity_php_short_name_fallback_is_linear);
    RUN_TEST(complexity_php_method_returns_are_linear);
#endif
}
