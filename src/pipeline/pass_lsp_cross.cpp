/*
 * pass_lsp_cross.c — Cross-file LSP type-aware call resolution pass.
 *
 * See pass_lsp_cross.h for the high-level contract. This file is the
 * pipeline glue that converts the existing per-file extraction state
 * (CBMDefinition / CBMImport / IMPORTS-edge gbuf state) into the input
 * shape each language LSP's cbm_run_X_lsp_cross expects, then merges
 * the resulting CBMResolvedCall entries back into per-file results.
 *
 * The pass is a no-op for any file whose CBMFileResult is missing or
 * whose language has no cross-file LSP entry registered (e.g. Rust /
 * Java today). Per-LSP emit functions dedup against entries already in
 * resolved_calls, so this pass is also idempotent — safe to invoke
 * multiple times if the pipeline gains a re-run path later.
 */
#include "pipeline/pass_lsp_cross.h"
#include "pipeline/pipeline_internal.h"
#include "pipeline/lsp_resolve.h"
#include "lsp/go_lsp.h"
#include "lsp/c_lsp.h"
#include "lsp/py_lsp.h"
#include "lsp/ts_lsp.h"
#include "lsp/php_lsp.h"
#include "lsp/java_lsp.h"
#include "lsp/kotlin_lsp.h"
#include "lsp/rust_lsp.h"
#include "lsp/rust_cargo.h"
#include "graph_buffer/graph_buffer.h"
#include "foundation/constants.h"
#include "foundation/hash_table.h"
#include "foundation/log.h"
#include "foundation/platform.h" /* cbm_safe_getenv */
#include "foundation/compat_fs.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <algorithm>
#include <filesystem>
#include <map>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

/* ── Constants ─────────────────────────────────────────────────── */

enum {
    PXC_MAX_FILE_BYTES_FACTOR = 100, /* same cap pass_calls.c uses for source size */
    PXC_ITOA_BUF = 16,
};

/* Format an int into a thread-local rotating buffer for log key=value emission.
 * Mirrors the itoa_log helper in pass_calls.c — kept local so passes don't
 * grow a foundation-wide formatting API just for log output. */
static const char *itoa_buf(int val) {
    static thread_local char bufs[PXC_ITOA_BUF][PXC_ITOA_BUF];
    static thread_local int slot = 0;
    char *out = bufs[slot];
    slot = (slot + 1) & (PXC_ITOA_BUF - 1);
    snprintf(out, PXC_ITOA_BUF, "%d", val);
    return out;
}

/* ── Local helpers ─────────────────────────────────────────────── */

/* True for languages whose module QN is derived from the CONTAINING DIRECTORY
 * (Java package, Go package) rather than the filename stem. MUST match the
 * extraction-side cbm_lang_module_is_dir() in internal/cbm/helpers.c so the
 * cross-file LSP caller_qn agrees with the def-node QN (the lsp_resolve join
 * keys on exact equality). */
static bool pxc_module_is_dir(CBMLanguage lang) {
    return lang == CBM_LANG_JAVA || lang == CBM_LANG_GO;
}

/* Slurp a file into a malloc'd, NUL-terminated buffer. Mirrors the
 * read_file helper in pass_calls.c / pass_parallel.c (kept local so the
 * pipeline doesn't grow a public read-file API just for this pass). */
static char *pxc_read_file(const char *path, int *out_len) {
    FILE *f = cbm_fopen(path, "rb");
    if (!f)
        return NULL;
    (void)fseek(f, 0, SEEK_END);
    long size = ftell(f);
    (void)fseek(f, 0, SEEK_SET);
    if (size <= 0 || size > (long)PXC_MAX_FILE_BYTES_FACTOR * (long)CBM_SZ_1K * (long)CBM_SZ_1K) {
        (void)fclose(f);
        return NULL;
    }
    /* +pad: tree-sitter lexer lookahead reads past EOF; keep it in-bounds */
    enum { CBM_TS_LOOKAHEAD_PAD = 16 };
    char *buf = (char *)malloc((size_t)size + CBM_TS_LOOKAHEAD_PAD);
    if (!buf) {
        (void)fclose(f);
        return NULL;
    }
    size_t nread = fread(buf, 1, (size_t)size, f);
    (void)fclose(f);
    if (nread > (size_t)size)
        nread = (size_t)size;
    memset(buf + nread, 0, CBM_TS_LOOKAHEAD_PAD);
    *out_len = (int)nread;
    return buf;
}

/* Map a CBMDefinition.label to a CBMLSPDef.label. Per-language LSP registrars
 * only care about type-like containers (Class/Struct/Interface/Trait/Enum/Type)
 * plus Protocol/Function/Method — variables, modules, decorators, etc. are
 * skipped. Struct passes through so Rust/Go struct type-registration via the
 * cross-file LSP path is not dropped. */
static const char *pxc_map_label(const char *label) {
    if (!label)
        return NULL;
    if (cbm_label_is_type_like(label) || strcmp(label, "Protocol") == 0 ||
        strcmp(label, "Function") == 0 || strcmp(label, "Method") == 0) {
        return label;
    }
    return NULL;
}

/* Build the embedded_types "|"-separated string from base_classes[].
 * Returns NULL when there are no bases. Allocated in the supplied arena. */
static const char *pxc_join_pipe(CBMArena *arena, const char *const *items) {
    if (!items || !items[0])
        return NULL;
    int count = 0;
    size_t total = 0;
    for (int i = 0; items[i]; i++) {
        count++;
        total += strlen(items[i]);
    }
    if (count == 0)
        return NULL;
    /* count - 1 separators + NUL. */
    size_t bufsz = total + (size_t)(count - 1) + 1;
    char *buf = (char *)cbm_arena_alloc(arena, bufsz);
    if (!buf)
        return NULL;
    char *p = buf;
    for (int i = 0; i < count; i++) {
        size_t n = strlen(items[i]);
        memcpy(p, items[i], n);
        p += n;
        if (i + 1 < count)
            *p++ = '|';
    }
    *p = '\0';
    return buf;
}

/* ── Go result lists for the cross-file registrar (upstream bec01546) ──
 *
 * The Go registrar reads a def's return_types as '|'-separated type texts and
 * parses each piece on its own (go_lsp.cpp split_pipe_types ->
 * cbm_parse_return_type_text: `*T`, `[]T`, builtins, named types). A single
 * result already is one such text. A result LIST arrives as its raw source,
 * `(*T, error)` or the named `(t *T, err error)`, which parses as nothing, so
 * pxc_go_result_list splits it into its element types. The extractor's
 * return_types are no substitute: clean_type_name strips `[]` and `*` for
 * type-reference edges, and `[]T` read as `T` mistypes `xs[0].M()`. */

enum { PXC_GO_MAX_RESULTS = 16 };

typedef struct {
    const char *text;
    size_t len;
} pxc_span_t;

static bool pxc_is_space(char c) {
    return c == ' ' || c == '\t' || c == '\n' || c == '\r';
}

static bool pxc_is_ident_char(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_';
}

static int pxc_go_depth(char c, int depth) {
    if (c == '(' || c == '[' || c == '{') {
        return depth + 1;
    }
    if ((c == ')' || c == ']' || c == '}') && depth > 0) {
        return depth - 1;
    }
    return depth;
}

static pxc_span_t pxc_trim(const char *s, size_t n) {
    while (n > 0 && pxc_is_space(*s)) {
        s++;
        n--;
    }
    while (n > 0 && pxc_is_space(s[n - 1])) {
        n--;
    }
    return pxc_span_t{s, n};
}

/* Split `(a, b)` at its top-level commas into trimmed elements. A trailing
 * comma (a multi-line list) leaves no element. Returns the element count, or
 * -1 for text that is no result list or holds an empty element. */
static int pxc_go_split_results(const char *raw, pxc_span_t *out) {
    size_t n = strlen(raw);
    if (n < 2 || raw[0] != '(' || raw[n - 1] != ')') {
        return -1;
    }
    const char *s = raw + 1;
    size_t len = n - 2;
    int count = 0;
    int depth = 0;
    size_t start = 0;
    for (size_t i = 0; i <= len; i++) {
        bool end = i == len;
        if (!end && (s[i] != ',' || depth != 0)) {
            depth = pxc_go_depth(s[i], depth);
            continue;
        }
        pxc_span_t e = pxc_trim(s + start, i - start);
        if (e.len == 0 && !(end && count > 0)) {
            return -1;
        }
        if (e.len > 0) {
            if (count == PXC_GO_MAX_RESULTS) {
                return -1;
            }
            out[count++] = e;
        }
        start = i + 1;
    }
    return count;
}

/* Length of the result NAME that starts an element (`err` in `err error`),
 * 0 when the element is a bare type. A type keyword is never a name: `chan T`
 * and `func() T` are types. *lone is set when the whole element is one
 * identifier: a type in `(T, error)`, a grouped name in `(a, b int)`. */
static size_t pxc_go_result_name(pxc_span_t e, bool *lone) {
    size_t k = 0;
    while (k < e.len && pxc_is_ident_char(e.text[k])) {
        k++;
    }
    *lone = k > 0 && k == e.len;
    if (k == 0 || k == e.len || !pxc_is_space(e.text[k])) {
        return 0;
    }
    static const char *const type_keywords[] = {"chan", "func", "map", "struct", "interface", NULL};
    for (int i = 0; type_keywords[i]; i++) {
        if (strlen(type_keywords[i]) == k && memcmp(e.text, type_keywords[i], k) == 0) {
            return 0;
        }
    }
    return k;
}

/* Named results: each lone name takes the type of the next `name type`
 * element, as Go groups them. Returns count, or -1 when the list is not a
 * well-formed named list. */
static int pxc_go_named_types(CBMArena *arena, const pxc_span_t *el, int count,
                              const char **types) {
    int pending = 0;
    for (int i = 0; i < count; i++) {
        bool lone = false;
        size_t k = pxc_go_result_name(el[i], &lone);
        if (k == 0) {
            if (!lone) {
                return -1;
            }
            pending++;
            continue;
        }
        pxc_span_t t = pxc_trim(el[i].text + k, el[i].len - k);
        const char *type = cbm_arena_sprintf(arena, "%.*s", (int)t.len, t.text);
        if (!type) {
            return -1;
        }
        for (int j = i - pending; j <= i; j++) {
            types[j] = type;
        }
        pending = 0;
    }
    return pending == 0 ? count : -1;
}

/* `(*T, error)` -> `*T|error`; `(t *T, err error)` -> `*T|error`;
 * `(a, b int)` -> `int|int`. NULL when raw is no result list (a single
 * result) or does not split cleanly: the caller keeps the raw text then. */
static const char *pxc_go_result_list(CBMArena *arena, const char *raw) {
    pxc_span_t el[PXC_GO_MAX_RESULTS];
    int count = pxc_go_split_results(raw, el);
    if (count <= 0) {
        return NULL;
    }
    bool named = false;
    for (int i = 0; i < count && !named; i++) {
        bool lone = false;
        named = pxc_go_result_name(el[i], &lone) > 0;
    }
    const char *types[PXC_GO_MAX_RESULTS + 1];
    if (named) {
        if (pxc_go_named_types(arena, el, count, types) < 0) {
            return NULL;
        }
    } else {
        for (int i = 0; i < count; i++) {
            types[i] = cbm_arena_sprintf(arena, "%.*s", (int)el[i].len, el[i].text);
            if (!types[i]) {
                return NULL;
            }
        }
    }
    types[count] = NULL;
    return pxc_join_pipe(arena, types);
}

static bool pxc_is_jvm_lang(CBMLanguage lang);

static const char *pxc_last_component(const char *qn) {
    if (!qn) {
        return NULL;
    }
    const char *dot = strrchr(qn, '.');
    return dot ? dot + 1 : qn;
}

static const char *pxc_jvm_type_qn(CBMArena *arena, const char *namespace_name,
                                   const char *type_qn_or_name) {
    if (!arena || !namespace_name || !namespace_name[0] || !type_qn_or_name) {
        return type_qn_or_name;
    }
    const char *short_name = pxc_last_component(type_qn_or_name);
    if (!short_name || !short_name[0]) {
        return type_qn_or_name;
    }
    return cbm_arena_sprintf(arena, "%s.%s", namespace_name, short_name);
}

static const char *pxc_jvm_def_qn(CBMArena *arena, const CBMDefinition *src,
                                  const char *namespace_name, const char *label) {
    if (!arena || !src || !namespace_name || !namespace_name[0]) {
        return src ? src->qualified_name : NULL;
    }
    if (strcmp(label, "Method") == 0 || strcmp(label, "Function") == 0 ||
        strcmp(label, "Constructor") == 0) {
        if (src->parent_class && src->parent_class[0]) {
            return cbm_arena_sprintf(arena, "%s.%s.%s", namespace_name,
                                     pxc_last_component(src->parent_class), src->name);
        }
        return cbm_arena_sprintf(arena, "%s.%s", namespace_name, src->name);
    }
    return cbm_arena_sprintf(arena, "%s.%s", namespace_name, src->name);
}

static const char *pxc_infer_jvm_namespace(CBMArena *arena, const char *rel_path,
                                           CBMLanguage lang) {
    if (!arena || !rel_path || !pxc_is_jvm_lang(lang)) {
        return NULL;
    }
    const char *root = NULL;
    const char *lang_root = lang == CBM_LANG_KOTLIN ? "kotlin/" : "java/";
    if (strncmp(rel_path, "src/main/", 9) == 0 &&
        strncmp(rel_path + 9, lang_root, strlen(lang_root)) == 0) {
        root = rel_path + 9 + strlen(lang_root);
    } else if (strncmp(rel_path, "src/test/", 9) == 0 &&
               strncmp(rel_path + 9, lang_root, strlen(lang_root)) == 0) {
        root = rel_path + 9 + strlen(lang_root);
    } else {
        const char *needle = lang == CBM_LANG_KOTLIN ? "/kotlin/" : "/java/";
        root = strstr(rel_path, needle);
        if (root) {
            root += strlen(needle);
        } else if (strncmp(rel_path, "src/", 4) == 0) {
            root = rel_path + 4;
        } else {
            root = strstr(rel_path, "/src/");
            if (root) {
                root += strlen("/src/");
            }
        }
    }
    if (!root || !root[0]) {
        return NULL;
    }
    if (strncmp(root, "main/", 5) == 0 || strncmp(root, "test/", 5) == 0) {
        root += 5;
    }
    if (strncmp(root, "java/", 5) == 0) {
        root += 5;
    } else if (strncmp(root, "kotlin/", 7) == 0) {
        root += 7;
    }
    const char *slash = strrchr(root, '/');
    if (!slash || slash <= root) {
        return NULL;
    }
    size_t len = (size_t)(slash - root);
    char *ns = (char *)cbm_arena_alloc(arena, len + 1);
    if (!ns) {
        return NULL;
    }
    memcpy(ns, root, len);
    ns[len] = '\0';
    for (size_t i = 0; i < len; i++) {
        if (ns[i] == '/') {
            ns[i] = '.';
        }
    }
    return ns;
}

/* ── Cross-file base-class QN resolution ──────────────────────────
 *
 * CBMDefinition.base_classes carries the SOURCE SPELLING of each base
 * ("Base", "django.db.Model"): extraction cannot know WHERE the name is
 * declared. The Python and TS cross-file registrars, however, consume
 * CBMLSPDef.embedded_types as fully-qualified names — py_lookup_attribute
 * and ts_lookup_member feed each entry straight into
 * cbm_registry_lookup_type. An unqualified spelling therefore matched
 * nothing declared in ANOTHER file: `class Child(Base)` in child.py never
 * saw Base in base.py, so a call to an inherited method through a typed
 * receiver found no member and fell through to the weak textual cascade
 * (where the receiver-aware guard correctly kills it).
 *
 * Resolve each base name ONCE per definition here, from exactly the inputs
 * the INHERITS edge uses (pass_semantic / pass_parallel resolve_as_class):
 * the project registry, the declaring module, and the file's import map. The
 * LSP's inheritance view is then the relation the graph records, and the
 * binding is import- or module-backed rather than a short-name guess, so the
 * CALLS edge it enables is one the weak-member guard keeps.
 *
 * Cost: O(defs) hash lookups + ONE import map per file. */
static bool pxc_lang_resolves_base_qns(CBMLanguage lang) {
    switch (lang) {
    case CBM_LANG_PYTHON:
    case CBM_LANG_JAVASCRIPT:
    case CBM_LANG_TYPESCRIPT:
    case CBM_LANG_TSX:
        return true;
    default:
        /* Go / JVM / C# / C++ / Rust registrars qualify their own embedded
         * types already; re-resolving here would fight those paths. */
        return false;
    }
}

/* Resolve one base-class spelling to a project QN: same registry lookup and
 * type-like veto as the INHERITS resolver, plus a refusal of weak short-name
 * strategies — a base bound because some project type merely shares its name
 * is the fabricated relation #606 removed, and inheritance multiplies it
 * (every inherited member of the wrong base becomes a callable target).
 * Returns NULL for stdlib / third-party / unknown bases, which then keep their
 * raw spelling and the pre-existing behaviour. */
/* One file's base-resolution scope: the registry + import map pass_semantic
 * uses, plus the facts the external-base gate reads. NULL (the surface-probe
 * path) keeps every base at its raw spelling. */
typedef struct {
    const cbm_registry_t *reg;
    const char **imp_keys;
    const char **imp_vals;
    int imp_count;
    const CBMImportArray *imports;
    const cbm_gbuf_t *gbuf;
    const char *project_name;
    const char *rel;
    CBMLanguage lang;
} pxc_base_scope_t;

/* A type-like graph node, or NULL. */
static const cbm_gbuf_node_t *pxc_type_node(const cbm_gbuf_node_t *node) {
    return node && node->qualified_name && cbm_label_is_type_like(node->label) ? node : NULL;
}

/* Python `import a.b.c` binds the ROOT name `a`, so a base spelled through it
 * (`class X(a.b.c.Base)`) is module a.b.c's Base. The registry's import_map
 * step joins the imported module with the whole remaining spelling and
 * misses, so a dotted base never resolved and every member inherited through
 * it was invisible to the LSP. Resolve the spelling against the module the
 * import names: the import map's module when the root local is unique there,
 * else the dotted module path under the project's QN rule. Import-backed and
 * exact -- no short-name step -- and only a type-like project node is
 * accepted. `import a.b as m` and `from a import b` bind the module itself
 * and keep resolving through the import map.
 *
 * Fork adaptation: this extractor records `import a.b.c` under its LAST
 * segment (`c`), not the root (upstream's 87a0e3f7 root binding is not
 * carried), so such an import is recognized by its module path being a
 * segment prefix of the spelling. Its import-map value is keyed by that last
 * segment, not the root the spelling starts with, so only the QN-rule lookup
 * of the spelled module path is taken for it. */
static const char *pxc_python_dotted_base_qn(const pxc_base_scope_t *bs, const char *raw) {
    if (bs->lang != CBM_LANG_PYTHON || !bs->imports || !bs->gbuf || !strchr(raw, '.')) {
        return NULL;
    }
    size_t root_len = strcspn(raw, ".");
    for (int i = 0; i < bs->imports->count; i++) {
        const CBMImport *imp = &bs->imports->items[i];
        const char *local = imp->local_name;
        const char *path = imp->module_path;
        if (!local || !path || strncmp(path, raw, root_len) != 0 ||
            (path[root_len] != '\0' && path[root_len] != '.')) {
            continue; /* the import's module does not start with the base's root */
        }
        size_t path_len = strlen(path);
        if (strncmp(raw, path, path_len) != 0 || raw[path_len] != '.') {
            continue; /* the base does not extend this import's module path */
        }
        bool root_bound = strlen(local) == root_len && strncmp(raw, local, root_len) == 0;
        if (!root_bound && (path[root_len] == '\0' || strcmp(local, strrchr(path, '.') + 1) != 0)) {
            continue; /* an aliased import (`import a.b as m`) binds only its alias */
        }
        const cbm_gbuf_node_t *node = NULL;
        if (root_bound) {
            const char *module_qn = NULL;
            int hits = 0;
            for (int k = 0; k < bs->imp_count; k++) {
                if (bs->imp_keys[k] && bs->imp_vals[k] && strcmp(bs->imp_keys[k], local) == 0) {
                    module_qn = bs->imp_vals[k];
                    hits++;
                }
            }
            if (hits == 1) {
                char candidate[CBM_SZ_512];
                int n = snprintf(candidate, sizeof(candidate), "%s%s", module_qn, raw + path_len);
                if (n > 0 && (size_t)n < sizeof(candidate)) {
                    node = pxc_type_node(cbm_gbuf_find_by_qn(bs->gbuf, candidate));
                }
            }
        }
        if (!node) {
            node =
                pxc_type_node(cbm_pipeline_lsp_target_node(bs->gbuf, bs->project_name, raw, false));
        }
        if (node) {
            return node->qualified_name;
        }
    }
    return NULL;
}

static const char *pxc_resolve_base_qn(const pxc_base_scope_t *bs, const char *raw,
                                       const char *module_qn, const char *class_qn) {
    if (!bs || !bs->reg || !raw || !raw[0]) {
        return NULL;
    }
    /* A base of a class nested in a class body: an earlier sibling first. */
    const char *sibling =
        cbm_registry_resolve_python_class_body_base(bs->reg, bs->gbuf, class_qn, raw, bs->lang);
    if (sibling) {
        return sibling;
    }
    const char *dotted = pxc_python_dotted_base_qn(bs, raw);
    if (dotted) {
        return dotted;
    }
    const cbm_registry_t *reg = bs->reg;
    cbm_resolution_t res = cbm_registry_resolve_lang(reg, raw, module_qn, bs->imp_keys,
                                                     bs->imp_vals, bs->imp_count, bs->lang);
    if (!res.qualified_name || !res.qualified_name[0]) {
        return NULL;
    }
    if (!res.strategy || !res.strategy[0] || cbm_weak_short_name_strategy(res.strategy)) {
        return NULL;
    }
    if (!cbm_label_is_type_like(cbm_registry_label_of(reg, res.qualified_name))) {
        return NULL;
    }
    /* `unittest.TestCase` under an external `import unittest` survives the
     * weak-strategy veto through the same-module suffix fallback; the shared
     * external-base gate keeps it at its source spelling. */
    if (cbm_python_external_base_contradicts(bs->lang, bs->imports, raw, res.qualified_name,
                                             bs->gbuf, bs->project_name, bs->rel)) {
        return NULL;
    }
    return res.qualified_name;
}

/* pxc_join_pipe over base_classes, substituting each resolved QN for its
 * source spelling. Unresolved entries pass through verbatim. */
static const char *pxc_join_base_qns(CBMArena *arena, const char *const *bases,
                                     const pxc_base_scope_t *bs, const char *module_qn,
                                     const char *class_qn) {
    if (!bases || !bases[0]) {
        return NULL;
    }
    int count = 0;
    while (bases[count]) {
        count++;
    }
    auto **resolved =
        (const char **)cbm_arena_alloc(arena, (size_t)(count + 1) * sizeof(const char *));
    if (!resolved) {
        return pxc_join_pipe(arena, bases);
    }
    for (int i = 0; i < count; i++) {
        const char *qn = pxc_resolve_base_qn(bs, bases[i], module_qn, class_qn);
        resolved[i] = qn ? qn : bases[i];
    }
    resolved[count] = NULL;
    return pxc_join_pipe(arena, resolved);
}

/* True when any definition in the file carries a base-class spelling, the
 * only input pxc_join_base_qns resolves through the file's import map. */
static bool pxc_file_has_base_classes(const CBMFileResult *file) {
    for (int di = 0; di < file->defs.count; di++) {
        const char *const *bases = file->defs.items[di].base_classes;
        if (bases && bases[0]) {
            return true;
        }
    }
    return false;
}

/* The same for the declared types pxc_resolve_py_return_types and
 * pxc_fold_py_field_types resolve. */
static bool pxc_py_file_declares_types(const CBMFileResult *file) {
    for (int di = 0; di < file->defs.count; di++) {
        if (file->defs.items[di].return_type) {
            return true;
        }
    }
    return file->field_types.count > 0;
}

/* Python annotation text -> the one type name it declares, or NULL. Strips a
 * string-literal forward reference and unwraps `Optional[X]`, `X | None` and
 * `None | X`; anything else with brackets, commas or a real union (generics,
 * Callable, Union[A, B]) names no single receiver type and is dropped. */
static const char *pxc_py_annotation_type_name(CBMArena *arena, const char *text) {
    if (!text) {
        return NULL;
    }
    while (*text == ' ') {
        text++;
    }
    size_t n = strlen(text);
    while (n > 0 && text[n - 1] == ' ') {
        n--;
    }
    if (n >= 2 && (text[0] == '"' || text[0] == '\'') && text[n - 1] == text[0]) {
        text++;
        n -= 2;
    }
    static const char *const optional_prefixes[] = {"Optional[", "typing.Optional["};
    for (size_t i = 0; i < sizeof(optional_prefixes) / sizeof(optional_prefixes[0]); i++) {
        size_t plen = strlen(optional_prefixes[i]);
        if (n > plen + 1 && strncmp(text, optional_prefixes[i], plen) == 0 && text[n - 1] == ']') {
            text += plen;
            n -= plen + 1;
            break;
        }
    }
    static const char none_tail[] = " | None";
    static const char none_head[] = "None | ";
    const size_t none_len = sizeof(none_tail) - 1;
    if (n > none_len && strncmp(text + n - none_len, none_tail, none_len) == 0) {
        n -= none_len;
    } else if (n > none_len && strncmp(text, none_head, none_len) == 0) {
        text += none_len;
        n -= none_len;
    }
    if (n == 0) {
        return NULL;
    }
    for (size_t i = 0; i < n; i++) {
        char c = text[i];
        bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
                  c == '_' || c == '.';
        if (!ok) {
            return NULL;
        }
    }
    return cbm_arena_strndup(arena, text, n);
}

/* Python: the declared return types of the file's functions, as QNs. The raw
 * annotation is a name of the DECLARING file, which no other file can look up,
 * so a call through an import had no type. Resolved like the annotated fields
 * below; an annotation that names no known project type keeps its text.
 *
 * Definitions under one QN (`@overload` variants, a property and its setter)
 * share the one type they declare; an unannotated one and a `-> None` say
 * nothing against it. Two types make none of them the function's. */
static void pxc_resolve_py_return_types(CBMArena *arena, CBMLSPDef *defs, int start, int end,
                                        const pxc_base_scope_t *bs, const char *module_qn) {
    if (!bs || !bs->reg) {
        return;
    }
    std::unordered_map<std::string_view, const char *> by_text; /* one lookup per spelling */
    std::unordered_map<std::string_view, const char *> by_qn;   /* NULL: they disagree */
    auto declares = [](const CBMLSPDef &d) {
        return strcmp(d.label, "Function") == 0 || strcmp(d.label, "Method") == 0;
    };
    for (int i = start; i < end; i++) {
        const CBMLSPDef &d = defs[i];
        const char *text = d.return_types;
        if (!declares(d) || !text || !text[0] || strcmp(text, "None") == 0) {
            continue;
        }
        auto [known, fresh] = by_text.try_emplace(text, text);
        if (fresh) {
            const char *name = pxc_py_annotation_type_name(arena, text);
            const char *qn = name ? pxc_resolve_base_qn(bs, name, module_qn, NULL) : NULL;
            const char *own = qn ? cbm_arena_strdup(arena, qn) : NULL;
            known->second = own ? own : text;
        }
        auto [type, first] = by_qn.try_emplace(d.qualified_name, known->second);
        if (!first && type->second && strcmp(type->second, known->second) != 0) {
            type->second = NULL;
        }
    }
    for (int i = start; i < end && !by_qn.empty(); i++) {
        auto type = by_qn.find(defs[i].qualified_name);
        if (type != by_qn.end() && declares(defs[i])) {
            defs[i].return_types = type->second;
        }
    }
}

/* Python: fold the file's annotated instance fields (result->field_types,
 * #1277) into their class defs' field_defs as "name:QN|name:QN", the format
 * py_register_lsp_defs reads. Each annotation resolves through the same
 * registry + import map, and the same weak-strategy and type-like vetoes, as
 * the file's base classes (pxc_resolve_base_qn): a field whose type is not a
 * confidently-known project type is left out rather than guessed. Linear in
 * the file: one hash of the file's class defs, one pass over its fields. */
typedef struct {
    int owner; /* index into defs[], or -1 */
    const char *type_qn;
} pxc_py_field_t;

static void pxc_fold_py_field_types(CBMArena *arena, const CBMFileResult *result, CBMLSPDef *defs,
                                    int start, int end, const pxc_base_scope_t *bs,
                                    const char *module_qn) {
    int nf = result ? result->field_types.count : 0;
    if (!arena || nf == 0 || !defs || start >= end || !bs || !bs->reg) {
        return;
    }
    CBMHashTable *by_qn = cbm_ht_create((uint32_t)(end - start));
    pxc_py_field_t *fields = (pxc_py_field_t *)cbm_arena_alloc(arena, (size_t)nf * sizeof(*fields));
    /* Per class def: exact buffer size, then the write cursor into it. */
    size_t *lens = (size_t *)cbm_arena_alloc(arena, (size_t)(end - start) * sizeof(size_t));
    size_t *used = (size_t *)cbm_arena_alloc(arena, (size_t)(end - start) * sizeof(size_t));
    if (!by_qn || !fields || !lens || !used) {
        cbm_ht_free(by_qn); /* NULL-safe */
        return;
    }
    memset(lens, 0, (size_t)(end - start) * sizeof(size_t));
    memset(used, 0, (size_t)(end - start) * sizeof(size_t));
    for (int si = start; si < end; si++) {
        if (defs[si].label && strcmp(defs[si].label, "Class") == 0 && defs[si].qualified_name) {
            cbm_ht_set(by_qn, defs[si].qualified_name, &defs[si]);
        }
    }
    for (int f = 0; f < nf; f++) {
        const CBMFieldType *ft = &result->field_types.items[f];
        fields[f].owner = -1;
        fields[f].type_qn = NULL;
        CBMLSPDef *owner = ft->class_qn ? (CBMLSPDef *)cbm_ht_get(by_qn, ft->class_qn) : NULL;
        const char *name = owner ? pxc_py_annotation_type_name(arena, ft->type_text) : NULL;
        const char *qn = name ? pxc_resolve_base_qn(bs, name, module_qn, NULL) : NULL;
        if (!qn || !ft->field_name || !ft->field_name[0]) {
            continue;
        }
        fields[f].owner = (int)(owner - defs);
        fields[f].type_qn = qn;
        /* "name:QN" plus one byte for the '|' or the NUL after it. */
        lens[fields[f].owner - start] += strlen(ft->field_name) + 1 + strlen(qn) + 1;
    }
    cbm_ht_free(by_qn);
    for (int si = start; si < end; si++) {
        char *buf = lens[si - start] ? (char *)cbm_arena_alloc(arena, lens[si - start]) : NULL;
        if (buf) {
            buf[0] = '\0';
        }
        defs[si].field_defs = buf;
    }
    for (int f = 0; f < nf; f++) {
        char *buf = fields[f].owner >= 0 ? (char *)defs[fields[f].owner].field_defs : NULL;
        if (!buf) {
            continue;
        }
        int slot = fields[f].owner - start;
        int wrote =
            snprintf(buf + used[slot], lens[slot] - used[slot], "%s%s:%s", used[slot] ? "|" : "",
                     result->field_types.items[f].field_name, fields[f].type_qn);
        if (wrote > 0) {
            used[slot] += (size_t)wrote;
        }
    }
}

/* ── Go type parameters in cross-file texts ──────────────────────────
 *
 * The Go registrars qualify a bare type text against the defining package, so
 * the result `T` of `func First[T any](xs []T) T`, of `func (b Box[T]) Get()
 * T`, or a field `v T` of `type Box[T any]` became that package's own type T
 * (if it has one), and embedded-member promotion carried a call through it to
 * T's embedded members. A text whose whole type (after `*`, `[]`, `...`) is
 * one of the declaration's own type parameters (CBMDefinition.go_type_params)
 * is spelled `any` instead: the registrars type it as nothing of the project.
 * Fork-side stand-in for upstream b8e7c1e4's masking. */
static bool pxc_go_is_type_param(const char *params, const char *s, size_t n) {
    for (const char *p = params; p && *p && n;) {
        const char *bar = strchr(p, '|');
        size_t len = bar ? (size_t)(bar - p) : strlen(p);
        if (len == n && strncmp(p, s, n) == 0)
            return true;
        p = bar ? bar + 1 : NULL;
    }
    return false;
}

/* `text` ('|'-separated pieces; with `fields`, each "name:type") with every
 * piece whose type is a bare type parameter rewritten to `any`; `text`
 * itself when nothing changes, NULL on allocation failure. */
static const char *pxc_go_mask_type_params(CBMArena *arena, const char *text, const char *params,
                                           bool fields) {
    if (!text || !text[0] || !params || !params[0])
        return text;
    size_t len = strlen(text);
    size_t pieces = 1;
    for (const char *p = text; *p; p++)
        pieces += *p == '|';
    /* each piece grows by at most strlen("any") */
    char *out = (char *)cbm_arena_alloc(arena, len + pieces * 3 + 1);
    if (!out)
        return NULL;
    size_t at = 0;
    bool changed = false;
    for (const char *p = text; p;) {
        const char *bar = strchr(p, '|');
        const char *end = bar ? bar : p + strlen(p);
        const char *type = p;
        if (fields) {
            const char *colon = (const char *)memchr(p, ':', (size_t)(end - p));
            type = colon ? colon + 1 : end;
        }
        const char *s = type;
        for (;;) {
            size_t rem = s < end ? (size_t)(end - s) : 0;
            size_t skip = 0;
            if (rem >= 1 && s[0] == '*')
                skip = 1;
            else if (rem >= 2 && memcmp(s, "[]", 2) == 0)
                skip = 2;
            else if (rem >= 3 && memcmp(s, "...", 3) == 0)
                skip = 3;
            if (skip == 0)
                break;
            s += skip;
        }
        bool param = s < end && pxc_go_is_type_param(params, s, (size_t)(end - s));
        size_t head = (size_t)((param ? s : end) - p);
        memcpy(out + at, p, head);
        at += head;
        if (param) {
            memcpy(out + at, "any", 3);
            at += 3;
            changed = true;
        }
        if (bar)
            out[at++] = '|';
        p = bar ? bar + 1 : NULL;
    }
    out[at] = '\0';
    return changed ? out : text;
}

/* Convert one CBMDefinition into a CBMLSPDef. Returns 0 on success, -1
 * to skip (unsupported label or missing required field). dst gets borrowed
 * pointers into src and into `arena` for synthesised composites. A non-NULL
 * `reg` resolves Python/TS base-class spellings to project QNs (see above). */
static int pxc_build_lsp_def(CBMArena *arena, const CBMDefinition *src, const char *module_qn,
                             const char *namespace_name, CBMLanguage lang, CBMLSPDef *dst,
                             const pxc_base_scope_t *bs) {
    const char *label = pxc_map_label(src->label);
    if (!label && src->label && strcmp(src->label, "Declaration") == 0 &&
        (lang == CBM_LANG_CPP || lang == CBM_LANG_CUDA))
        label = "Declaration";
    /* A Go package-level value whose declaration spells its type: the Go
     * registrars register it so `pkg.V.M()` is typed (upstream dc81846a,
     * which passes every Variable; the fork passes only these). */
    if (!label && lang == CBM_LANG_GO && src->label && strcmp(src->label, "Variable") == 0 &&
        src->value_type && src->value_type[0])
        label = "Variable";
    if (!label || !src->qualified_name || !src->name)
        return -1;
    memset(dst, 0, sizeof(*dst));
    if (pxc_is_jvm_lang(lang) && namespace_name && namespace_name[0]) {
        dst->qualified_name = pxc_jvm_def_qn(arena, src, namespace_name, label);
        dst->receiver_type = pxc_jvm_type_qn(arena, namespace_name, src->parent_class);
    } else {
        dst->qualified_name = src->qualified_name;
        dst->receiver_type = src->parent_class;
    }
    dst->short_name = src->name;
    dst->label = label;
    dst->def_module_qn = module_qn;
    dst->namespace_name = namespace_name;
    dst->is_interface = (strcmp(label, "Interface") == 0 || strcmp(label, "Protocol") == 0);
    /* The return-type string. The Go registrar splits it on '|' (go_lsp.cpp
     * split_pipe_types), so a Go result LIST arrives split into its element
     * types: `(*T, error)` as `*T|error`, a named `(t *T)` as `*T`. The raw
     * list text did not parse, so every variable bound by a cross-file
     * multi-value or named-result call (`t, err := pkg.New()`) stayed untyped
     * (upstream 36bce46e, bec01546). A single result, and every other
     * language, keeps the raw text the registrar already parses (`[]T` stays
     * a slice). */
    const char *go_list = (lang == CBM_LANG_GO && src->return_type)
                              ? pxc_go_result_list(arena, src->return_type)
                              : NULL;
    dst->return_types = go_list ? go_list : src->return_type;
    if (lang == CBM_LANG_GO && src->go_type_params && dst->return_types) {
        const char *masked =
            pxc_go_mask_type_params(arena, dst->return_types, src->go_type_params, false);
        dst->return_types = masked ? masked : NULL; /* NULL: no type rather than a wrong one */
    }
    if (lang == CBM_LANG_GO && !dst->return_types && src->value_type) {
        /* A Go package-level value's type: the Go registrars register the
         * Variable as a value of it (go_lsp.cpp); the graph never sees it. */
        dst->return_types = src->value_type;
    }
    if (lang == CBM_LANG_C || lang == CBM_LANG_CPP || lang == CBM_LANG_CUDA)
        dst->parameter_types = src->param_types;
    if (lang == CBM_LANG_CPP || lang == CBM_LANG_CUDA)
        dst->type_params = src->go_type_params;
    dst->embedded_types =
        (bs && bs->reg && pxc_lang_resolves_base_qns(lang))
            ? pxc_join_base_qns(arena, src->base_classes, bs, module_qn, src->qualified_name)
            : pxc_join_pipe(arena, src->base_classes);
    if (lang == CBM_LANG_GO && src->go_embedded && src->go_embedded[0]) {
        /* A Go struct's embedded types, as written; the Go registrars promote
         * their members (go_lsp.cpp, upstream 18d5f14e). */
        dst->embedded_types =
            dst->embedded_types && dst->embedded_types[0]
                ? cbm_arena_sprintf(arena, "%s|%s", dst->embedded_types, src->go_embedded)
                : src->go_embedded;
    }
    dst->lang = lang;
    dst->cpp_declaration_key = src->declaration_key;
    dst->alias_target = lang == CBM_LANG_GO ? src->alias_target : NULL;
    return 0;
}

/* Carry C/C++ field types across the file-result -> cross-LSP boundary.
 * Field nodes are not independent cross-LSP symbols; their exact parent QN
 * owns the field_defs payload. Two linear passes avoid scanning every field
 * once per class. Result-store summaries retain the same four source fields. */
static void pxc_attach_cpp_fields(CBMFileResult *result, CBMLSPDef *defs, int count) {
    struct FieldText {
        size_t size;
        size_t used;
        char *data;
    };
    CBMHashTable *groups = NULL;
    for (int i = 0; i < result->defs.count; ++i) {
        const CBMDefinition *field = &result->defs.items[i];
        if (!field->label || strcmp(field->label, "Field") != 0 || !field->parent_class ||
            !field->name || !field->return_type || !field->return_type[0])
            continue;
        if (!groups)
            groups = cbm_ht_create(0);
        if (!groups)
            return;
        auto *group = static_cast<FieldText *>(cbm_ht_get(groups, field->parent_class));
        if (!group) {
            group = static_cast<FieldText *>(cbm_arena_alloc(&result->arena, sizeof(FieldText)));
            if (!group) {
                cbm_ht_free(groups);
                return;
            }
            memset(group, 0, sizeof(*group));
            cbm_ht_set(groups, field->parent_class, group);
        }
        size_t name_size = strlen(field->name), type_size = strlen(field->return_type);
        if (name_size > SIZE_MAX - type_size) {
            cbm_ht_free(groups);
            return;
        }
        size_t text_size = name_size + type_size;
        // Reserve separators and the final terminator without size_t wrap.
        if (text_size > SIZE_MAX - 3 || group->size > SIZE_MAX - 3 - text_size) {
            cbm_ht_free(groups);
            return;
        }
        group->size += text_size + 2;
    }
    if (!groups)
        return;
    for (int i = 0; i < result->defs.count; ++i) {
        const CBMDefinition *field = &result->defs.items[i];
        if (!field->label || strcmp(field->label, "Field") != 0 || !field->parent_class ||
            !field->name || !field->return_type || !field->return_type[0])
            continue;
        auto *group = static_cast<FieldText *>(cbm_ht_get(groups, field->parent_class));
        if (!group)
            continue;
        if (!group->data) {
            group->data = static_cast<char *>(cbm_arena_alloc(&result->arena, group->size + 1));
            if (!group->data)
                continue;
        }
        if (group->used)
            group->data[group->used++] = '|';
        size_t n = strlen(field->name);
        memcpy(group->data + group->used, field->name, n);
        group->used += n;
        group->data[group->used++] = ':';
        n = strlen(field->return_type);
        memcpy(group->data + group->used, field->return_type, n);
        group->used += n;
        group->data[group->used] = '\0';
    }
    for (int i = 0; i < count; ++i) {
        if (!cbm_label_is_type_like(defs[i].label))
            continue;
        auto *group = static_cast<FieldText *>(cbm_ht_get(groups, defs[i].qualified_name));
        if (group)
            defs[i].field_defs = group->data;
    }
    cbm_ht_free(groups);
}

/* The repository files each C++ file includes, resolved from the source text:
 * the exact relative path first, then a path suffix. A suffix that several
 * files share names all of them and sets `ambiguous`. Built on first use. */
class PxcCppIncludes {
  public:
    struct Targets {
        std::vector<int> files;
        bool ambiguous = false;
        bool built = false;
    };

    PxcCppIncludes(CBMFileResult **cache, const cbm_file_info_t *files, int file_count)
        : cache_(cache), files_(files), targets_(file_count) {}

    const Targets &of(int file) {
        Targets &out = targets_[file];
        if (out.built)
            return out;
        out.built = true;
        if (paths_.empty())
            index_paths();
        for (int i = 0; cache_[file] && i < cache_[file]->imports.count; ++i) {
            const char *raw = cache_[file]->imports.items[i].module_path;
            if (!raw || !raw[0])
                continue;
            std::filesystem::path include(raw);
            if (include.is_absolute())
                continue;
            std::string relative =
                (std::filesystem::path(files_[file].rel_path).parent_path() / include)
                    .lexically_normal()
                    .generic_string();
            if (auto exact = paths_.find(relative); exact != paths_.end()) {
                out.files.push_back(exact->second);
            } else if (auto suffix = suffixes_.find(include.lexically_normal().generic_string());
                       suffix != suffixes_.end()) {
                out.ambiguous |= suffix->second.size() != 1;
                out.files.insert(out.files.end(), suffix->second.begin(), suffix->second.end());
            }
        }
        return out;
    }

  private:
    void index_paths() {
        for (int fi = 0; fi < (int)targets_.size(); ++fi) {
            if (!cache_[fi] ||
                (files_[fi].language != CBM_LANG_CPP && files_[fi].language != CBM_LANG_CUDA))
                continue;
            std::string path =
                std::filesystem::path(files_[fi].rel_path).lexically_normal().generic_string();
            paths_[path] = fi;
            size_t start = 0;
            for (int segments = 0; segments < 32; ++segments) {
                suffixes_[path.substr(start)].push_back(fi);
                auto slash = path.find('/', start);
                if (slash == std::string::npos)
                    break;
                start = slash + 1;
            }
        }
    }

    CBMFileResult **cache_;
    const cbm_file_info_t *files_;
    std::vector<Targets> targets_;
    std::unordered_map<std::string, int> paths_;
    std::unordered_map<std::string, std::vector<int>> suffixes_;
};

/* C++ types are file-qualified in the graph. Join a method implementation to
 * a declaring header only through an exact declaration key and include path.
 * Keep all graph QNs unchanged; the C resolver receives lookup aliases only. */
static void pxc_attach_cpp_identity(CBMFileResult **cache, int file_count, CBMLSPDef *defs,
                                    int def_count, const std::vector<int> &def_files,
                                    PxcCppIncludes &includes) {
    struct Owner {
        std::string semantic;
        const char *qn;
        int file;
    };
    std::vector<Owner> owners;
    std::vector<std::vector<int>> owner_files(file_count);
    std::unordered_map<std::string, std::vector<int>> declarations, implementations;
    std::vector<std::vector<int>> classes(file_count), per_file(file_count);
    bool has_declarations = false;
    for (int i = 0; i < def_count; ++i) {
        if (defs[i].lang != CBM_LANG_CPP && defs[i].lang != CBM_LANG_CUDA)
            continue;
        per_file[def_files[i]].push_back(i);
        if (cbm_label_is_type_like(defs[i].label))
            classes[def_files[i]].push_back(i);
        if (strcmp(defs[i].label, "Declaration") == 0)
            has_declarations = true;
        if (strcmp(defs[i].label, "Method") == 0 && defs[i].cpp_declaration_key)
            implementations[defs[i].cpp_declaration_key].push_back(i);
    }
    if (!has_declarations)
        return;
    std::unordered_map<std::string, int> owner_ids;
    std::unordered_map<std::string, std::string> owner_semantics;
    std::unordered_set<std::string> ambiguous_owners;
    for (int i = 0; i < def_count; ++i) {
        auto &d = defs[i];
        if (strcmp(d.label, "Declaration") != 0 || !d.cpp_declaration_key)
            continue;
        const char *marker = strstr(d.qualified_name, ".__decl_");
        const char *semantic = marker ? strchr(marker + 1, '.') : nullptr;
        if (!semantic)
            continue;
        ++semantic;
        const char *method = strrchr(semantic, '.');
        if (!method)
            continue; // A free function has no declaring class.
        /* The class of the declaration's own scope; by its bare name only when
         * the two views of the file name that scope differently. */
        std::string owner_name(semantic, method);
        auto dot = owner_name.rfind('.');
        std::string leaf = owner_name.substr(dot == std::string::npos ? 0 : dot + 1);
        const std::string exact = std::string(d.def_module_qn) + "." + owner_name;
        const char *owner_qn = nullptr;
        bool ambiguous = false;
        for (int ci : classes[def_files[i]]) {
            if (leaf != defs[ci].short_name)
                continue;
            if (exact == defs[ci].qualified_name) {
                owner_qn = defs[ci].qualified_name;
                ambiguous = false;
                break;
            }
            if (owner_qn && strcmp(owner_qn, defs[ci].qualified_name) != 0)
                ambiguous = true;
            owner_qn = defs[ci].qualified_name;
        }
        if (!owner_qn || ambiguous)
            continue;
        auto [semantic_it, new_owner] = owner_semantics.emplace(owner_qn, owner_name);
        if (!new_owner && semantic_it->second != owner_name)
            ambiguous_owners.insert(owner_qn);
        std::string key = std::to_string(def_files[i]) + ":" + owner_name;
        auto [it, inserted] = owner_ids.emplace(key, (int)owners.size());
        if (inserted) {
            owner_files[def_files[i]].push_back((int)owners.size());
            owners.push_back({owner_name, owner_qn, def_files[i]});
        }
        d.cpp_declaring_type = owner_qn;
        declarations[d.cpp_declaration_key].push_back(i);
    }
    if (owners.empty())
        return;

    struct Visibility {
        std::vector<int> files;
        bool ambiguous = false;
    };
    std::vector<Visibility> visible(file_count);
    constexpr size_t max_headers = 256, max_bindings = 4096;
    for (int fi = 0; fi < file_count; ++fi) {
        if (per_file[fi].empty())
            continue;
        auto &v = visible[fi];
        v.files.push_back(fi);
        std::unordered_set<int> seen{fi};
        for (size_t pos = 0; pos < v.files.size() && !v.ambiguous; ++pos) {
            int from = v.files[pos];
            // Multiple suffix matches never select a winner.
            const auto &included = includes.of(from);
            if (included.ambiguous) {
                v.ambiguous = true;
                break;
            }
            for (int target : included.files) {
                if (seen.count(target))
                    continue;
                if (v.files.size() == max_headers) {
                    v.ambiguous = true;
                    break;
                }
                seen.insert(target);
                v.files.push_back(target);
            }
        }
        std::unordered_map<std::string, const char *> names;
        auto bind = [&](const std::string &name, const char *qn) {
            if (v.ambiguous)
                return;
            if (names.size() == max_bindings && !names.count(name)) {
                v.ambiguous = true;
                return;
            }
            auto [it, inserted] = names.emplace(name, qn);
            if (!inserted && (!it->second || !qn || strcmp(it->second, qn) != 0))
                it->second = nullptr;
        };
        for (int included : v.files) {
            if (v.ambiguous)
                break;
            for (int oi : owner_files[included]) {
                if (v.ambiguous)
                    break;
                const auto &owner = owners[oi];
                const char *target = ambiguous_owners.count(owner.qn) ? nullptr : owner.qn;
                bind(owner.semantic, target);
                auto dot = owner.semantic.rfind('.');
                bind(owner.semantic.substr(dot == std::string::npos ? 0 : dot + 1), target);
            }
        }
        // A file-level marker blocks the old short-name fallback even when
        // the closure/name budget stops us before enumerating every type.
        if (v.ambiguous) {
            names.clear();
            names.emplace("__blocked__", nullptr);
        }
        if (names.empty())
            continue;
        bool ambiguous_names = v.ambiguous;
        for (const auto &[name, qn] : names)
            if (!qn)
                ambiguous_names = true;
        if (ambiguous_names) {
            // One additional control entry, beyond the bounded name payload.
            names.emplace("__no_weak_receiver__", nullptr);
        }
        auto *bindings = static_cast<CBMCVisibleType *>(
            cbm_arena_alloc(&cache[fi]->arena, names.size() * sizeof(CBMCVisibleType)));
        if (!bindings)
            continue;
        int count = 0;
        for (const auto &[name, qn] : names) {
            bindings[count++] = {cbm_arena_sprintf(&cache[fi]->arena, "%s.__cpp_visible.%s",
                                                   defs[per_file[fi][0]].def_module_qn,
                                                   name.c_str()),
                                 v.ambiguous ? nullptr : qn};
        }
        defs[per_file[fi][0]].cpp_visible_types = bindings;
        defs[per_file[fi][0]].cpp_visible_type_count = count;
    }

    for (const auto &[key, candidates] : implementations) {
        auto found = declarations.find(key);
        if (found == declarations.end())
            continue;
        // Multiple distinct definitions of the same semantic signature are
        // ambiguous; do not choose one based on traversal or file order.
        std::unordered_set<std::string> impl_qns;
        for (int i : candidates)
            impl_qns.insert(defs[i].qualified_name);
        if (impl_qns.size() != 1)
            continue;
        for (int i : candidates) {
            const auto &v = visible[def_files[i]];
            if (v.ambiguous)
                continue;
            const char *owner = nullptr;
            bool ambiguous = false;
            for (int di : found->second) {
                if (std::find(v.files.begin(), v.files.end(), def_files[di]) == v.files.end())
                    continue;
                const char *qn = defs[di].cpp_declaring_type;
                if (ambiguous_owners.count(qn)) {
                    ambiguous = true;
                    continue;
                }
                if (owner && strcmp(owner, qn) != 0)
                    ambiguous = true;
                owner = qn;
            }
            if (owner && !ambiguous)
                defs[i].cpp_declaring_type = owner;
        }
    }
}

/* C++ bases. A base is registered as written ("Base", "detail::Buffer"), and
 * the member and field walks try that text as a type QN, then with the CALLER's
 * module in front. That misses every base another file declares and every base
 * written with "::". Each base is resolved here once, from the DERIVED class's
 * position, to the QN of the type it names:
 *   1. the derived class's own file, at each enclosing class and namespace of
 *      the derived class, innermost first;
 *   2. else, among the C++ types its file reaches through its includes,
 *      directly or transitively, the one in the innermost of those scopes;
 *   3. else the one reached type of that name: a using-directive, or a macro
 *      that opens a namespace, hides the scope of either class.
 * A name two reached types carry, one no reached file declares, and a "std::"
 * base stay as written: no guess. Nested types are exact: `Outer::Inner` never
 * answers for `Inner`.
 *
 * FORK: upstream (bb5cd4be3) looks the scoped name up project-wide; here the
 * type must be reached through includes.
 *
 * The same evidence names the class of a method defined out of line when the
 * definition's own QN names none: `using namespace app; void Disk::Sync() {}`
 * in a .cc whose header declares app::Disk (cpp_declaring_type). */
class PxcCppBases {
  public:
    PxcCppBases(CBMFileResult **cache, int file_count, CBMLSPDef *defs, int def_count,
                const std::vector<int> &def_files, PxcCppIncludes &includes)
        : cache_(cache), defs_(defs), def_count_(def_count), def_files_(def_files),
          includes_(includes), reached_(file_count, -1) {}

    void resolve_all() {
        for (int i = 0; i < def_count_; ++i) {
            const CBMLSPDef &d = defs_[i];
            if (is_type(d)) {
                ++types_[d.qualified_name];
                by_name_[d.short_name].push_back(i);
            }
        }
        for (int i = 0; i < def_count_; ++i) {
            CBMLSPDef &d = defs_[i];
            if (is_cpp(d) && strcmp(d.label, "Method") == 0 && d.receiver_type &&
                !d.cpp_declaring_type && !types_.count(d.receiver_type))
                d.cpp_declaring_type = declaring_type(i);
            if (!is_type(d) || !d.embedded_types || !d.embedded_types[0])
                continue;
            std::string joined;
            bool changed = false;
            std::string_view rest = d.embedded_types;
            for (;;) {
                size_t bar = rest.find('|');
                std::string_view spelled = rest.substr(0, bar);
                const char *qn = resolve(i, spelled);
                changed |= qn != nullptr;
                joined += qn ? std::string_view(qn) : spelled;
                if (bar == std::string_view::npos)
                    break;
                joined += '|';
                rest.remove_prefix(bar + 1);
            }
            /* On OOM the bases stay as written. */
            const char *text =
                changed ? cbm_arena_strdup(&cache_[def_files_[i]]->arena, joined.c_str()) : nullptr;
            if (text)
                d.embedded_types = text;
        }
    }

  private:
    static constexpr size_t max_reached = 4096;

    static bool is_cpp(const CBMLSPDef &d) {
        return d.lang == CBM_LANG_CPP || d.lang == CBM_LANG_CUDA;
    }

    static bool is_type(const CBMLSPDef &d) {
        return is_cpp(d) && cbm_label_is_type_like(d.label);
    }

    /* `qn`, a name of d's file, inside that file ("ns.Outer.Inner"); empty when
     * it does not carry the module. */
    static std::string_view scoped_name(const CBMLSPDef &d, std::string_view qn) {
        std::string_view module = d.def_module_qn ? d.def_module_qn : "";
        if (module.empty() || qn.size() <= module.size() + 1 || !qn.starts_with(module) ||
            qn[module.size()] != '.')
            return {};
        return qn.substr(module.size() + 1);
    }

    /* `name` is `tail` or ends with ".<tail>". */
    static bool ends_with_path(std::string_view name, std::string_view tail) {
        return name.ends_with(tail) &&
               (name.size() == tail.size() || name[name.size() - tail.size() - 1] == '.');
    }

    /* "::detail::Buffer" as "detail.Buffer"; false for anything but identifiers
     * and "::" (a dependent or decorated spelling stays as written). */
    static bool parse(std::string_view spelled, std::string *path, bool *rooted) {
        *rooted = spelled.starts_with("::");
        if (*rooted)
            spelled.remove_prefix(2);
        for (size_t i = 0; i < spelled.size(); ++i) {
            char c = spelled[i];
            if (c == ':' && i + 1 < spelled.size() && spelled[i + 1] == ':' && !path->empty() &&
                path->back() != '.') {
                *path += '.';
                ++i;
            } else if (c == '_' || (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') ||
                       (c >= 'A' && c <= 'Z')) {
                *path += c;
            } else {
                return false;
            }
        }
        return !path->empty() && path->back() != '.';
    }

    /* Mark the files `file` reaches; false when there are too many to follow. */
    bool reach(int file) {
        if (reach_of_ == file)
            return reach_complete_;
        reach_of_ = file;
        std::vector<int> queue{file};
        reached_[file] = file;
        for (size_t pos = 0; pos < queue.size() && queue.size() <= max_reached; ++pos) {
            for (int target : includes_.of(queue[pos]).files) {
                if (reached_[target] != file) {
                    reached_[target] = file;
                    queue.push_back(target);
                }
            }
        }
        reach_complete_ = queue.size() <= max_reached;
        return reach_complete_;
    }

    const char *resolve(int derived, std::string_view spelled) {
        const CBMLSPDef &d = defs_[derived];
        std::string path;
        bool rooted = false;
        std::string_view self = d.qualified_name;
        std::string_view scope = scoped_name(d, self);
        if (scope.empty() || !parse(spelled, &path, &rooted))
            return nullptr;
        /* 1. The derived class's own file. */
        size_t module_len = self.size() - scope.size() - 1;
        for (size_t end = self.rfind('.');; end = self.rfind('.', end - 1)) {
            if (!rooted || end == module_len) {
                std::string candidate(self.substr(0, end + 1));
                candidate += path;
                auto hit = types_.find(candidate);
                if (hit != types_.end() && candidate != self)
                    return hit->first.data();
            }
            if (end <= module_len)
                break;
        }
        /* 2. A file it includes. */
        size_t dot = path.rfind('.');
        bool qualified = dot != std::string::npos;
        std::string_view name = std::string_view(path).substr(qualified ? dot + 1 : 0);
        std::string_view qualifier = std::string_view(path).substr(0, qualified ? dot : 0);
        qualifier.remove_prefix(qualifier.rfind('.') + 1); /* npos + 1 == 0 */
        if (name == d.short_name && ((!qualified && !rooted) || types_.at(self) != 1))
            return nullptr; /* the class itself, or a namesake merged into its QN */
        /* `T::Base` on a template parameter names no fixed type. */
        bool parameter = qualifier.size() == 1 && qualifier[0] >= 'A' && qualifier[0] <= 'Z';
        if (path.starts_with("std.") || parameter)
            return nullptr;
        size_t outer = scope.rfind('.');
        return reached_type(derived, self,
                            rooted || outer == std::string_view::npos ? std::string_view{}
                                                                      : scope.substr(0, outer),
                            path);
    }

    /* The type `path` names from `scope`, a class or namespace path in the file
     * of def `from`, among the types that file reaches; not `self`. */
    const char *reached_type(int from, std::string_view self, std::string_view scope,
                             std::string_view path) {
        size_t dot = path.rfind('.');
        std::string_view name = path.substr(dot == std::string_view::npos ? 0 : dot + 1);
        std::string_view qualifier = path.substr(0, dot == std::string_view::npos ? 0 : dot);
        qualifier.remove_prefix(qualifier.rfind('.') + 1); /* npos + 1 == 0 */
        auto named = by_name_.find(name);
        if (named == by_name_.end() || !reach(def_files_[from]))
            return nullptr;
        bool class_qualified = !qualifier.empty() && by_name_.count(qualifier) != 0;
        const char *found = nullptr;
        bool ambiguous = false;
        size_t best = 0;
        for (int i : named->second) {
            const CBMLSPDef &c = defs_[i];
            if (reached_[def_files_[i]] != def_files_[from] || self == c.qualified_name)
                continue;
            std::string_view inside = scoped_name(c, c.qualified_name);
            size_t rank = 0; /* 0: the scope does not tell; else deeper is better */
            if (ends_with_path(inside, path)) {
                std::string_view holder = inside.substr(0, inside.size() - path.size());
                if (!holder.empty())
                    holder.remove_suffix(1);
                if (holder.empty() || scope == holder ||
                    (scope.starts_with(holder) && scope[holder.size()] == '.')) {
                    rank = holder.size() + 1;
                } else {
                    std::string_view qn = c.qualified_name;
                    if (types_.count(qn.substr(0, qn.size() - path.size() - 1)))
                        continue; /* nested in a class the path does not name */
                }
            } else if (!ends_with_path(path, inside) ||
                       (class_qualified && inside.find('.') == std::string_view::npos)) {
                continue; /* in another namespace or class */
            }
            if (rank < best)
                continue;
            ambiguous = rank == best && found && (ambiguous || strcmp(found, c.qualified_name));
            best = rank;
            found = c.qualified_name;
        }
        return ambiguous ? nullptr : found;
    }

    /* The class of a method whose own QN names no class of its module. */
    const char *declaring_type(int method) {
        const CBMLSPDef &d = defs_[method];
        std::string_view path = scoped_name(d, d.receiver_type);
        if (path.empty() || path.find('<') != std::string_view::npos)
            return nullptr;
        return reached_type(method, {}, {}, path);
    }

    CBMFileResult **cache_;
    CBMLSPDef *defs_;
    int def_count_;
    const std::vector<int> &def_files_;
    PxcCppIncludes &includes_;
    /* Keys and values borrow the defs' strings. */
    std::unordered_map<std::string_view, int> types_; /* QN -> definitions */
    std::unordered_map<std::string_view, std::vector<int>> by_name_;
    std::vector<int> reached_; /* file -> the last file whose walk reached it */
    int reach_of_ = -1;
    bool reach_complete_ = false;
};

/* Collect a project-wide CBMLSPDef[] from all cached results. Returns a
 * malloc'd array (caller frees) of length *out_count. String fields are
 * borrowed from cache[i]->arena and from def_modules[i] (also borrowed). */
static void pxc_free_import_map(const char **keys, const char **vals, int count);

/* ── Go type identities (CBMLSPDef.go_type_identities) ───────────────
 *
 * The Go registrars qualify a cross-file type text against the DEFINING
 * module, so `&store.Store{}` declared in package conf became
 * "<conf>.store.Store", a type nobody registered, unless the walked file
 * happened to import store under the same name. Upstream resolves every
 * spelling once in the declaring file's scope (fc263770, type_scope; not
 * taken here). The fork resolves only the spellings the ported Go features
 * carry -- a package-level value's type (dc81846a) and a struct's embedded
 * types (18d5f14e) -- through the declaring file's import map, the same map
 * the walker reads for that file. One map per file, built only when a def
 * needs one. */

/* The `pkg.T` spelling inside a Go type text: past `*` and `[]`, up to a
 * type argument list. Sets *len; NULL when the text names no qualified
 * type. */
static const char *pxc_go_qualified_spelling(const char *text, size_t *len) {
    while (text && (*text == '*' || (text[0] == '[' && text[1] == ']')))
        text += *text == '*' ? 1 : 2;
    if (!text || !*text)
        return NULL;
    size_t n = strcspn(text, "[|");
    const char *dot = (const char *)memchr(text, '.', n);
    if (!dot || dot == text || dot + 1 >= text + n ||
        memchr(dot + 1, '.', (size_t)(text + n - dot - 1)))
        return NULL;
    *len = n;
    return text;
}

static bool pxc_go_def_needs_identities(const CBMDefinition *d) {
    size_t len = 0;
    if (d->value_type && pxc_go_qualified_spelling(d->value_type, &len))
        return true;
    /* Embedded spellings: a '.' anywhere means some may be qualified. */
    return d->go_embedded && strchr(d->go_embedded, '.');
}

/* Append "spelling=QN" for one spelling of `text` to *out (arena), when the
 * declaring file imports its package. Duplicates are harmless. */
static void pxc_go_note_identity(CBMArena *arena, const char *text, const char **imp_keys,
                                 const char **imp_vals, int imp_count, const char **out) {
    size_t len = 0;
    const char *s = pxc_go_qualified_spelling(text, &len);
    if (!s)
        return;
    const char *dot = (const char *)memchr(s, '.', len);
    size_t pkg_len = (size_t)(dot - s);
    for (int i = 0; i < imp_count; i++) {
        if (imp_keys[i] && imp_vals[i] && strlen(imp_keys[i]) == pkg_len &&
            strncmp(imp_keys[i], s, pkg_len) == 0) {
            const char *entry = cbm_arena_sprintf(arena, "%.*s=%s.%.*s", (int)len, s, imp_vals[i],
                                                  (int)(len - pkg_len - 1), dot + 1);
            if (entry)
                *out = *out ? cbm_arena_sprintf(arena, "%s|%s", *out, entry) : entry;
            return;
        }
    }
}

static const char *pxc_go_identities(CBMArena *arena, const CBMDefinition *src,
                                     const CBMImportArray *imports, const char **imp_keys,
                                     const char **imp_vals, int imp_count) {
    const char *out = NULL;
    if (src->value_type)
        pxc_go_note_identity(arena, src->value_type, imp_keys, imp_vals, imp_count, &out);
    for (const char *p = src->go_embedded; p && *p;) {
        const char *bar = strchr(p, '|');
        size_t n = bar ? (size_t)(bar - p) : strlen(p);
        char *one = cbm_arena_strndup(arena, p, n);
        if (one) {
            const char *before = out;
            pxc_go_note_identity(arena, one, imp_keys, imp_vals, imp_count, &out);
            /* Of an interface, one from outside the project too: io.Closer is
             * in the registry, and any other says that the methods are not all
             * known (upstream e06485d9). */
            if (out == before && src->label && strcmp(src->label, "Interface") == 0) {
                for (int i = 0; i < imports->count; i++) {
                    const char *key = imports->items[i].local_name;
                    const char *path = imports->items[i].module_path;
                    pxc_go_note_identity(arena, one, &key, &path, 1, &out);
                }
            }
        }
        p = bar ? bar + 1 : NULL;
    }
    return out;
}

/* The names a Python package has because its __init__.py imports them
 * (`from ._client import Client`, `from .models import *`): `pkg.Client` is
 * defined in another module, so no definition carries that QN. Each becomes a
 * CBMLSPDef labelled "Reexport" that points at the definition.
 *
 * Read from the IMPORTS edges of the __init__.py, which name the definition
 * itself, also through other packages (cbm_pipeline_import_order). An edge to
 * a module or a package under its own name is a star import or `from . import
 * mod`, which look alike there: the public top-level names of that module are
 * taken, except where the package has a node of that name. For `from . import
 * mod` they are too many, but no program that runs spells them. An explicit
 * import goes before a star; two stars that disagree name nothing. */
class PxcPyExports {
  public:
    PxcPyExports(const cbm_gbuf_t *gbuf, const char *project, CBMFileResult **cache,
                 const cbm_file_info_t *files, int file_count)
        : gbuf_(gbuf), project_(project), cache_(cache), files_(files) {
        for (int i = 0; i < file_count; i++) {
            if (cache[i] && files[i].language == CBM_LANG_PYTHON && is_init(files[i].rel_path)) {
                inits_.push_back(i);
            }
        }
    }

    /* defs with the re-exports appended; *count grows. The array is unchanged
     * when it cannot grow. */
    CBMLSPDef *append(CBMLSPDef *defs, int *count) {
        if (inits_.empty()) {
            return defs;
        }
        for (int i = 0; i < *count; i++) {
            const CBMLSPDef &d = defs[i];
            if (d.lang == CBM_LANG_PYTHON && d.short_name[0] != '_' && is_target(d.label)) {
                std::string_view qn = d.qualified_name;
                size_t dot = qn.rfind('.');
                if (dot != std::string_view::npos && qn.substr(dot + 1) == d.short_name) {
                    members_[qn.substr(0, dot)].push_back(&d);
                }
            }
        }
        std::vector<CBMLSPDef> found;
        for (int fi : inits_) {
            std::string package = package_qn(files_[fi].rel_path);
            CBMArena *arena = &cache_[fi]->arena;
            const char *module = cbm_arena_strdup(arena, package.c_str());
            for (const auto &[name, target] : of(package)) {
                std::string qn = package + "." + name;
                if (!module || !target || cbm_gbuf_find_by_qn(gbuf_, qn.c_str())) {
                    continue;
                }
                CBMLSPDef d = {};
                d.qualified_name =
                    cbm_arena_sprintf(arena, "%s" CBM_PY_REEXPORT_SEP "%s", module, name.c_str());
                d.short_name = cbm_arena_strdup(arena, name.c_str());
                d.alias_target = cbm_arena_strdup(arena, target);
                d.label = "Reexport";
                d.def_module_qn = module;
                d.lang = CBM_LANG_PYTHON;
                if (d.qualified_name && d.short_name && d.alias_target) {
                    found.push_back(d);
                }
            }
        }
        if (found.empty()) {
            return defs;
        }
        auto *grown =
            (CBMLSPDef *)realloc(defs, ((size_t)*count + found.size()) * sizeof(CBMLSPDef));
        if (!grown) {
            return defs;
        }
        std::copy(found.begin(), found.end(), grown + *count);
        *count += (int)found.size();
        return grown;
    }

  private:
    /* name -> the definition's QN; NULL: two answers. Ordered, so that the
     * registry does not depend on hashing. */
    using Names = std::map<std::string, const char *>;

    static bool is_init(const char *rel) {
        static constexpr std::string_view leaf = "__init__.py";
        std::string_view path = rel ? rel : "";
        return path.ends_with(leaf) &&
               (path.size() == leaf.size() || path[path.size() - leaf.size() - 1] == '/');
    }

    static bool is_target(const char *label) {
        return cbm_label_is_type_like(label) || strcmp(label, "Function") == 0;
    }

    std::string package_qn(const char *init_rel) const {
        std::string dir = std::filesystem::path(init_rel).parent_path().generic_string();
        char *qn = cbm_pipeline_fqn_folder(project_, dir.c_str());
        std::string out = qn ? qn : "";
        free(qn);
        return out;
    }

    const Names &of(const std::string &package) {
        auto [it, added] = packages_.try_emplace(package);
        if (!added) {
            return it->second; /* done, or a cycle: what is known so far */
        }
        Names explicit_names;
        Names star_names;
        const cbm_gbuf_node_t *folder = cbm_gbuf_find_by_qn(gbuf_, package.c_str());
        const char **keys = NULL;
        const char **vals = NULL;
        int n = 0;
        if (folder && folder->file_path) {
            std::string init = std::string(folder->file_path) + "/__init__.py";
            cbm_pxc_build_import_map(gbuf_, project_, init.c_str(), CBM_LANG_PYTHON, NULL, NULL,
                                     &keys, &vals, &n);
        }
        for (int i = 0; i < n; i++) {
            const cbm_gbuf_node_t *target = cbm_gbuf_find_by_qn(gbuf_, vals[i]);
            if (!target || !target->label) {
                continue;
            }
            if (is_target(target->label)) {
                add(explicit_names, keys[i], target->qualified_name);
                continue;
            }
            bool is_package = strcmp(target->label, "Folder") == 0;
            if ((!is_package && strcmp(target->label, "Module") != 0 &&
                 strcmp(target->label, "File") != 0) ||
                strcmp(pxc_last_component(target->qualified_name), keys[i]) != 0) {
                continue;
            }
            auto members = members_.find(target->qualified_name);
            if (members != members_.end()) {
                for (const CBMLSPDef *d : members->second) {
                    add(star_names, d->short_name, d->qualified_name);
                }
            }
            if (is_package) {
                const Names inner = of(target->qualified_name); /* a copy: of() may rehash */
                for (const auto &[name, qn] : inner) {
                    if (name[0] != '_') {
                        add(star_names, name.c_str(), qn);
                    }
                }
            }
        }
        pxc_free_import_map(keys, vals, n);
        explicit_names.merge(star_names);
        Names &out = packages_[package];
        out = std::move(explicit_names);
        return out;
    }

    static void add(Names &names, const char *name, const char *qn) {
        auto [it, added] = names.try_emplace(name, qn);
        if (!added && (!it->second || !qn || strcmp(it->second, qn) != 0)) {
            it->second = NULL;
        }
    }

    const cbm_gbuf_t *gbuf_;
    const char *project_;
    CBMFileResult **cache_;
    const cbm_file_info_t *files_;
    std::vector<int> inits_;
    std::unordered_map<std::string_view, std::vector<const CBMLSPDef *>> members_;
    std::unordered_map<std::string, Names> packages_;
};

/* ── Java and Kotlin type names in the declaring file's scope ─────────
 *
 * A definition carries its return type and its supertypes as the source spells
 * them, and the JVM registrars read them far from that source: the Java one
 * qualified a bare `Mem` with the graph module, a name no type is registered
 * under, so the receiver of `p.mem().close2()` had no type whenever Pair was
 * declared in another file; the Kotlin one took the declaring package, also for
 * an imported type. Both take a dotted name as it stands, so each name is
 * replaced here, once per index, by the `<package>.<Type>` the declaring file
 * means (pxc_jvm_type_qn). A name no rule settles stays as written. */
class PxcJvmTypes {
  public:
    PxcJvmTypes(CBMFileResult **cache, CBMLSPDef *defs, int def_count,
                const std::vector<int> &def_files)
        : cache_(cache), defs_(defs), def_count_(def_count), def_files_(def_files) {}

    void resolve_all() {
        for (int i = 0; i < def_count_; i++) {
            if (pxc_is_jvm_lang(defs_[i].lang) && defs_[i].qualified_name &&
                cbm_label_is_type_like(defs_[i].label)) {
                types_.insert(defs_[i].qualified_name);
            }
        }
        if (types_.empty()) {
            return;
        }
        for (int i = 0; i < def_count_; i++) {
            CBMLSPDef &d = defs_[i];
            if (!pxc_is_jvm_lang(d.lang)) {
                continue;
            }
            enter(def_files_[i]);
            d.return_types = rewrite(d.return_types, true);
            d.embedded_types = rewrite(d.embedded_types, false);
        }
    }

  private:
    static bool name_char(char c) {
        return isalnum((unsigned char)c) || c == '_' || c == '$' || (c & 0x80);
    }

    bool known(const std::string &qn) const {
        return types_.find(std::string_view(qn)) != types_.end();
    }

    /* The imports of file `fi`, by the name each one binds. */
    void enter(int fi) {
        if (fi == file_) {
            return;
        }
        file_ = fi;
        single_.clear();
        packages_.clear();
        const CBMFileResult *r = cache_[fi];
        package_ = r->namespace_name ? r->namespace_name : "";
        for (int i = 0; i < r->imports.count; i++) {
            const CBMImport &imp = r->imports.items[i];
            if (!imp.module_path || !imp.module_path[0]) {
                continue;
            }
            std::string_view path = imp.module_path;
            path = path.substr(0, path.find(" as "));
            if (path.size() > 2 && path.substr(path.size() - 2) == ".*") {
                path.remove_suffix(2);
            } else if (imp.local_name) {
                single_.emplace(imp.local_name, path);
            }
            packages_.push_back(path); /* Java writes `a.b.*` as `a.b` */
        }
    }

    /* The registered type a dotted path names: a nested type is registered
     * directly under the package. Empty when the project has none. */
    std::string registered(std::string_view path) const {
        std::string qn(path);
        size_t last = qn.rfind('.');
        while (last != std::string::npos) {
            if (known(qn)) {
                return qn;
            }
            size_t outer = last > 0 ? qn.rfind('.', last - 1) : std::string::npos;
            if (outer == std::string::npos) {
                break;
            }
            qn.erase(outer, last - outer);
            last = outer;
        }
        return "";
    }

    /* What a name of the entered file means, or empty. An explicit import wins
     * over the package, the package over an import on demand (JLS 6.4.1). */
    std::string resolve(std::string_view name) const {
        size_t dot = name.find('.');
        std::string_view head = name.substr(0, dot);
        std::string_view rest = dot == std::string_view::npos ? "" : name.substr(dot);
        auto it = single_.find(head);
        if (it != single_.end()) {
            std::string path = std::string(it->second) + std::string(rest);
            std::string qn = registered(path);
            /* A type of a library, by the name its import gives. */
            size_t last = it->second.rfind('.');
            bool type = last != std::string_view::npos && last + 1 < it->second.size() &&
                        isupper((unsigned char)it->second[last + 1]);
            return !qn.empty() ? qn : type ? path : "";
        }
        if (!package_.empty()) {
            std::string qn = registered(std::string(package_) + "." + std::string(name));
            if (!qn.empty()) {
                return qn;
            }
        }
        for (std::string_view package : packages_) {
            std::string qn = std::string(package) + "." + std::string(name);
            if (known(qn)) {
                return qn;
            }
        }
        return dot == std::string_view::npos ? "" : registered(name);
    }

    /* `text` with every type name replaced; without the type arguments when
     * they are not wanted (a supertype is looked up by its name). */
    const char *rewrite(const char *text, bool keep_args) {
        if (!text || !text[0]) {
            return text;
        }
        std::string out;
        bool changed = false;
        int depth = 0;
        for (const char *p = text; *p;) {
            if (!keep_args && (*p == '<' || *p == '>')) {
                depth += *p == '<' ? 1 : -1;
                changed = true;
                p++;
                continue;
            }
            if (depth > 0) {
                p++;
                continue;
            }
            if (!name_char(*p) || isdigit((unsigned char)*p) || (p > text && p[-1] == '@')) {
                out += *p++;
                continue;
            }
            const char *end = p;
            while (name_char(*end) || (*end == '.' && name_char(end[1]))) {
                end++;
            }
            std::string qn = resolve(std::string_view(p, (size_t)(end - p)));
            changed = changed || !qn.empty();
            out.append(qn.empty() ? std::string_view(p, (size_t)(end - p)) : std::string_view(qn));
            p = end;
        }
        if (!changed) {
            return text;
        }
        const char *kept = cbm_arena_strndup(&cache_[file_]->arena, out.c_str(), out.size());
        return kept ? kept : text;
    }

    CBMFileResult **cache_;
    CBMLSPDef *defs_;
    int def_count_;
    const std::vector<int> &def_files_;
    std::unordered_set<std::string_view> types_;
    int file_ = -1;
    std::string_view package_;
    std::unordered_map<std::string_view, std::string_view> single_;
    std::vector<std::string_view> packages_;
};

CBMLSPDef *cbm_pxc_collect_all_defs(const cbm_pipeline_ctx_t *ctx, CBMFileResult **cache,
                                    const cbm_file_info_t *files, int file_count,
                                    const char *project_name, char **def_modules, int *out_count) {
    int total = 0;
    for (int i = 0; i < file_count; i++) {
        if (cache[i])
            total += cache[i]->defs.count;
    }
    if (total == 0) {
        *out_count = 0;
        return NULL;
    }
    CBMLSPDef *defs = (CBMLSPDef *)calloc((size_t)total, sizeof(CBMLSPDef));
    if (!defs) {
        *out_count = 0;
        return NULL;
    }
    int idx = 0;
    std::vector<int> def_files;
    def_files.reserve(total);
    for (int fi = 0; fi < file_count; fi++) {
        if (!cache[fi])
            continue;
        if (!def_modules[fi]) {
            def_modules[fi] = cbm_pipeline_fqn_module_dir(project_name, files[fi].rel_path,
                                                          pxc_module_is_dir(files[fi].language));
        }
        /* Base classes below resolve names of this file. */
        cbm_registry_index_file_begin(ctx ? ctx->gbuf : NULL, files[fi].rel_path);
        const char *namespace_name = cache[fi]->namespace_name;
        if ((!namespace_name || !namespace_name[0]) && files[fi].rel_path) {
            namespace_name =
                pxc_infer_jvm_namespace(&cache[fi]->arena, files[fi].rel_path, files[fi].language);
            if (namespace_name && namespace_name[0]) {
                cache[fi]->namespace_name = namespace_name;
            }
        }
        /* One import map per FILE (not per def or base name) for the cross-file
         * base-class resolution; built only for the languages that consume
         * resolved base QNs, only when the caller supplied a pipeline context
         * with a registry (NULL keeps the raw spelling), and only when some def
         * in the file has a base class, or a declared type in Python -- the map
         * feeds nothing else. */
        pxc_base_scope_t bs = {};
        bs.imports = &cache[fi]->imports;
        bs.project_name = project_name;
        bs.rel = files[fi].rel_path;
        bs.lang = files[fi].language;
        if (ctx && ctx->registry && ctx->gbuf && pxc_lang_resolves_base_qns(files[fi].language)) {
            bs.reg = ctx->registry;
            bs.gbuf = ctx->gbuf;
            if (pxc_file_has_base_classes(cache[fi]) ||
                (files[fi].language == CBM_LANG_PYTHON && pxc_py_file_declares_types(cache[fi]))) {
                cbm_pxc_build_import_map(ctx->gbuf, project_name, files[fi].rel_path,
                                         files[fi].language, bs.imports, NULL, &bs.imp_keys,
                                         &bs.imp_vals, &bs.imp_count);
            }
        }
        /* Go: the declaring file's import map for the type identities its
         * values and embedded types need (pxc_go_identities). */
        const char **go_keys = NULL;
        const char **go_vals = NULL;
        int go_count = 0;
        bool go_map_built = false;
        int first_def = idx;
        for (int di = 0; di < cache[fi]->defs.count; di++) {
            const CBMDefinition *src = &cache[fi]->defs.items[di];
            if (pxc_build_lsp_def(&cache[fi]->arena, src, def_modules[fi], namespace_name,
                                  files[fi].language, &defs[idx], bs.reg ? &bs : NULL) == 0) {
                if (files[fi].language == CBM_LANG_GO && ctx && ctx->gbuf &&
                    pxc_go_def_needs_identities(src)) {
                    if (!go_map_built) {
                        go_map_built = true;
                        cbm_pxc_build_import_map(ctx->gbuf, project_name, files[fi].rel_path,
                                                 files[fi].language, bs.imports, NULL, &go_keys,
                                                 &go_vals, &go_count);
                    }
                    defs[idx].go_type_identities = pxc_go_identities(
                        &cache[fi]->arena, src, &cache[fi]->imports, go_keys, go_vals, go_count);
                }
                def_files.push_back(fi);
                idx++;
            }
        }
        pxc_free_import_map(go_keys, go_vals, go_count); /* NULL-safe */
        if (files[fi].language == CBM_LANG_PYTHON) {
            pxc_fold_py_field_types(&cache[fi]->arena, cache[fi], defs, first_def, idx, &bs,
                                    def_modules[fi]);
            pxc_resolve_py_return_types(&cache[fi]->arena, defs, first_def, idx, &bs,
                                        def_modules[fi]);
        }
        cbm_registry_index_file_end();
        pxc_free_import_map(bs.imp_keys, bs.imp_vals, bs.imp_count); /* NULL-safe */
        /* Go too: struct fields are extracted as flat "Field" defs that
         * pxc_map_label drops, so without this fold every Go struct registers
         * with zero fields and field chains (h.svc.Handle()) never resolve.
         * Fields are always declared in their struct's own file. */
        if (files[fi].language == CBM_LANG_C || files[fi].language == CBM_LANG_CPP ||
            files[fi].language == CBM_LANG_CUDA || files[fi].language == CBM_LANG_GO)
            pxc_attach_cpp_fields(cache[fi], defs + first_def, idx - first_def);
        /* A generic Go type's fields typed by its own type parameters
         * (`type Box[T any] struct{ v T }`): spelled `any`, as its methods'
         * results are (pxc_go_mask_type_params). Defs and their sources pair
         * by QN; a generic type is rare, so this pass is cheap. */
        if (files[fi].language == CBM_LANG_GO) {
            for (int di = 0; di < cache[fi]->defs.count; di++) {
                const CBMDefinition *src = &cache[fi]->defs.items[di];
                if (!src->go_type_params || !src->qualified_name ||
                    !cbm_label_is_type_like(src->label))
                    continue;
                for (int k = first_def; k < idx; k++) {
                    if (defs[k].field_defs && cbm_label_is_type_like(defs[k].label) &&
                        strcmp(defs[k].qualified_name, src->qualified_name) == 0) {
                        defs[k].field_defs = pxc_go_mask_type_params(
                            &cache[fi]->arena, defs[k].field_defs, src->go_type_params, true);
                    }
                }
            }
        }
    }
    PxcCppIncludes includes(cache, files, file_count);
    pxc_attach_cpp_identity(cache, file_count, defs, idx, def_files, includes);
    PxcCppBases(cache, file_count, defs, idx, def_files, includes).resolve_all();
    if (ctx && ctx->gbuf) {
        defs = PxcPyExports(ctx->gbuf, project_name, cache, files, file_count).append(defs, &idx);
    }
    PxcJvmTypes(cache, defs, idx, def_files).resolve_all();
    *out_count = idx;
    return defs;
}

/* The declaration a Java or Kotlin import names, in the file its IMPORTS edge
 * goes to. `path` is the import as written; *tail_len gets the length of its
 * part below the package (`Type`, `Type.member`). The file gives the module its
 * QNs start with, the import's last names the rest. A member of a Kotlin
 * companion object belongs to the class in the graph. NULL when the file holds
 * no such definition (a wildcard, a generated member). */
static const cbm_gbuf_node_t *pxc_jvm_import_declaration(const cbm_gbuf_t *gbuf,
                                                         const char *project_name, const char *path,
                                                         const cbm_gbuf_node_t *target,
                                                         size_t *tail_len) {
    if (!target->file_path || !target->label) {
        return NULL;
    }
    const char *slash = strrchr(target->file_path, '/');
    char *module = cbm_pipeline_fqn_module_dir(
        project_name, target->file_path,
        pxc_module_is_dir(cbm_language_for_filename(slash ? slash + 1 : target->file_path)));
    if (!module) {
        return NULL;
    }
    const cbm_gbuf_node_t *found = NULL;
    for (const char *tail = path; tail && !found;) {
        char qn[CBM_SZ_1K];
        int n = snprintf(qn, sizeof(qn), "%s.%s", module, tail);
        static const char companion[] = ".Companion.";
        char *c = n > 0 && (size_t)n < sizeof(qn) ? strstr(qn, companion) : NULL;
        for (int pass = 0; pass < (c ? 2 : 1) && n > 0 && (size_t)n < sizeof(qn) && !found;
             pass++) {
            if (pass == 1) {
                memmove(c, c + sizeof(companion) - 2, strlen(c + sizeof(companion) - 2) + 1);
            }
            const cbm_gbuf_node_t *node = cbm_gbuf_find_by_qn(gbuf, qn);
            if (node && node->label && node->file_path && node->name &&
                strcmp(node->file_path, target->file_path) == 0 &&
                strcmp(node->label, "File") != 0 && strcmp(node->label, "Module") != 0) {
                found = node;
                *tail_len = strlen(tail);
            }
        }
        tail = strchr(tail, '.');
        if (tail) {
            tail++;
        }
    }
    free(module);
    return found;
}

/* What the import map holds for one IMPORTS edge: the target's QN, and for a
 * Java or Kotlin import the declaration it names. A File node's QN is extended
 * by none, so `Beta.size()` was no import_map hit and a variable typed `Beta`
 * had no type. The call and usage passes read the declaration's graph QN. The
 * engines (`engine_arena`) register the JVM definitions as
 * `<package>.<Type>[.<member>]` (pxc_jvm_def_qn) and read that; NULL there when
 * the declaration is not known: the engine's own scan of the import remains. */
static const char *pxc_import_value(const cbm_gbuf_t *gbuf, const char *project_name,
                                    CBMLanguage lang, const CBMImportArray *imports,
                                    const char *local, const cbm_gbuf_node_t *target,
                                    CBMArena *engine_arena) {
    if (!pxc_is_jvm_lang(lang) || !imports) {
        return target->qualified_name;
    }
    const char *path = NULL;
    for (int i = 0; i < imports->count; i++) {
        const CBMImport *imp = &imports->items[i];
        if (!imp->local_name || !imp->module_path || strcmp(imp->local_name, local) != 0) {
            continue;
        }
        if (path && strcmp(path, imp->module_path) != 0) {
            path = NULL; /* two imports of one name */
            break;
        }
        path = imp->module_path;
    }
    const char *alias = path ? strstr(path, " as ") : NULL;
    char spelled[CBM_SZ_1K];
    size_t len = path ? (alias ? (size_t)(alias - path) : strlen(path)) : 0;
    const cbm_gbuf_node_t *node = NULL;
    size_t tail_len = 0;
    if (len > 0 && len < sizeof(spelled)) {
        memcpy(spelled, path, len);
        spelled[len] = '\0';
        node = pxc_jvm_import_declaration(gbuf, project_name, spelled, target, &tail_len);
    }
    if (!node) {
        return engine_arena ? NULL : target->qualified_name;
    }
    if (!engine_arena) {
        return node->qualified_name;
    }
    /* The package is what stands before the tail. A nested type is registered
     * under it like a top-level one. */
    size_t package = len - tail_len; /* with the dot */
    const char *name = node->qualified_name + strlen(node->qualified_name);
    int names = strcmp(node->label, "Method") == 0 && strchr(spelled + package, '.') ? 2 : 1;
    while (name > node->qualified_name && (name[-1] != '.' || --names > 0)) {
        name--;
    }
    return cbm_arena_sprintf(engine_arena, "%.*s%s", (int)package, spelled, name);
}

/* Build per-file import map (local_name -> resolved module QN) from gbuf
 * IMPORTS edges. Mirrors build_import_map() in pass_parallel.c, which takes
 * the map of a Java or Kotlin file from here, as the sequential passes do.
 * `imports` and `engine_arena`: see pxc_import_value. Returns 0 with
 * *out_count = 0 when the file has no IMPORTS edges. Caller frees keys with
 * pxc_free_import_map. */
int cbm_pxc_build_import_map(const cbm_gbuf_t *gbuf, const char *project_name, const char *rel_path,
                             CBMLanguage lang, const CBMImportArray *imports,
                             CBMArena *engine_arena, const char ***out_keys, const char ***out_vals,
                             int *out_count) {
    *out_keys = NULL;
    *out_vals = NULL;
    *out_count = 0;

    char *file_qn = cbm_pipeline_fqn_compute(project_name, rel_path, "__file__");
    if (!file_qn)
        return 0;
    const cbm_gbuf_node_t *file_node = cbm_gbuf_find_by_qn(gbuf, file_qn);
    free(file_qn);
    if (!file_node)
        return 0;

    const cbm_gbuf_edge_t **edges = NULL;
    int edge_count = 0;
    int rc =
        cbm_gbuf_find_edges_by_source_type(gbuf, file_node->id, "IMPORTS", &edges, &edge_count);
    if (rc != 0 || edge_count == 0)
        return 0;

    const char **keys = (const char **)calloc((size_t)edge_count, sizeof(const char *));
    const char **vals = (const char **)calloc((size_t)edge_count, sizeof(const char *));
    if (!keys || !vals) {
        free(keys);
        free(vals);
        return 0;
    }
    int count = 0;
    for (int i = 0; i < edge_count; i++) {
        const cbm_gbuf_edge_t *e = edges[i];
        const cbm_gbuf_node_t *target = cbm_gbuf_find_by_id(gbuf, e->target_id);
        if (!target || !e->properties_json)
            continue;
        const char *start = strstr(e->properties_json, "\"local_name\":\"");
        if (!start)
            continue;
        start += strlen("\"local_name\":\"");
        const char *end = strchr(start, '"');
        if (!end || end <= start)
            continue;
        size_t n = (size_t)(end - start);
        char *local = (char *)malloc(n + 1);
        if (!local)
            continue;
        memcpy(local, start, n);
        local[n] = '\0';
        const char *value =
            pxc_import_value(gbuf, project_name, lang, imports, local, target, engine_arena);
        if (!value) {
            free(local);
            continue;
        }
        keys[count] = local;
        vals[count] = value; /* borrowed from gbuf or engine_arena */
        count++;
    }
    *out_keys = keys;
    *out_vals = vals;
    *out_count = count;
    return 0;
}

static void pxc_free_import_map(const char **keys, const char **vals, int count) {
    if (keys) {
        for (int i = 0; i < count; i++)
            free((void *)keys[i]);
        free((void *)keys);
    }
    free((void *)vals); /* vals strings borrowed from gbuf — don't free elements */
}

/* Detect TS dialect flags from a relative path. */
void cbm_pxc_ts_modes(CBMLanguage lang, const char *rel_path, bool *out_js, bool *out_jsx,
                      bool *out_dts) {
    *out_js = (lang == CBM_LANG_JAVASCRIPT);
    *out_jsx = (lang == CBM_LANG_TSX);
    *out_dts = false;
    if (!rel_path)
        return;
    size_t rl = strlen(rel_path);
    if (lang == CBM_LANG_JAVASCRIPT && rl >= 4 && strcmp(rel_path + rl - 4, ".jsx") == 0) {
        *out_jsx = true;
    }
    if (lang == CBM_LANG_TYPESCRIPT && rl >= 5 && strcmp(rel_path + rl - 5, ".d.ts") == 0) {
        *out_dts = true;
    }
}

/* Returns true when this language has a cross-file LSP wired up. */
bool cbm_pxc_has_cross_lsp(CBMLanguage lang) {
    switch (lang) {
    case CBM_LANG_GO:
    case CBM_LANG_C:
    case CBM_LANG_CPP:
    case CBM_LANG_CUDA:
    case CBM_LANG_PYTHON:
    case CBM_LANG_JAVASCRIPT:
    case CBM_LANG_TYPESCRIPT:
    case CBM_LANG_TSX:
    case CBM_LANG_PHP:
    case CBM_LANG_CSHARP: /* tier-2 prebuilt registry path (pass_parallel.c) */
    case CBM_LANG_JAVA:   /* tier-2 prebuilt registry path (pass_parallel.c) */
    case CBM_LANG_KOTLIN: /* fallback cbm_pxc_run_one path */
    case CBM_LANG_RUST:   /* fallback cbm_pxc_run_one path (manifest-aware) */
        return true;
    default:
        return false;
    }
}

/* pxc_append_results' key of one row. */
static char *pxc_row_key(CBMArena *keys, const CBMResolvedCall *rc, bool with_site) {
    if (with_site) {
        return cbm_arena_sprintf(keys, "%s\x1f%s\x1f%u", rc->caller_qn, rc->callee_qn,
                                 (unsigned)rc->source_byte);
    }
    return cbm_arena_sprintf(keys, "%s\x1f%s", rc->caller_qn, rc->callee_qn);
}

/* Append cross-file results from `src_out` (allocated in a scratch arena
 * about to be destroyed) into `dst_calls` (lives in cache_entry->arena),
 * copying every string field into dst_arena. Skips entries whose
 * (caller_qn, callee_qn) is already present — avoids inflating the array with
 * cross-file duplicates of per-file LSP output.
 *
 * Dedup uses a hash set keyed on "caller\x1fcallee", giving O(1) membership.
 * The previous linear strcmp scan made each append O(n), so a file that
 * resolved very many cross-calls turned the whole append into O(n^2) and could
 * peg a core for minutes (observed: an index hung in pxc_append_results/strcmp).
 * The key strings live in a scratch arena that is destroyed after the table.
 *
 * `rust_rows`: Rust rows carry their call site, which is part of their key and
 * is copied, and a row below the confidence floor (`lsp_unresolved`) blocks
 * nothing. Resolved alone, a file writes `super::a::run()` as an unresolved row
 * with the very callee QN that the cross-file pass then proves, and that proof
 * was dropped here. The shared-registry route appends without this filter, so
 * a project resolved differently below and above the parallel threshold. */
static void pxc_append_results(CBMArena *dst_arena, CBMResolvedCallArray *dst_calls,
                               const CBMResolvedCallArray *src_out, bool rust_rows) {
    if (!dst_calls || !src_out)
        return;

    CBMArena keys;
    cbm_arena_init(&keys);
    CBMHashTable *seen = cbm_ht_create((uint32_t)(dst_calls->count + src_out->count + 1));

    for (int i = 0; i < dst_calls->count; i++) {
        const CBMResolvedCall *rc = &dst_calls->items[i];
        if (rust_rows && rc->confidence < CBM_LSP_CONFIDENCE_FLOOR) {
            continue;
        }
        if (rc->caller_qn && rc->callee_qn) {
            char *k = pxc_row_key(&keys, rc, rust_rows);
            if (k) {
                cbm_ht_set(seen, k, (void *)(uintptr_t)1);
            }
        }
    }

    const int local_count = dst_calls->count;
    for (int j = 0; j < src_out->count; j++) {
        const CBMResolvedCall *src = &src_out->items[j];
        if (!src->caller_qn || !src->callee_qn)
            continue;
        char *k = pxc_row_key(&keys, src, rust_rows);
        if (k && cbm_ht_has(seen, k)) {
            /* #1186: PHP vendor evidence exists only in the cross-file pass.
             * The per-file pass saw the same call as a below-floor
             * `*_unindexed` row (or a typed row on a seeded vendor class), so
             * the first-wins dedup would drop the proof. Rewrite the local
             * records in place instead; one record per local occurrence. */
            if (src->strategy && strcmp(src->strategy, "php_external_receiver") == 0) {
                for (int i = 0; i < local_count; i++) {
                    CBMResolvedCall *rc = &dst_calls->items[i];
                    if (rc->caller_qn && rc->callee_qn &&
                        strcmp(rc->caller_qn, src->caller_qn) == 0 &&
                        strcmp(rc->callee_qn, src->callee_qn) == 0) {
                        rc->strategy = cbm_arena_strdup(dst_arena, src->strategy);
                        rc->confidence = src->confidence;
                        rc->reason = NULL;
                    }
                }
            }
            continue;
        }
        if (k) {
            cbm_ht_set(seen, k, (void *)(uintptr_t)1);
        }
        CBMResolvedCall dst = {};
        dst.caller_qn = cbm_arena_strdup(dst_arena, src->caller_qn);
        dst.callee_qn = cbm_arena_strdup(dst_arena, src->callee_qn);
        dst.strategy = src->strategy ? cbm_arena_strdup(dst_arena, src->strategy) : NULL;
        dst.confidence = src->confidence;
        dst.reason = src->reason ? cbm_arena_strdup(dst_arena, src->reason) : NULL;
        if (rust_rows) {
            dst.source_byte = src->source_byte;
        }
        cbm_resolvedcall_push(dst_calls, dst_arena, dst);
    }

    cbm_ht_free(seen);
    cbm_arena_destroy(&keys);
}

/* ── Rust workspace manifest (Cargo.toml) for cross-CRATE resolution ──
 *
 * cbm_pxc_run_one's signature is shared with the parallel pass
 * (pass_parallel.c) and cannot grow a manifest parameter without touching
 * that file. We therefore pass the parsed workspace manifest to the Rust
 * cross-file resolver through a file-static borrowed pointer that the
 * sequential driver (cbm_pipeline_pass_lsp_cross, below) sets up once per
 * pass run from the project's root Cargo.toml. The manifest's strings are
 * owned by `g_pxc_rust_manifest_arena`; the pointer is borrowed (NULL when
 * the project has no Cargo.toml — single-crate / non-workspace projects,
 * where in-file resolution needs no workspace metadata). */
static thread_local const CBMCargoManifest *g_pxc_rust_manifest = NULL;

void cbm_pxc_set_rust_manifest(const CBMCargoManifest *m) {
    g_pxc_rust_manifest = m;
}

const struct CBMCargoManifest *cbm_pxc_get_rust_manifest(void) {
    return g_pxc_rust_manifest;
}

/* Convert a CBMLSPDef array (the pipeline's lingua franca, go_lsp.h:73)
 * into a CBMRustLSPDef array (rust_lsp.h) inside `arena`. The two structs
 * share their first 9 string fields; CBMRustLSPDef adds `trait_qn` before
 * `is_interface` whereas CBMLSPDef has `is_interface` followed by `lang`,
 * so a memcpy is unsafe — copy field-by-field. trait_qn is left NULL
 * because the pipeline's collect-all-defs step does not carry the
 * impl-Trait-for-Type linkage; the resolver still recovers trait dispatch
 * from the in-file walk (the cross-file path only needs receiver_type).
 * Only Rust defs are kept (upstream 2ac9c33e): the def set is mixed-language,
 * and a C or Python function must never become a Rust call target (the Go
 * registrar filters the same way). *out_count gets the number kept. */
static CBMRustLSPDef *pxc_lspdefs_to_rust(CBMArena *arena, const CBMLSPDef *defs, int def_count,
                                          int *out_count) {
    *out_count = 0;
    if (!defs || def_count <= 0)
        return NULL;
    CBMRustLSPDef *out =
        (CBMRustLSPDef *)cbm_arena_alloc(arena, (size_t)def_count * sizeof(CBMRustLSPDef));
    if (!out)
        return NULL;
    int n = 0;
    for (int i = 0; i < def_count; i++) {
        if (defs[i].lang != CBM_LANG_RUST)
            continue;
        out[n].qualified_name = defs[i].qualified_name;
        out[n].short_name = defs[i].short_name;
        out[n].label = defs[i].label;
        out[n].receiver_type = defs[i].receiver_type;
        out[n].def_module_qn = defs[i].def_module_qn;
        out[n].return_types = defs[i].return_types;
        out[n].embedded_types = defs[i].embedded_types;
        out[n].field_defs = defs[i].field_defs;
        out[n].method_names_str = defs[i].method_names_str;
        out[n].trait_qn = NULL;
        out[n].is_interface = defs[i].is_interface;
        n++;
    }
    *out_count = n;
    return out;
}

/* Run cross-file LSP for a single file inside a scratch arena that gets
 * freed when the call returns. The LSP would otherwise allocate a fresh
 * type registry + stdlib + all project defs into the supplied arena, and
 * that adds up to O(N×project_size) memory if we used cache[i]->arena
 * directly across N files (test_incremental.c saw 3.5 GB peak on a
 * 1100-file repo before this fix). Output gets copied into the file's own
 * arena and merged into result->resolved_calls. */
void cbm_pxc_run_one(CBMLanguage lang, CBMFileResult *r, const char *source, int source_len,
                     const char *module_qn, const char *rel_path, CBMLSPDef *defs, int def_count,
                     const char **imp_names, const char **imp_qns, int imp_count) {
    TSTree *tree = r->cached_tree; /* may be NULL — LSP re-parses then */

    CBMArena scratch;
    cbm_arena_init(&scratch);
    CBMResolvedCallArray out;
    memset(&out, 0, sizeof(out));
    CBMResolvedCallArray field_out; /* C member-access owners (C LSP only) */
    memset(&field_out, 0, sizeof(field_out));

    switch (lang) {
    case CBM_LANG_GO:
        cbm_run_go_lsp_cross(&scratch, source, source_len, module_qn, rel_path, defs, def_count,
                             imp_names, imp_qns, imp_count, tree, &out);
        break;
    case CBM_LANG_C:
    case CBM_LANG_CPP:
    case CBM_LANG_CUDA: {
        bool cpp_mode = (lang != CBM_LANG_C);
        /* C/C++ cross LSP takes include_paths/include_ns_qns instead of
         * imports — the existing pipeline doesn't carry C-style include
         * resolution as a separate map, so pass NULL/0 and let the LSP
         * fall back to its own #include scan. */
        CBMLSPStatus status =
            cbm_run_c_lsp_cross_status(&scratch, source, source_len, module_qn, cpp_mode, defs,
                                       def_count, NULL, NULL, 0, tree, &out, &field_out);
        if (status != CBM_LSP_COMPLETE)
            cbm_c_lsp_record_failure(r, status);
        break;
    }
    case CBM_LANG_PYTHON: {
        CBMLSPStatus status = cbm_run_py_lsp_cross_status(
            &scratch, source, source_len, module_qn, defs, def_count, imp_names, imp_qns, imp_count,
            tree, &out, &r->imports, rel_path);
        if (status != CBM_LSP_COMPLETE)
            cbm_py_lsp_record_failure(r, status);
        break;
    }
    case CBM_LANG_PHP:
        /* #1186: the IMPORTS writer recorded the file's vendor `use` targets. */
        cbm_run_php_lsp_cross_ex(&scratch, source, source_len, module_qn, defs, def_count,
                                 imp_names, imp_qns, imp_count, tree, &out, r->php_vendor_qns,
                                 r->php_vendor_count);
        break;
    case CBM_LANG_JAVA:
        cbm_run_java_lsp_cross(&scratch, source, source_len, module_qn, defs, def_count, imp_names,
                               imp_qns, imp_count, tree, &out);
        break;
    case CBM_LANG_KOTLIN:
        cbm_run_kotlin_lsp_cross(&scratch, source, source_len, module_qn, defs, def_count,
                                 imp_names, imp_qns, imp_count, tree, &out);
        break;
    case CBM_LANG_RUST: {
        /* The Rust resolver wants CBMRustLSPDef (rust_lsp.h), not the
         * pipeline's CBMLSPDef — the structs share their first 9 fields
         * but diverge after, so convert into the scratch arena. The
         * workspace manifest (set once by the sequential driver) lets
         * `crate_a::foo` route across the crate boundary (#56). */
        int rust_def_count = 0;
        CBMRustLSPDef *rdefs = pxc_lspdefs_to_rust(&scratch, defs, def_count, &rust_def_count);
        cbm_run_rust_lsp_cross_with_manifest(&scratch, source, source_len, module_qn, rdefs,
                                             rust_def_count, imp_names, imp_qns, imp_count, tree,
                                             g_pxc_rust_manifest, &out);
        break;
    }
    default:
        break;
    }

    pxc_append_results(&r->arena, &r->resolved_calls, &out, lang == CBM_LANG_RUST);
    pxc_append_results(&r->arena, &r->field_refs, &field_out, false);
    cbm_arena_destroy(&scratch);
}

/* Variant of cbm_pxc_run_one for TS/JS/JSX/TSX with explicit dialect
 * flags. Same scratch-arena lifecycle as cbm_pxc_run_one. */
void cbm_pxc_run_one_ts(CBMFileResult *r, const char *source, int source_len, const char *module_qn,
                        CBMLSPDef *defs, int def_count, const char **imp_names,
                        const char **imp_qns, int imp_count, bool js_mode, bool jsx_mode,
                        bool dts_mode, const char *rel_path) {
    CBMArena scratch;
    cbm_arena_init(&scratch);
    CBMResolvedCallArray out;
    memset(&out, 0, sizeof(out));

    cbm_run_ts_lsp_cross(&scratch, source, source_len, module_qn, js_mode, jsx_mode, dts_mode, defs,
                         def_count, imp_names, imp_qns, imp_count, r->cached_tree, &out, rel_path);

    pxc_append_results(&r->arena, &r->resolved_calls, &out, false);
    cbm_arena_destroy(&scratch);
}

/* Per-file cross-LSP dispatch, shared by the PARALLEL resolve worker and the
 * SEQUENTIAL driver. One code path = one semantics: filter the global defs
 * down to the file's own+imported modules via the module-def index, resolve
 * through the shared prebuilt registry when the language has one (per-file
 * OVERLAY pattern — no registry build, no finalize), and only fall back to
 * the per-file registry build (with the FILTERED defs) for languages without
 * a shared-registry variant. Before this helper existed the sequential
 * driver fed the FULL def list into full per-file registry builds —
 * O(files x defs), which ground an 81k-file TS corpus for hours.
 *
 * `rust_shared_get` supplies the lazily-built shared Rust all-defs registry
 * (the parallel resolver owns its once-guard); NULL means "no shared rust
 * registry available" and rust NULL-filter files take the per-file build. */
/* Per-file registry-build cost counters. Surfaced by pass_parallel at the end of
 * resolve: per-file registry build cost is driven by defs_per_file, so if that
 * tracks the CORPUS rather than the file's own module plus imports, the module
 * filter is not containing the work and cross-file LSP is O(files x corpus_defs)
 * — the exact shape the in-run scaling probe cannot see. */
static cbm_atomic_uint64 g_pxc_defs_registered{0};
static cbm_atomic_uint64 g_pxc_build_files{0};
static cbm_atomic_uint64 g_pxc_filter_files{0};
static cbm_atomic_uint64 g_pxc_filter_failed{0};

void cbm_pxc_filter_stats(uint64_t *defs_registered, uint64_t *build_files, uint64_t *filter_files,
                          uint64_t *filter_failed) {
    if (defs_registered) {
        *defs_registered = atomic_load_explicit(&g_pxc_defs_registered, memory_order_relaxed);
    }
    if (build_files) {
        *build_files = atomic_load_explicit(&g_pxc_build_files, memory_order_relaxed);
    }
    if (filter_files) {
        *filter_files = atomic_load_explicit(&g_pxc_filter_files, memory_order_relaxed);
    }
    if (filter_failed) {
        *filter_failed = atomic_load_explicit(&g_pxc_filter_failed, memory_order_relaxed);
    }
}

// Ambiguity applies only to receiver diagnostics from this authored-source
// dispatch. Older/preprocessed offsets can collide with unrelated raw sites.
// Nested calls can also share an offset, so match caller AND callee leaf.
static void pxc_guard_ambiguous_cpp_receivers(CBMFileResult *result, int first_new_record) {
    constexpr size_t max_chunk_records = 4096;
    std::unordered_multimap<uint32_t, const CBMResolvedCall *> unresolved_receivers;
    auto apply_chunk = [&]() {
        for (int ci = 0; ci < result->calls.count; ++ci) {
            auto &call = result->calls.items[ci];
            if (!call.enclosing_func_qn || !call.callee_name)
                continue;
            auto range = unresolved_receivers.equal_range(call.source_byte);
            for (auto it = range.first; it != range.second; ++it) {
                const auto &diagnostic = *it->second;
                if (strcmp(diagnostic.caller_qn, call.enclosing_func_qn) == 0 &&
                    strcmp(cbm_lsp_bare_segment(diagnostic.callee_qn),
                           cbm_lsp_bare_segment(call.callee_name)) == 0) {
                    call.requires_typed_resolution = true;
                    break;
                }
            }
        }
        unresolved_receivers.clear();
    };
    // Bound scratch independently of file size. Full chunks are applied before
    // continuing; overflow never disables unrelated free-function fallback.
    for (int ri = std::max(0, first_new_record); ri < result->resolved_calls.count; ++ri) {
        const auto &call = result->resolved_calls.items[ri];
        if (!call.source_byte || !call.caller_qn || !call.callee_qn || !call.strategy ||
            strcmp(call.strategy, "lsp_unresolved") != 0 || !call.reason)
            continue;
        if (strcmp(call.reason, "unknown_receiver_type") != 0 &&
            strcmp(call.reason, "method_not_found") != 0)
            continue;
        unresolved_receivers.emplace(call.source_byte, &call);
        if (unresolved_receivers.size() == max_chunk_records)
            apply_chunk();
    }
    if (!unresolved_receivers.empty())
        apply_chunk();
}

#ifdef CBM_ENABLE_TEST_SEAMS
extern "C" void cbm_test_guard_ambiguous_cpp_receivers(CBMFileResult *result,
                                                       int first_new_record) {
    pxc_guard_ambiguous_cpp_receivers(result, first_new_record);
}
#endif

/* A Python file is resolved alone first, and there `httpx.Client()` is the
 * installed library's class in httpx's own project too (upstream 9f75a13a). A
 * file that imports a project package of the library's name (a QN segment of
 * one of its import targets) means that one: drop the external rows. */
static void pxc_drop_own_http_clients(CBMFileResult *result, const char **imp_qns, int imp_count) {
    CBMResolvedCallArray *calls = &result->resolved_calls;
    int keep = 0;
    for (int i = 0; i < calls->count; i++) {
        const CBMResolvedCall *rc = &calls->items[i];
        bool own = false;
        if (rc->strategy && rc->callee_qn && strcmp(rc->strategy, "py_external_receiver") == 0) {
            size_t len = strcspn(rc->callee_qn, ".");
            for (int k = 0; k < imp_count && !own; k++) {
                for (const char *p = imp_qns[k]; p && !own; p = strchr(p, '.')) {
                    p += *p == '.';
                    own = strncmp(p, rc->callee_qn, len) == 0 && (p[len] == '.' || !p[len]);
                }
            }
        }
        if (!own) {
            calls->items[keep++] = *rc;
        }
    }
    calls->count = keep;
}

/* A file the extractor marked lsp_skipped (its parse alone used more than its
 * share of the per-file budget, or the unified walk stopped at its own) takes
 * no cross-file resolve either: the same tree the per-file walk could not
 * afford. One check for every language and BOTH drivers -- the sequential pass
 * below and the parallel resolve worker in pass_parallel.cpp both come here. */
void cbm_pxc_dispatch_file(CBMLanguage lang, CBMFileResult *result, const char *source,
                           int source_len, const char *rel, const char *def_module,
                           const CBMCrossLspRegistries *cross_registries,
                           const CBMModuleDefIndex *module_def_index, CBMLSPDef *all_defs,
                           int all_def_count, const char **imp_keys, const char **imp_vals,
                           int imp_count, CBMTypeRegistry *(*rust_shared_get)(void *),
                           void *rust_shared_ctx) {
    if (!result || result->lsp_skipped) {
        return;
    }
    if (lang == CBM_LANG_PYTHON) {
        pxc_drop_own_http_clients(result, imp_vals, imp_count);
    }
    const int raw_cross_start = result->resolved_calls.count;
    bool used_prebuilt = false;
    CBMTypeRegistry *prebuilt =
        cross_registries ? cbm_pxc_registry_for_lang(cross_registries, lang) : NULL;
    if (prebuilt) {
        switch (lang) {
        case CBM_LANG_GO:
            /* Tier 3 (metadata-driven): pure lookup over the Tier-1
             * lsp_unresolved entries — no parse, no AST walk. Then the AST
             * walk on the shared Tier-2 registry (mirroring every other
             * language) so NAMED receivers evaluated against project-wide
             * defs -- field selectors in particular -- also resolve. The walk
             * variant is read-only, so the sealed registry is safe for
             * parallel workers. */
            cbm_go_fast_resolve_qualified_calls(result, prebuilt, imp_keys, imp_vals, imp_count);
            cbm_run_go_lsp_cross_with_registry(&result->arena, source, source_len, def_module, rel,
                                               prebuilt, imp_keys, imp_vals, imp_count,
                                               result->cached_tree, &result->resolved_calls);
            used_prebuilt = true;
            break;
        case CBM_LANG_PYTHON: {
            CBMLSPStatus status = cbm_run_py_lsp_cross_with_registry_status(
                &result->arena, source, source_len, def_module, prebuilt, imp_keys, imp_vals,
                imp_count, result->cached_tree, &result->resolved_calls, &result->imports, rel);
            if (status != CBM_LSP_COMPLETE)
                cbm_py_lsp_record_failure(result, status);
            used_prebuilt = true;
            break;
        }
        case CBM_LANG_C:
        case CBM_LANG_CPP:
        case CBM_LANG_CUDA: {
            CBMLSPStatus status = cbm_run_c_lsp_cross_with_registry_status(
                &result->arena, source, source_len, def_module, (lang != CBM_LANG_C), prebuilt,
                imp_keys, imp_vals, imp_count, result->cached_tree, &result->resolved_calls,
                &result->field_refs);
            if (status != CBM_LSP_COMPLETE)
                cbm_c_lsp_record_failure(result, status);
            // Snapshot-backed workers load the original call records after
            // registry construction, so apply the same ambiguity guard here.
            if (cbm_registry_lookup_type(prebuilt,
                                         cbm_arena_sprintf(&result->arena,
                                                           "%s.__cpp_visible.__no_weak_receiver__",
                                                           def_module))) {
                pxc_guard_ambiguous_cpp_receivers(result, raw_cross_start);
            }
            used_prebuilt = true;
            break;
        }
        case CBM_LANG_CSHARP:
            cbm_run_cs_lsp_cross_with_registry(&result->arena, source, source_len, def_module,
                                               prebuilt, imp_vals, imp_count, result->cached_tree,
                                               &result->resolved_calls);
            used_prebuilt = true;
            break;
        case CBM_LANG_JAVA:
            /* Own-FILE defs go into a per-file overlay; imports, same-package
             * siblings and stdlib all resolve through the shared base. */
            cbm_run_java_lsp_cross_with_registry(
                &result->arena, result, source, source_len, def_module, prebuilt, imp_keys,
                imp_vals, imp_count, result->cached_tree, &result->resolved_calls);
            used_prebuilt = true;
            break;
        case CBM_LANG_JAVASCRIPT:
        case CBM_LANG_TYPESCRIPT:
        case CBM_LANG_TSX: {
            /* TS: per-file OVERLAY chained to the shared base. Filter to
             * own+imports so the overlay builder can pick out own-module
             * defs without scanning the whole project. */
            bool js;
            bool jsx;
            bool dts;
            cbm_pxc_ts_modes(lang, rel, &js, &jsx, &dts);
            CBMLSPDef *ts_defs = all_defs;
            int ts_def_count = all_def_count;
            CBMLSPDef *ts_filtered = NULL;
            if (module_def_index) {
                int fc = 0;
                ts_filtered = cbm_pxc_filter_defs_for_file(module_def_index, all_defs, lang,
                                                           result->namespace_name, def_module,
                                                           imp_vals, imp_count, &fc);
                if (ts_filtered) {
                    ts_defs = ts_filtered;
                    ts_def_count = fc;
                }
            }
            cbm_run_ts_lsp_cross_with_registry(&result->arena, source, source_len, def_module, js,
                                               jsx, dts, prebuilt, ts_defs, ts_def_count, imp_keys,
                                               imp_vals, imp_count, result->cached_tree,
                                               &result->resolved_calls, rel);
            free(ts_filtered);
            used_prebuilt = true;
            break;
        }
        /* PHP falls through to the per-file build path below until its
         * overlay variant lands. */
        default:
            break;
        }
    }

    if (used_prebuilt) {
        return;
    }
    /* Fallback: gopls per-file filter + per-file registry build. RUST is
     * exempt from the module filter: its resolution is Cargo-manifest-aware
     * and a `crate_a::foo` reference routes to defs in ANOTHER workspace
     * crate — a module that is in neither own_module nor the import map, so
     * the filter starves cross-crate resolution (#56 repro red). Rust
     * therefore always resolves against the FULL def universe: the lazily
     * built shared registry when available, else a full per-file build. */
    CBMLSPDef *filtered = NULL;
    CBMLSPDef *file_defs = all_defs;
    int file_def_count = all_def_count;
    if (module_def_index && lang != CBM_LANG_RUST) {
        int filtered_count = 0;
        filtered =
            cbm_pxc_filter_defs_for_file(module_def_index, all_defs, lang, result->namespace_name,
                                         def_module, imp_vals, imp_count, &filtered_count);
        atomic_fetch_add_explicit(&g_pxc_filter_files, 1, memory_order_relaxed);
        if (filtered) {
            file_defs = filtered;
            file_def_count = filtered_count;
        } else {
            atomic_fetch_add_explicit(&g_pxc_filter_failed, 1, memory_order_relaxed);
        }
    }
    /* Charged whichever path runs: a failed filter means the file registered the
     * WHOLE corpus, which is precisely what this number exists to reveal. */
    atomic_fetch_add_explicit(&g_pxc_defs_registered, (uint64_t)file_def_count,
                              memory_order_relaxed);
    atomic_fetch_add_explicit(&g_pxc_build_files, 1, memory_order_relaxed);
    if (lang == CBM_LANG_RUST) {
        CBMTypeRegistry *shared = rust_shared_get ? rust_shared_get(rust_shared_ctx) : NULL;
        if (shared) {
            cbm_run_rust_lsp_cross_with_registry(&result->arena, source, source_len, def_module,
                                                 shared, imp_keys, imp_vals, imp_count,
                                                 result->cached_tree, cbm_pxc_get_rust_manifest(),
                                                 &result->resolved_calls,
                                                 /*result=*/NULL);
        } else {
            cbm_pxc_run_one(lang, result, source, source_len, def_module, rel, file_defs,
                            file_def_count, imp_keys, imp_vals, imp_count);
        }
    } else if (lang == CBM_LANG_JAVASCRIPT || lang == CBM_LANG_TYPESCRIPT || lang == CBM_LANG_TSX) {
        bool js;
        bool jsx;
        bool dts;
        cbm_pxc_ts_modes(lang, rel, &js, &jsx, &dts);
        cbm_pxc_run_one_ts(result, source, source_len, def_module, file_defs, file_def_count,
                           imp_keys, imp_vals, imp_count, js, jsx, dts, rel);
    } else {
        cbm_pxc_run_one(lang, result, source, source_len, def_module, rel, file_defs,
                        file_def_count, imp_keys, imp_vals, imp_count);
    }
    if (lang == CBM_LANG_CPP || lang == CBM_LANG_CUDA) {
        const char *marker =
            cbm_arena_sprintf(&result->arena, "%s.__cpp_visible.__no_weak_receiver__", def_module);
        bool ambiguous = false;
        for (int di = 0; di < file_def_count && !ambiguous; ++di) {
            for (int vi = 0; vi < file_defs[di].cpp_visible_type_count; ++vi) {
                if (strcmp(file_defs[di].cpp_visible_types[vi].name, marker) == 0) {
                    ambiguous = true;
                    break;
                }
            }
        }
        if (ambiguous)
            pxc_guard_ambiguous_cpp_receivers(result, raw_cross_start);
    }
    free(filtered);
}

const struct CBMCargoManifest *cbm_pxc_rust_manifest(const cbm_pipeline_ctx_t *ctx,
                                                     CBMArena *arena) {
    char path[1024];
    if (!ctx || !ctx->repo_path) {
        return NULL;
    }
    int n = snprintf(path, sizeof(path), "%s/Cargo.toml", ctx->repo_path);
    if (n <= 0 || (size_t)n >= sizeof(path)) {
        return NULL;
    }
    int toml_len = 0;
    char *toml = pxc_read_file(path, &toml_len);
    auto *manifest = toml && toml_len > 0
                         ? (CBMCargoManifest *)cbm_arena_alloc(arena, sizeof(CBMCargoManifest))
                         : NULL;
    if (manifest) {
        memset(manifest, 0, sizeof(*manifest));
        cbm_cargo_parse(arena, toml, toml_len, manifest);
        int kept = 0;
        for (int i = 0; i < manifest->dep_count; i++) {
            CBMCargoDep dep = manifest->deps[i];
            char *name = dep.name ? cbm_arena_strdup(arena, dep.name) : NULL;
            if (!name) {
                continue;
            }
            std::replace(name, name + strlen(name), '-', '_');
            dep.name = name;
            if (!cbm_pipeline_rust_crate_in_tree(name)) {
                manifest->deps[kept++] = dep;
            }
        }
        manifest->dep_count = kept;
    }
    free(toml); /* the parser copies into arena */
    return manifest;
}

int cbm_pipeline_pass_lsp_cross(cbm_pipeline_ctx_t *ctx, const cbm_file_info_t *files,
                                int file_count, CBMFileResult **cache, const bool *context_only) {
    if (!ctx || !files || file_count <= 0 || !cache)
        return 0;

    cbm_log_info("pass.start", "pass", "lsp_cross", "files", itoa_buf(file_count));

    /* Build the Rust workspace manifest once (only when the project has at
     * least one Rust file, to avoid an unconditional Cargo.toml read).
     * The manifest's strings live in `cargo_arena`; the resolver borrows
     * the pointer through the file-static set below. */
    bool have_rust = false;
    for (int i = 0; i < file_count; i++) {
        if (cache[i] && files[i].language == CBM_LANG_RUST) {
            have_rust = true;
            break;
        }
    }
    CBMArena cargo_arena;
    if (have_rust) {
        cbm_arena_init(&cargo_arena);
        cbm_pxc_set_rust_manifest(cbm_pxc_rust_manifest(ctx, &cargo_arena));
    }

    /* Per-file module QN cache so we don't recompute it once per def + once
     * per call. cbm_pipeline_fqn_module mallocs; freed at end. */
    char **def_modules = (char **)calloc((size_t)file_count, sizeof(char *));
    if (!def_modules) {
        cbm_log_error("pass.err", "pass", "lsp_cross", "phase", "alloc");
        return 0;
    }

    int def_count = 0;
    CBMLSPDef *all_defs = cbm_pxc_collect_all_defs(ctx, cache, files, file_count, ctx->project_name,
                                                   def_modules, &def_count);

    /* Shared prepare (mirrors run_parallel_pipeline): inverted module-def
     * index + per-language shared registries, built ONCE for the whole pass.
     * The per-file loop below then dispatches through the SAME helper the
     * parallel resolve worker uses — previously this driver handed the FULL
     * def list to full per-file registry builds (O(files x defs); the
     * ms-typescript sequential crawl). The registries live in the
     * CALLER-OWNED ctx->seq_cross_arena: resolved_calls may borrow registry
     * strings that the later calls pass still reads, so the arena must
     * outlive this pass (run_sequential_pipeline destroys it after all
     * passes; freeing here was a pass_calls use-after-free). */
    CBMModuleDefIndex *module_def_index =
        all_defs ? cbm_pxc_build_module_def_index(all_defs, def_count) : NULL;
    CBMCrossLspRegistries cross_registries = {};
    if (all_defs) {
        CBMArena *xa = &ctx->seq_cross_arena;
        if (!ctx->seq_cross_arena_live) {
            cbm_arena_init(xa);
            ctx->seq_cross_arena_live = true;
        }
        cross_registries.go = cbm_go_build_cross_registry(xa, all_defs, def_count);
        cross_registries.python = cbm_py_build_cross_registry(xa, all_defs, def_count);
        cross_registries.c = cbm_c_build_cross_registry(xa, all_defs, def_count);
        cross_registries.cs = cbm_cs_build_cross_registry(xa, all_defs, def_count);
        cross_registries.ts = cbm_ts_build_cross_registry(xa, all_defs, def_count);
        /* Java too (upstream 8e9caf94): without it every Java file of a
         * <=50-file tree resolved against its own definitions only, so a call
         * on a type declared in another file fell back to the name guess. */
        cross_registries.java = cbm_java_build_cross_registry(xa, all_defs, def_count);
    }

    int processed = 0;
    int skipped_no_lsp = 0;
    int skipped_no_source = 0;
    int per_lang_calls = 0;

    for (int i = 0; i < file_count; i++) {
        if (!cache[i] || (context_only && context_only[i]))
            continue;
        CBMLanguage lang = files[i].language;
        if ((lang == CBM_LANG_CPP || lang == CBM_LANG_CUDA) &&
            cbm_pipeline_cpp_primitives_complete(cache[i])) {
            continue;
        }
        if (!cbm_pxc_has_cross_lsp(lang)) {
            skipped_no_lsp++;
            continue;
        }

        int source_len = 0;
        char *source = pxc_read_file(files[i].path, &source_len);
        if (!source || source_len <= 0) {
            free(source);
            skipped_no_source++;
            continue;
        }

        if (!def_modules[i]) {
            def_modules[i] = cbm_pipeline_fqn_module_dir(ctx->project_name, files[i].rel_path,
                                                         pxc_module_is_dir(files[i].language));
        }

        const char **imp_keys = NULL;
        const char **imp_vals = NULL;
        int imp_count = 0;
        cbm_pxc_build_import_map(ctx->gbuf, ctx->project_name, files[i].rel_path, lang,
                                 &cache[i]->imports, &cache[i]->arena, &imp_keys, &imp_vals,
                                 &imp_count);

        /* Journal around the resolve: a hang here must be attributed to THIS
         * file, not to a stale extraction marker (the innocent-quarantine
         * failure mode). */
        cbm_index_mark_start(files[i].rel_path);
        bool was_skipped = cache[i]->lsp_skipped;
        cbm_pxc_dispatch_file(lang, cache[i], source, source_len, files[i].rel_path, def_modules[i],
                              &cross_registries, module_def_index, all_defs, def_count, imp_keys,
                              imp_vals, imp_count, NULL, NULL);
        cbm_index_mark_done(files[i].rel_path);
        /* A cross walk that stopped on a memo or depth failure (#1527) dropped
         * its output: report the file as lsp_skipped (same entry as the
         * parallel driver, pass_parallel.cpp). */
        if (!was_skipped && cache[i]->lsp_skipped && ctx->pipeline) {
            cbm_pipeline_add_file_error(ctx->pipeline, files[i].rel_path,
                                        cbm_lsp_skip_reason_name(cache[i]->lsp_skip_reason),
                                        "lsp_skipped");
        }
        per_lang_calls++;
        processed++;

        pxc_free_import_map(imp_keys, imp_vals, imp_count);
        free(source);
    }

    cbm_pxc_free_module_def_index(module_def_index);
    free(all_defs);
    /* The module-QN strings are borrowed by the shared cross registries in
     * ctx->seq_cross_arena, which deliberately outlive this pass so that
     * pass_calls can read borrowed registry strings. Freeing the strings here
     * while keeping the registries alive was a use-after-free (pass_calls
     * strcmp on a freed module QN, caught by ASan on the kernel corpus tier).
     * Ownership transfers to the ctx; released beside the arena. */
    ctx->seq_cross_def_modules = def_modules;
    ctx->seq_cross_def_module_count = file_count;

    /* Drop the borrowed manifest pointer before its arena dies, so a later
     * pass (or a stale thread-local) can never read freed manifest memory. */
    if (have_rust) {
        cbm_pxc_set_rust_manifest(NULL);
        cbm_arena_destroy(&cargo_arena);
    }

    cbm_log_info("pass.done", "pass", "lsp_cross", "files_processed", itoa_buf(processed),
                 "files_skipped_no_lsp", itoa_buf(skipped_no_lsp), "files_skipped_no_source",
                 itoa_buf(skipped_no_source), "defs_total", itoa_buf(def_count), "lsp_calls",
                 itoa_buf(per_lang_calls));
    return 0;
}

/* ── Per-module def index (gopls "package summary" pattern) ──── */

typedef struct {
    int count;
    int cap;
    int *indices; /* malloc'd; indices into the caller's all_defs[] */
} pxc_module_entry_t;

struct CBMModuleDefIndex {
    CBMHashTable *ht;           /* module_qn → pxc_module_entry_t* */
    CBMHashTable *namespace_ht; /* declared package/namespace → pxc_module_entry_t* */
    int def_count;              /* total entries in the all_defs[] array */
};

/* cbm_ht_foreach callback: free each pxc_module_entry_t. */
static void pxc_module_entry_free_cb(const char *key, void *value, void *userdata) {
    (void)key;
    (void)userdata;
    pxc_module_entry_t *e = (pxc_module_entry_t *)value;
    if (!e)
        return;
    free(e->indices);
    free(e);
}
static pxc_module_entry_t *pxc_module_entry_get_or_create(CBMHashTable *ht, const char *key) {
    if (!ht || !key || !key[0]) {
        return NULL;
    }
    pxc_module_entry_t *e = (pxc_module_entry_t *)cbm_ht_get(ht, key);
    if (e) {
        return e;
    }
    e = (pxc_module_entry_t *)calloc(1, sizeof(*e));
    if (!e) {
        return NULL;
    }
    e->cap = 8;
    e->indices = (int *)calloc((size_t)e->cap, sizeof(*e->indices));
    if (!e->indices) {
        free(e);
        return NULL;
    }
    cbm_ht_set(ht, key, e);
    return e;
}

static void pxc_module_entry_add_index(pxc_module_entry_t *e, int index) {
    if (!e) {
        return;
    }
    if (e->count >= e->cap) {
        int new_cap = e->cap * 2;
        int *new_indices = (int *)realloc(e->indices, (size_t)new_cap * sizeof(*new_indices));
        if (!new_indices) {
            return;
        }
        e->indices = new_indices;
        e->cap = new_cap;
    }
    e->indices[e->count++] = index;
}

static bool pxc_def_lang_matches(CBMLanguage caller_lang, CBMLanguage def_lang);

static int pxc_mark_entry_defs(bool *selected, const pxc_module_entry_t *e,
                               const CBMLSPDef *all_defs, CBMLanguage caller_lang) {
    if (!selected || !e) {
        return 0;
    }
    int added = 0;
    for (int j = 0; j < e->count; j++) {
        int idx = e->indices[j];
        const CBMLSPDef *def = &all_defs[idx];
        if (!pxc_def_lang_matches(caller_lang, def->lang) || selected[idx]) {
            continue;
        }
        selected[idx] = true;
        added++;
    }
    return added;
}

static bool pxc_is_jvm_lang(CBMLanguage lang) {
    return lang == CBM_LANG_JAVA || lang == CBM_LANG_KOTLIN;
}

static bool pxc_def_lang_matches(CBMLanguage caller_lang, CBMLanguage def_lang) {
    if (pxc_is_jvm_lang(caller_lang)) {
        return pxc_is_jvm_lang(def_lang);
    }
    return true;
}

static void pxc_mark_module_defs(const CBMModuleDefIndex *idx, bool *selected,
                                 const CBMLSPDef *all_defs, CBMLanguage caller_lang,
                                 const char *module_qn, int *total) {
    if (!idx || !idx->ht || !module_qn || !module_qn[0]) {
        return;
    }
    pxc_module_entry_t *e = (pxc_module_entry_t *)cbm_ht_get(idx->ht, module_qn);
    if (!e && caller_lang == CBM_LANG_PYTHON) {
        /* A Python package is named by its directory (`proj.pkg`) while its
         * definitions live in the `proj.pkg.__init__` module (upstream
         * 132ded8c). Probe that module when the plain key misses. */
        static const char init_seg[] = ".__init__";
        size_t len = strlen(module_qn);
        char *candidate = len < SIZE_MAX - sizeof(init_seg)
                              ? static_cast<char *>(malloc(len + sizeof(init_seg)))
                              : NULL;
        if (candidate) {
            memcpy(candidate, module_qn, len);
            memcpy(candidate + len, init_seg, sizeof(init_seg));
            e = (pxc_module_entry_t *)cbm_ht_get(idx->ht, candidate);
            free(candidate);
        }
    }
    int added = pxc_mark_entry_defs(selected, e, all_defs, caller_lang);
    if (total) {
        *total += added;
    }
}

CBMModuleDefIndex *cbm_pxc_build_module_def_index(CBMLSPDef *all_defs, int def_count) {
    if (!all_defs || def_count <= 0) {
        return NULL;
    }

    CBMHashTable *ht = cbm_ht_create(64);
    CBMHashTable *namespace_ht = cbm_ht_create(64);
    if (!ht || !namespace_ht) {
        cbm_ht_free(ht);
        cbm_ht_free(namespace_ht);
        return NULL;
    }

    /* Single pass: index each def by file module and by declared package.
     * JVM mixed roots (`src/main/java` + `src/main/kotlin`) share the
     * declared package, not the path-derived module prefix. */
    for (int i = 0; i < def_count; i++) {
        pxc_module_entry_add_index(pxc_module_entry_get_or_create(ht, all_defs[i].def_module_qn),
                                   i);
        pxc_module_entry_add_index(
            pxc_module_entry_get_or_create(namespace_ht, all_defs[i].namespace_name), i);
    }

    CBMModuleDefIndex *idx = (CBMModuleDefIndex *)calloc(1, sizeof(*idx));
    if (!idx) {
        cbm_ht_foreach(ht, pxc_module_entry_free_cb, NULL);
        cbm_ht_free(ht);
        cbm_ht_foreach(namespace_ht, pxc_module_entry_free_cb, NULL);
        cbm_ht_free(namespace_ht);
        return NULL;
    }
    idx->ht = ht;
    idx->namespace_ht = namespace_ht;
    idx->def_count = def_count;
    return idx;
}

void cbm_pxc_free_module_def_index(CBMModuleDefIndex *idx) {
    if (!idx) {
        return;
    }
    if (idx->ht) {
        cbm_ht_foreach(idx->ht, pxc_module_entry_free_cb, NULL);
        cbm_ht_free(idx->ht);
    }
    if (idx->namespace_ht) {
        cbm_ht_foreach(idx->namespace_ht, pxc_module_entry_free_cb, NULL);
        cbm_ht_free(idx->namespace_ht);
    }
    free(idx);
}

CBMLSPDef *cbm_pxc_filter_defs_for_file(const CBMModuleDefIndex *idx, CBMLSPDef *all_defs,
                                        CBMLanguage caller_lang, const char *caller_namespace,
                                        const char *own_module, const char *const *imp_qns,
                                        int imp_count, int *out_count) {
    if (out_count) {
        *out_count = 0;
    }
    if (!idx || !idx->ht || !all_defs || !out_count || idx->def_count <= 0) {
        return NULL;
    }

    bool *selected = (bool *)calloc((size_t)idx->def_count, sizeof(*selected));
    if (!selected) {
        return NULL;
    }

    int total = 0;
    pxc_mark_module_defs(idx, selected, all_defs, caller_lang, own_module, &total);
    for (int i = 0; i < imp_count; i++) {
        pxc_mark_module_defs(idx, selected, all_defs, caller_lang, imp_qns[i], &total);
    }
    /* A JVM import names `<package>.<Type>[.<member>]`: the definitions of that
     * package, as those of the caller's own, so that what an imported type's
     * method returns is known too. */
    for (int i = 0; pxc_is_jvm_lang(caller_lang) && idx->namespace_ht && i < imp_count; i++) {
        std::string package = imp_qns[i] ? imp_qns[i] : "";
        for (int cut = 0; cut < 2; cut++) {
            size_t dot = package.rfind('.');
            if (dot == std::string::npos) {
                break;
            }
            package.resize(dot);
            pxc_module_entry_t *e =
                (pxc_module_entry_t *)cbm_ht_get(idx->namespace_ht, package.c_str());
            if (e) {
                total += pxc_mark_entry_defs(selected, e, all_defs, caller_lang);
                break;
            }
        }
    }
    if (pxc_is_jvm_lang(caller_lang) && caller_namespace && caller_namespace[0] &&
        idx->namespace_ht) {
        pxc_module_entry_t *e =
            (pxc_module_entry_t *)cbm_ht_get(idx->namespace_ht, caller_namespace);
        total += pxc_mark_entry_defs(selected, e, all_defs, caller_lang);
    }

    if (total == 0) {
        free(selected);
        return NULL;
    }

    CBMLSPDef *out = (CBMLSPDef *)malloc((size_t)total * sizeof(CBMLSPDef));
    if (!out) {
        free(selected);
        return NULL;
    }

    int n = 0;
    for (int i = 0; i < idx->def_count; i++) {
        if (selected[i]) {
            out[n++] = all_defs[i];
        }
    }
    *out_count = n;
    free(selected);
    return out;
}

/* ── The project as the resolvers see it ─────────────────────────── */

static CBMLanguage pxc_family(CBMLanguage lang) {
    switch (lang) {
    case CBM_LANG_C:
    case CBM_LANG_CUDA:
        return CBM_LANG_CPP;
    case CBM_LANG_JAVASCRIPT:
    case CBM_LANG_TSX:
        return CBM_LANG_TYPESCRIPT;
    case CBM_LANG_KOTLIN:
        return CBM_LANG_JAVA;
    default:
        return lang;
    }
}

bool cbm_pxc_same_family(CBMLanguage a, CBMLanguage b) {
    return pxc_family(a) == pxc_family(b);
}

void cbm_pxc_project_build(cbm_pxc_project_t *out, const cbm_pipeline_ctx_t *ctx,
                           const cbm_file_info_t *files, int file_count, CBMFileResult **cache) {
    *out = {};
    cbm_arena_init(&out->arena);
    char env[CBM_SZ_16];
    if (cbm_safe_getenv("CBM_DISABLE_LSP_CROSS", env, sizeof(env), nullptr)) {
        cbm_log_info("lsp_cross.skipped", "reason", "CBM_DISABLE_LSP_CROSS env set");
        return;
    }
    out->def_modules = (char **)calloc((size_t)file_count + 1, sizeof(char *));
    if (!out->def_modules) {
        return;
    }
    out->file_count = file_count;
    out->defs = cbm_pxc_collect_all_defs(ctx, cache, files, file_count, ctx->project_name,
                                         out->def_modules, &out->def_count);
    if (!out->defs) {
        return;
    }
    out->index = cbm_pxc_build_module_def_index(out->defs, out->def_count);
    CBMCrossLspRegistries *r = &out->registries;
    r->go = cbm_go_build_cross_registry(&out->arena, out->defs, out->def_count);
    r->python = cbm_py_build_cross_registry(&out->arena, out->defs, out->def_count);
    r->c = cbm_c_build_cross_registry(&out->arena, out->defs, out->def_count);
    r->cs = cbm_cs_build_cross_registry(&out->arena, out->defs, out->def_count);
    r->ts = cbm_ts_build_cross_registry(&out->arena, out->defs, out->def_count);
    r->java = cbm_java_build_cross_registry(&out->arena, out->defs, out->def_count);
    /* Rust: built lazily, on the first rust file that sees every definition,
     * inside cbm_parallel_resolve. */
}

void cbm_pxc_project_free(cbm_pxc_project_t *project) {
    cbm_pxc_free_module_def_index(project->index);
    cbm_arena_destroy(&project->arena);
    free(project->defs);
    for (int i = 0; project->def_modules && i < project->file_count; i++) {
        free(project->def_modules[i]);
    }
    free(project->def_modules);
    *project = {};
}
