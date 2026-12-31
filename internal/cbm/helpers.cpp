#include "helpers.h"
#include "arena.h" // CBMArena, cbm_arena_alloc/strdup/strndup/sprintf
#include "cbm.h"   // CBMExtractCtx, CBMLanguage, CBM_LANG_*, EFCEntry, EFC_SIZE
#include "lang_specs.h"
#include "tree_sitter/api.h" // TSNode, ts_node_*
#include "foundation/constants.h"
#include "foundation/compat.h" // CBM_TLS
#include "foundation/log.h"    // cbm_log_error -- walker stack allocation failure
#include <algorithm>           // std::find_if
#include <iterator>            // std::begin/std::end on an array
#include <limits.h>            // INT_MAX
#include <stdint.h>            // SIZE_MAX
#include <stdio.h>             // snprintf
#include <stdlib.h>            // calloc/free for the symbol-set cache, walker stacks
#include <string.h>

const char *cbm_overload_at(const CBMFileResult *result, uint32_t offset) {
    int low = 0, high = result->overload_count;
    while (low < high) {
        int mid = low + (high - low) / 2;
        if (result->overloads[mid].byte_offset < offset)
            low = mid + 1;
        else
            high = mid;
    }
    return low < result->overload_count && result->overloads[low].byte_offset == offset
               ? result->overloads[low].qualified_name
               : nullptr;
}

const char *cbm_overload_qn(CBMArena *arena, const char *family, uint32_t offset) {
    return cbm_arena_sprintf(arena, "%s@overload_%u", family, offset);
}

const char *cbm_overload_family(CBMArena *arena, const char *qualified_name) {
    const char *suffix = qualified_name ? strstr(qualified_name, "@overload_") : nullptr;
    return suffix ? cbm_arena_strndup(arena, qualified_name, suffix - qualified_name) : nullptr;
}

enum {
    MIN_ROUTE_LEN = 3,
    MIN_SYS_PATH_LEN = 4,
    MAX_ROUTE_SCAN = 20,
    MIN_HEX_LEN = 3,
    MAX_HEX_NAME_LEN = 64,
    INIT_FILE_LEN = 8,  /* strlen("__init__") */
    INDEX_FILE_LEN = 5, /* strlen("index") */
    NOT_FOUND = -1,
};

/* Prefix length helper for strncmp with string literals. */
#define SLEN(s) (sizeof(s) - SKIP_ONE)
#include <stdint.h> // uint32_t
#include <string.h>
#include <ctype.h>
#include <stdio.h>

// --- Portable substring search ---

// Hand-rolled memmem: does not rely on the system memmem (GNU/BSD-only;
// msys2-clang on Windows lacks it), so it compiles identically everywhere.
void *cbm_memmem(const void *haystack, size_t haystack_len, const void *needle, size_t needle_len) {
    if (needle_len == 0) {
        return (void *)haystack;
    }
    if (needle_len > haystack_len) {
        return NULL;
    }
    const char *h = (const char *)haystack;
    size_t last = haystack_len - needle_len;
    for (size_t i = 0; i <= last; i++) {
        if (memcmp(h + i, needle, needle_len) == 0) {
            return (void *)(h + i);
        }
    }
    return NULL;
}

// --- Node text extraction ---

char *cbm_node_text(CBMArena *a, TSNode node, const char *source) {
    uint32_t start = ts_node_start_byte(node);
    uint32_t end = ts_node_end_byte(node);
    if (end <= start) {
        return cbm_arena_strdup(a, "");
    }
    return cbm_arena_strndup(a, source + start, end - start);
}

// --- Keyword sets per language ---

static const char *go_keywords[] = {
    "break",       "case",    "chan",   "const",   "continue", "default", "defer",  "else",
    "fallthrough", "for",     "func",   "go",      "goto",     "if",      "import", "interface",
    "map",         "package", "range",  "return",  "select",   "struct",  "switch", "type",
    "var",         "true",    "false",  "nil",     "iota",     "append",  "cap",    "close",
    "complex",     "copy",    "delete", "imag",    "len",      "make",    "new",    "panic",
    "print",       "println", "real",   "recover", NULL};

static const char *python_keywords[] = {
    "False",   "None",     "True",     "and",    "as",        "assert",   "async",    "await",
    "break",   "class",    "continue", "def",    "del",       "elif",     "else",     "except",
    "finally", "for",      "from",     "global", "if",        "import",   "in",       "is",
    "lambda",  "nonlocal", "not",      "or",     "pass",      "raise",    "return",   "try",
    "while",   "with",     "yield",    "self",   "cls",       "__init__", "__name__", "__main__",
    "super",   "print",    "len",      "range",  "enumerate", "zip",      "map",      "filter",
    "type",    "int",      "str",      "float",  "bool",      "list",     "dict",     "set",
    "tuple",   "bytes",    NULL};

static const char *js_keywords[] = {
    "break",       "case",         "catch",         "class",    "const",       "continue",
    "debugger",    "default",      "delete",        "do",       "else",        "export",
    "extends",     "false",        "finally",       "for",      "function",    "if",
    "import",      "in",           "instanceof",    "let",      "new",         "null",
    "return",      "super",        "switch",        "this",     "throw",       "true",
    "try",         "typeof",       "undefined",     "var",      "void",        "while",
    "with",        "yield",        "async",         "await",    "of",          "static",
    "get",         "set",          "from",          "as",       "constructor", "prototype",
    "console",     "window",       "document",      "process",  "module",      "exports",
    "require",     "Array",        "Object",        "String",   "Number",      "Boolean",
    "Symbol",      "Map",          "Set",           "Promise",  "Error",       "RegExp",
    "Date",        "Math",         "JSON",          "parseInt", "parseFloat",  "setTimeout",
    "setInterval", "clearTimeout", "clearInterval", NULL};

static const char *rust_keywords[] = {
    "as",        "async",        "await",    "break",         "const",  "continue",
    "crate",     "dyn",          "else",     "enum",          "extern", "false",
    "fn",        "for",          "if",       "impl",          "in",     "let",
    "loop",      "match",        "mod",      "move",          "mut",    "pub",
    "ref",       "return",       "self",     "Self",          "static", "struct",
    "super",     "trait",        "true",     "type",          "unsafe", "use",
    "where",     "while",        "abstract", "become",        "box",    "do",
    "final",     "macro",        "override", "priv",          "try",    "typeof",
    "unsized",   "virtual",      "yield",    "Some",          "None",   "Ok",
    "Err",       "Vec",          "String",   "Box",           "Rc",     "Arc",
    "Option",    "Result",       "println",  "eprintln",      "format", "write",
    "writeln",   "print",        "eprint",   "panic",         "assert", "assert_eq",
    "assert_ne", "debug_assert", "todo",     "unimplemented", "cfg",    "derive",
    "test",      "allow",        "deny",     "warn",          "forbid", "deprecated",
    NULL};

static const char *java_keywords[] = {
    "abstract",  "assert",       "boolean",     "break",      "byte",    "case",       "catch",
    "char",      "class",        "const",       "continue",   "default", "do",         "double",
    "else",      "enum",         "extends",     "false",      "final",   "finally",    "float",
    "for",       "goto",         "if",          "implements", "import",  "instanceof", "int",
    "interface", "long",         "native",      "new",        "null",    "package",    "private",
    "protected", "public",       "return",      "short",      "static",  "strictfp",   "super",
    "switch",    "synchronized", "this",        "throw",      "throws",  "transient",  "true",
    "try",       "void",         "volatile",    "while",      "var",     "record",     "sealed",
    "permits",   "yield",        "System",      "String",     "Integer", "Long",       "Double",
    "Float",     "Boolean",      "Object",      "List",       "Map",     "Set",        "Optional",
    "Stream",    "Arrays",       "Collections", NULL};

/* Kotlin hard keywords (those reserved everywhere). Kotlin does NOT reserve
 * primitive type names — `double`, `int`, `float`, `boolean` are ordinary
 * identifiers (the types are `Double`, `Int`, …), so a function named
 * `fun double()` is legal and must NOT be filtered as a keyword the way the
 * Java list (which lists Java primitives) would.  Soft/modifier keywords
 * (`data`, `open`, `sealed`, `suspend`, …) are context-sensitive and usable as
 * identifiers, so they are intentionally omitted. */
static const char *kotlin_keywords[] = {
    "as",     "break", "class", "continue",  "do",   "else", "false",     "for",
    "fun",    "if",    "in",    "interface", "is",   "null", "object",    "package",
    "return", "super", "this",  "throw",     "true", "try",  "typealias", "typeof",
    "val",    "var",   "when",  "while",     NULL};

static const char *generic_keywords[] = {
    "true",     "false",     "null",      "nil",    "None",   "undefined", "void",    "if",
    "else",     "for",       "while",     "do",     "switch", "case",      "default", "break",
    "continue", "return",    "throw",     "try",    "catch",  "finally",   "class",   "struct",
    "enum",     "interface", "trait",     "impl",   "import", "export",    "package", "module",
    "use",      "require",   "include",   "new",    "delete", "this",      "self",    "super",
    "public",   "private",   "protected", "static", "const",  "var",       "let",     "function",
    "def",      "fn",        "func",      "fun",    "proc",   "sub",       "method",  "async",
    "await",    "yield",     NULL};

/* Puppet reserves control-flow words but NOT `include`/`require`/`contain`,
 * which are ordinary built-in functions invoked as calls. Using the generic
 * list would wrongly drop `include`/`require` call edges, so Puppet gets its
 * own reserved-word set that omits them. */
static const char *puppet_keywords[] = {"true",   "false",  "undef",    "if",      "elsif",  "else",
                                        "unless", "case",   "and",      "or",      "in",     "node",
                                        "class",  "define", "inherits", "default", "return", NULL};

// True when `label` names a type-like container definition (see cbm.h). Single
// source of truth for the type-resolution / registry / IMPLEMENTS / LSP-type
// consumers — adding a label here updates them all.
bool cbm_label_is_type_like(const char *label) {
    if (!label) {
        return false;
    }
    return strcmp(label, "Class") == 0 || strcmp(label, "Struct") == 0 ||
           strcmp(label, "Interface") == 0 || strcmp(label, "Enum") == 0 ||
           strcmp(label, "Type") == 0 || strcmp(label, "Trait") == 0;
}

// True when `label` names a data relation: SQL CREATE TABLE / CREATE VIEW, and a
// dbt Model (a Jinja-templated .sql file, which materializes as a warehouse
// table or view). Relations live in the registry so FROM/JOIN and dbt ref()
// lineage can resolve, and sharing ONE label class is what lets a dbt model's
// ref() reach a Table declared in plain DDL elsewhere in the same repository.
// They are deliberately NOT type-like: they must never satisfy inheritance,
// impl-receiver, semantic-type or LSP-registrar lookups, and resolver fallbacks
// treat them as lineage-only targets.
bool cbm_label_is_relation(const char *label) {
    if (!label) {
        return false;
    }
    return strcmp(label, "Table") == 0 || strcmp(label, "View") == 0 || strcmp(label, "Model") == 0;
}

// True when `label` belongs in the cross-file name registry. Single source of
// truth for every registry-seeding site: the full, parallel and incremental
// pipelines MUST admit the same set, or an incremental re-resolve diverges from
// a clean full reindex.
bool cbm_label_is_registry_symbol(const char *label) {
    if (!label) {
        return false;
    }
    return strcmp(label, "Function") == 0 || strcmp(label, "Method") == 0 ||
           strcmp(label, "OverloadSet") == 0 || cbm_label_is_type_like(label) ||
           strcmp(label, "Variable") == 0 || strcmp(label, "Field") == 0 ||
           cbm_label_is_relation(label);
}

bool cbm_is_keyword(const char *name, CBMLanguage lang) {
    if (!name || !name[0]) {
        return true;
    }

    const char **keywords;
    switch (lang) {
    case CBM_LANG_GO:
        keywords = go_keywords;
        break;
    case CBM_LANG_PYTHON:
        keywords = python_keywords;
        break;
    case CBM_LANG_JAVASCRIPT:
    case CBM_LANG_TYPESCRIPT:
    case CBM_LANG_TSX:
        keywords = js_keywords;
        break;
    case CBM_LANG_RUST:
        keywords = rust_keywords;
        break;
    case CBM_LANG_JAVA:
    case CBM_LANG_SCALA:
        keywords = java_keywords;
        break;
    case CBM_LANG_KOTLIN:
        keywords = kotlin_keywords;
        break;
    case CBM_LANG_PUPPET:
        keywords = puppet_keywords;
        break;
    default:
        keywords = generic_keywords;
        break;
    }

    for (const char **kw = keywords; *kw; kw++) {
        if (strcmp(name, *kw) == 0) {
            return true;
        }
    }
    return false;
}

// Builtins that appear in the keyword set above (so they are suppressed as bare
// usages) but for which we mint a real graph node and an LSP resolution, so a
// CALL to them must still be extracted. MUST stay in sync with kPyBuiltinNodes
// in internal/cbm/lsp/py_builtins.c — every entry here has a "builtins.<name>"
// node, so the resulting CALLS edge always has a target (never Module-sourced).
static const char *python_resolvable_builtins[] = {"len",  "print", "str",   "int",
                                                   "list", "dict",  "range", NULL};

bool cbm_is_resolvable_builtin(const char *name, CBMLanguage lang) {
    if (!name || !name[0]) {
        return false;
    }
    if (lang != CBM_LANG_PYTHON) {
        return false;
    }
    for (const char **b = python_resolvable_builtins; *b; b++) {
        if (strcmp(name, *b) == 0) {
            return true;
        }
    }
    return false;
}

// --- Export detection ---

bool cbm_is_exported(const char *name, CBMLanguage lang) {
    if (!name || !name[0]) {
        return false;
    }
    switch (lang) {
    case CBM_LANG_GO:
        return (name[0] >= 'A' && name[0] <= 'Z');
    case CBM_LANG_PYTHON:
        return (name[0] != '_');
    case CBM_LANG_JAVA:
    case CBM_LANG_CSHARP:
    case CBM_LANG_KOTLIN:
        return (name[0] >= 'A' && name[0] <= 'Z');
    default:
        return true;
    }
}

// --- Test file detection ---

static bool has_suffix(const char *str, const char *suffix) {
    size_t slen = strlen(str);
    size_t xlen = strlen(suffix);
    if (xlen > slen) {
        return false;
    }
    return strcmp(str + slen - xlen, suffix) == 0;
}

static bool has_prefix(const char *str, const char *prefix) {
    return strncmp(str, prefix, strlen(prefix)) == 0;
}

// Extract basename from path
static const char *path_basename(const char *path) {
    const char *last = strrchr(path, '/');
    return last ? last + SKIP_ONE : path;
}

// True when seg[0..len) is the lowercase ASCII word `word`, case ignored.
static bool segment_is(const char *seg, size_t len, const char *word) {
    if (strlen(word) != len) {
        return false;
    }
    for (size_t i = 0; i < len; i++) {
        char c = seg[i] >= 'A' && seg[i] <= 'Z' ? (char)(seg[i] - 'A' + 'a') : seg[i];
        if (c != word[i]) {
            return false;
        }
    }
    return true;
}

// The directory half of the test rule: true when a segment of path[0..dir_end)
// names a test directory. Whole segments only (latest/, contest/ are not
// tests), case ignored (Tests/ is the C#, Swift and PHP convention). In a
// .java/.kt file whose last source set is src/main/, the packages below it are
// production code whatever they are called (upstream 64216da7).
static bool path_in_test_dir(const char *path, size_t dir_end, bool jvm) {
    static const char *const dirs[] = {"test", "tests", "spec", "__tests__", "testdata"};
    const char *prev = NULL;
    size_t prev_len = 0;
    bool in_jvm_main = false;
    for (const char *seg = path; seg < path + dir_end;) {
        const char *slash = (const char *)memchr(seg, '/', (size_t)(path + dir_end - seg));
        size_t len = (size_t)((slash ? slash : path + dir_end) - seg);
        bool under_src = prev && prev_len == 3 && memcmp(prev, "src", 3) == 0;
        if (under_src &&
            (segment_is(seg, len, "test") || segment_is(seg, len, "integrationtest"))) {
            return true;
        }
        if (jvm && under_src && segment_is(seg, len, "main")) {
            in_jvm_main = true;
        }
        for (size_t i = 0; !in_jvm_main && i < sizeof(dirs) / sizeof(dirs[0]); i++) {
            if (segment_is(seg, len, dirs[i])) {
                return true;
            }
        }
        prev = seg;
        prev_len = len;
        seg += len + SKIP_ONE;
    }
    return false;
}

// `stem` (length `len`) ends with `suffix` and something precedes it.
static bool stem_has_suffix(const char *stem, size_t len, const char *suffix) {
    size_t n = strlen(suffix);
    return len > n && memcmp(stem + len - n, suffix, n) == 0;
}

static bool ext_in(const char *ext, const char *const *exts) {
    for (; *exts; exts++) {
        if (strcmp(ext, *exts) == 0) {
            return true;
        }
    }
    return false;
}

// The file-name half of the test rule. The extension selects the language's
// convention, so no caller needs to know the language.
static bool is_test_basename(const char *base) {
    static const char *const js[] = {".js",  ".jsx", ".ts",  ".tsx", ".mjs",
                                     ".cjs", ".mts", ".cts", NULL};
    static const char *const jvm[] = {".java", ".kt", NULL};
    static const char *const tests_file[] = {".py", ".rs", NULL};
    static const char *const shell[] = {".sh", ".bash", ".zsh", NULL};
    const char *ext = strrchr(base, '.');
    if (ext && ext_in(ext, shell)) {
        // No convention: test_lib.sh is what build and release scripts source.
        return false;
    }
    if (ext && strcmp(ext, ".go") == 0) {
        // The go tool's own rule: test_grpc.pb.go is compiled into the package.
        return has_suffix(base, "_test.go");
    }
    if (has_prefix(base, "test_")) {
        return true;
    }
    if (!ext || ext == base) {
        return false;
    }
    size_t len = (size_t)(ext - base);
    if (stem_has_suffix(base, len, "_test") || stem_has_suffix(base, len, "_unittest")) {
        return true;
    }
    if (ext_in(ext, tests_file)) { // Django's app/tests.py, Rust's `mod tests;`
        return segment_is(base, len, "tests");
    }
    if (ext_in(ext, js)) {
        return strstr(base, ".test.") || strstr(base, ".spec.") ||
               stem_has_suffix(base, len, "_spec");
    }
    if (ext_in(ext, jvm)) {
        // *Spec is a test only in a test directory: PodSpec.java and
        // RetrySpec.kt are production classes. IT needs a lowercase letter
        // before it (OrderIT, not AUDIT).
        return stem_has_suffix(base, len, "Test") || stem_has_suffix(base, len, "Tests") ||
               (stem_has_suffix(base, len, "IT") && base[len - 3] >= 'a' && base[len - 3] <= 'z');
    }
    if (strcmp(ext, ".scala") == 0) {
        return has_suffix(base, "Test.scala") || has_suffix(base, "Spec.scala");
    }
    if (strcmp(ext, ".cs") == 0) {
        return has_suffix(base, "Test.cs") || has_suffix(base, "Tests.cs");
    }
    if (strcmp(ext, ".rb") == 0) {
        return stem_has_suffix(base, len, "_spec");
    }
    return has_suffix(base, "Test.php");
}

bool cbm_is_test_path(const char *path) {
    if (!path || !path[0]) {
        return false;
    }
    const char *base = path_basename(path);
    bool jvm = has_suffix(base, ".java") || has_suffix(base, ".kt");
    return is_test_basename(base) || path_in_test_dir(path, (size_t)(base - path), jvm);
}

bool cbm_is_test_file(const char *rel_path, CBMLanguage lang) {
    // MATLAB's class-based tests share the .m extension with Objective-C, so
    // only the detected language can tell them.
    return cbm_is_test_path(rel_path) ||
           (rel_path && lang == CBM_LANG_MATLAB && has_prefix(path_basename(rel_path), "Test"));
}

// --- AST traversal helpers ---

TSNode cbm_find_child_by_kind(TSNode parent, const char *kind) {
    uint32_t count = ts_node_child_count(parent);
    for (uint32_t i = 0; i < count; i++) {
        TSNode child = ts_node_child(parent, i);
        if (strcmp(ts_node_type(child), kind) == 0) {
            return child;
        }
    }
    TSNode null_node = {0};
    return null_node;
}

TSNode cbm_elixir_call_args(TSNode node) {
    TSNode args = ts_node_child_by_field_name(node, TS_FIELD("arguments"));
    if (ts_node_is_null(args) && ts_node_child_count(node) > SKIP_ONE) {
        args = ts_node_child(node, SKIP_ONE); /* the second child */
    }
    return args;
}

int cbm_find_children_by_kind(TSNode parent, const char *kind, TSNode *out, int max) {
    if (ts_node_is_null(parent) || max <= 0) {
        return 0;
    }
    int n = 0;
    TSTreeCursor cursor = ts_tree_cursor_new(parent);
    bool more = ts_tree_cursor_goto_first_child(&cursor);
    while (more && n < max) {
        TSNode child = ts_tree_cursor_current_node(&cursor);
        if (strcmp(ts_node_type(child), kind) == 0) {
            if (out) {
                out[n] = child;
            }
            n++;
        }
        more = ts_tree_cursor_goto_next_sibling(&cursor);
    }
    ts_tree_cursor_delete(&cursor);
    return n;
}

/* ── Node-type classification: TSSymbol bitset acceleration ───────────────
 * cbm_kind_in_set is called for nearly every AST node (function/class/call/
 * import/branching sets), so a linear strcmp over the type-name array is a hot
 * path. tree-sitter already assigns each node type a small integer TSSymbol, so
 * we precompute — per (language, type-array) — a bitset of the matching symbol
 * ids and test ts_node_symbol() in O(1) with no string work.
 *
 * The cache is THREAD-LOCAL: extraction workers are independent pthreads, so a
 * per-thread cache needs no locking and is trivially correct. Bitsets are built
 * once per (lang, array) per thread from static spec arrays (bounded, stable).
 * Any type name that fails to resolve to a symbol disables the bitset for that
 * set (exact=false) and we fall back to the exact strcmp behavior — so the
 * result is always identical to the original, only faster. */
static bool kind_in_set_strcmp(TSNode node, const char *const *types) {
    const char *kind = ts_node_type(node);
    for (const char *const *t = types; *t; t++) {
        if (strcmp(kind, *t) == 0) {
            return true;
        }
    }
    return false;
}

typedef struct {
    const TSLanguage *lang;   /* NULL = empty slot */
    const char *const *types; /* identity key (static spec array pointer) */
    uint64_t *bits;           /* symbol bitset; NULL when exact==false */
    uint32_t nsyms;           /* ts_language_symbol_count(lang) */
    bool exact;               /* false → every name resolved; use strcmp fallback */
} ks_slot_t;

enum { KS_SLOTS = 512, KS_SLOT_MASK = 511, KS_PROBE = 8 };
static CBM_TLS ks_slot_t ks_cache[KS_SLOTS];

static ks_slot_t *ks_build(const TSLanguage *lang, const char *const *types, ks_slot_t *s) {
    s->lang = lang;
    s->types = types;
    s->bits = NULL;
    s->nsyms = 0;
    s->exact = false;
    uint32_t nsyms = ts_language_symbol_count(lang);
    if (nsyms == 0) {
        return s; /* fall back to strcmp */
    }
    uint64_t *bits = (uint64_t *)calloc(((size_t)nsyms + 63) / 64, sizeof(uint64_t));
    if (!bits) {
        return s;
    }
    bool all_resolved = true;
    for (const char *const *t = types; *t; t++) {
        uint32_t len = (uint32_t)strlen(*t);
        /* A name may be a named node type or an anonymous token ("for", "&&"):
         * set whichever symbol(s) exist so ts_node_symbol matches either. */
        TSSymbol sn = ts_language_symbol_for_name(lang, *t, len, true);
        TSSymbol sa = ts_language_symbol_for_name(lang, *t, len, false);
        bool any = false;
        if (sn != 0 && sn < nsyms) {
            bits[sn >> 6] |= (uint64_t)1 << (sn & 63);
            any = true;
        }
        if (sa != 0 && sa < nsyms) {
            bits[sa >> 6] |= (uint64_t)1 << (sa & 63);
            any = true;
        }
        if (!any) {
            all_resolved = false; /* unknown name → can't represent exactly */
        }
    }
    if (!all_resolved) {
        free(bits);
        return s; /* exact stays false */
    }
    s->bits = bits;
    s->nsyms = nsyms;
    s->exact = true;
    return s;
}

/* Find or build the cache slot for (lang, types). Returns NULL only if the
 * thread-local table is saturated at this hash (extremely rare → strcmp). */
static ks_slot_t *ks_get(const TSLanguage *lang, const char *const *types) {
    uintptr_t h = ((uintptr_t)types >> 4) ^ ((uintptr_t)lang >> 3) ^ ((uintptr_t)types >> 13);
    for (int probe = 0; probe < KS_PROBE; probe++) {
        ks_slot_t *s = &ks_cache[(size_t)(h + (uintptr_t)probe) & KS_SLOT_MASK];
        if (s->lang == NULL) {
            return ks_build(lang, types, s);
        }
        if (s->lang == lang && s->types == types) {
            return s;
        }
    }
    return NULL;
}

bool cbm_kind_in_set(TSNode node, const char **types) {
    if (!types || !types[0]) {
        return false;
    }
    const TSLanguage *lang = ts_node_language(node);
    if (lang) {
        ks_slot_t *s = ks_get(lang, (const char *const *)types);
        if (s && s->exact && s->bits) {
            TSSymbol sym = ts_node_symbol(node);
            return sym < s->nsyms && (((s->bits[sym >> 6] >> (sym & 63)) & 1U) != 0);
        }
    }
    return kind_in_set_strcmp(node, (const char *const *)types);
}

/* Index just past a preprocessor directive starting at `i` (its continuation
 * lines included), and the lines it spans added to *line. */
static int cbm_skip_directive(const char *src, int len, int i, uint32_t *line) {
    while (i < len) {
        if (src[i] != '\n') {
            i++;
            continue;
        }
        int b = i - 1;
        if (b >= 0 && src[b] == '\r') {
            b--;
        }
        (*line)++;
        i++;
        if (b < 0 || src[b] != '\\') {
            break;
        }
    }
    return i;
}

/* Index just past a comment or a string/character literal starting at `i`
 * (lines it spans added to *line), or `i` when none starts there. */
static int cbm_skip_comment_or_literal(const char *src, int len, int i, uint32_t *line) {
    if (src[i] == '/' && i + 1 < len && src[i + 1] == '/') {
        while (i < len && src[i] != '\n') {
            i++;
        }
        return i;
    }
    if (src[i] == '/' && i + 1 < len && src[i + 1] == '*') {
        for (i += 2; i < len && !(src[i] == '*' && i + 1 < len && src[i + 1] == '/'); i++) {
            *line += src[i] == '\n';
        }
        return i + 2;
    }
    if (src[i] == '"' || src[i] == '\'') {
        char quote = src[i];
        for (i++; i < len && src[i] != quote && src[i] != '\n'; i++) {
            i += src[i] == '\\';
        }
        return i + 1;
    }
    return i;
}

int cbm_closing_brace(const char *src, int len, int i, uint32_t *line, uint32_t end_line) {
    int depth = 0;
    bool line_start = true;
    while (i < len && *line <= end_line) {
        if (line_start) {
            int k = i;
            while (k < len && (src[k] == ' ' || src[k] == '\t')) {
                k++;
            }
            if (k < len && src[k] == '#') {
                i = cbm_skip_directive(src, len, k, line);
                continue;
            }
            line_start = false;
        }
        int next = cbm_skip_comment_or_literal(src, len, i, line);
        if (next != i) {
            i = next;
            continue;
        }
        if (src[i] == '\n') {
            (*line)++;
            line_start = true;
        } else if (src[i] == '{') {
            depth++;
        } else if (src[i] == '}' && --depth <= 0) {
            return depth == 0 ? i : -1;
        }
        i++;
    }
    return -1;
}

/* Byte just past the '}' at which the text closes `body`, or its parsed end. */
static uint32_t class_body_end_scan(TSNode body, const char *source) {
    const uint32_t start = ts_node_start_byte(body);
    const uint32_t end = ts_node_end_byte(body);
    uint32_t line = 0;
    int close = cbm_closing_brace(source, (int)end, (int)start, &line, UINT32_MAX);
    if (close < 0) {
        return end;
    }
    int i = close + 1;
    while (i < (int)end) {
        int next = cbm_skip_comment_or_literal(source, (int)end, i, &line);
        if (next == i && !isspace((unsigned char)source[i])) {
            break;
        }
        i = next == i ? i + 1 : next;
    }
    /* Only `};` ends a class: an #if/#else that closes one block twice makes
     * the count reach zero early, but no semicolon follows it there. */
    return i < (int)end && source[i] == ';' ? (uint32_t)close + 1 : end;
}

uint32_t cbm_class_body_end(CBMExtractCtx *ctx, TSNode body, CBMLanguage lang, const char *source) {
    if (ts_node_is_null(body)) {
        return UINT32_MAX;
    }
    const uint32_t start = ts_node_start_byte(body);
    const uint32_t end = ts_node_end_byte(body);
    if (!source || (lang != CBM_LANG_C && lang != CBM_LANG_CPP && lang != CBM_LANG_CUDA) ||
        !ts_node_has_error(body) || source[start] != '{') {
        return end;
    }
    if (!ctx) {
        return class_body_end_scan(body, source);
    }
    const auto *known =
        std::find_if(std::begin(ctx->class_ends), std::end(ctx->class_ends),
                     [start, end](const auto &e) { return e.end == end && e.start == start; });
    if (known != std::end(ctx->class_ends)) {
        return known->close;
    }
    const uint32_t close = class_body_end_scan(body, source);
    ctx->class_ends[ctx->class_ends_next] = {start, end, close};
    ctx->class_ends_next = (ctx->class_ends_next + 1) % CBM_CLASS_END_MEMO;
    return close;
}

bool cbm_outside_class_text(CBMExtractCtx *ctx, TSNode class_node, TSNode inner, CBMLanguage lang,
                            const char *source) {
    TSNode body = ts_node_child_by_field_name(class_node, TS_FIELD("body"));
    return !ts_node_is_null(body) &&
           ts_node_start_byte(inner) >= cbm_class_body_end(ctx, body, lang, source);
}

void cbm_member_iter_init(CBMMemberIter *it, TSNode body, CBMLanguage lang, bool named) {
    it->cursor = ts_tree_cursor_new(body);
    it->conditional = cbm_conditional_block_types(lang);
    it->depth = 0;
    it->started = false;
    it->named = named;
    it->from = 0;
    it->until = UINT32_MAX;
}

void cbm_member_iter_done(CBMMemberIter *it) {
    ts_tree_cursor_delete(&it->cursor);
}

static bool member_iter_advance(CBMMemberIter *it) {
    if (!it->started) {
        it->started = true;
        return ts_tree_cursor_goto_first_child(&it->cursor);
    }
    while (!ts_tree_cursor_goto_next_sibling(&it->cursor)) {
        if (it->depth == 0) {
            return false;
        }
        ts_tree_cursor_goto_parent(&it->cursor);
        it->depth--;
    }
    return true;
}

bool cbm_member_iter_next(CBMMemberIter *it, TSNode *out) {
    while (member_iter_advance(it)) {
        TSNode node = ts_tree_cursor_current_node(&it->cursor);
        while (cbm_kind_in_set(node, it->conditional) &&
               ts_tree_cursor_goto_first_child(&it->cursor)) {
            it->depth++;
            node = ts_tree_cursor_current_node(&it->cursor);
        }
        if (cbm_kind_in_set(node, it->conditional) || (it->named && !ts_node_is_named(node))) {
            continue; /* an empty conditional block, or a token */
        }
        if (ts_node_start_byte(node) >= it->until) {
            return false;
        }
        if (ts_node_start_byte(node) < it->from) {
            continue;
        }
        *out = node;
        return true;
    }
    return false;
}

/* Free the calling thread's node-type bitset cache (the calloc'd `bits` arrays
 * that cbm_kind_in_set builds lazily). The cache is thread-local, so each worker
 * thread and the main thread must call this at teardown (worker exit / process
 * exit) for LeakSanitizer to report no leak. Safe if no cache was ever built. */
void cbm_kind_in_set_free_cache(void) {
    for (int i = 0; i < KS_SLOTS; i++) {
        free(ks_cache[i].bits);
        ks_cache[i].bits = NULL;
        ks_cache[i].lang = NULL;
        ks_cache[i].types = NULL;
        ks_cache[i].nsyms = 0;
        ks_cache[i].exact = false;
    }
}

bool cbm_has_ancestor_kind(TSNode node, const char *kind, int max_depth) {
    TSNode cur = node;
    for (int i = 0; i < max_depth; i++) {
        TSNode parent = ts_node_parent(cur);
        if (ts_node_is_null(parent)) {
            return false;
        }
        if (strcmp(ts_node_type(parent), kind) == 0) {
            return true;
        }
        cur = parent;
    }
    return false;
}

bool cbm_walk_stack_reserve(void **items, int *cap, int need, size_t elem_size,
                            const void *inline_buf, const char *walker) {
    if (need <= *cap) {
        return true;
    }
    size_t new_cap = (size_t)*cap;
    while (new_cap < (size_t)need) {
        new_cap *= 2;
    }
    void *grown = nullptr;
    if (new_cap <= (size_t)INT_MAX && new_cap <= SIZE_MAX / elem_size) {
        if (*items == inline_buf) {
            grown = malloc(new_cap * elem_size);
            if (grown) {
                memcpy(grown, inline_buf, (size_t)*cap * elem_size);
            }
        } else {
            grown = realloc(*items, new_cap * elem_size);
        }
    }
    if (!grown) {
        char pending[24];
        snprintf(pending, sizeof(pending), "%d", need);
        cbm_log_error("extract.walk_stack_alloc_failed", "walker", walker, "pending", pending);
        return false;
    }
    *items = grown;
    *cap = (int)new_cap;
    return true;
}

void cbm_walk_stack_release(void *items, const void *inline_buf) {
    if (items != inline_buf) {
        free(items);
    }
}

// On-stack first chunk of the walker stacks (replaces a fixed 4096-frame cap
// that silently dropped a wide body's FIRST children). Normal functions never
// leave it; only a pending set this large (a very wide or deep body) spills to
// the heap.
enum { WALK_STACK_INLINE = 512 };

// Iterative branching count (pre-order; no cap on the pending set).
static int count_branching_iter(TSNode root, const char **types) {
    TSNode inline_stack[WALK_STACK_INLINE];
    TSNode *stack = inline_stack;
    int cap = WALK_STACK_INLINE;
    int top = 0;
    int count = 0;
    stack[top++] = root;
    while (top > 0) {
        TSNode node = stack[--top];
        const char *kind = ts_node_type(node);
        for (const char **t = types; *t; t++) {
            if (strcmp(kind, *t) == 0) {
                count++;
                break;
            }
        }
        uint32_t n = ts_node_child_count(node);
        if (top + (int)n > cap &&
            !cbm_walk_stack_reserve((void **)&stack, &cap, top + (int)n, sizeof(TSNode),
                                    inline_stack, "count_branching")) {
            count = CBM_WALK_METRIC_UNAVAILABLE;
            break;
        }
        for (int i = (int)n - SKIP_ONE; i >= 0; i--) {
            stack[top++] = ts_node_child(node, (uint32_t)i);
        }
    }
    cbm_walk_stack_release(stack, inline_stack);
    return count;
}

int cbm_count_branching(TSNode node, const char **branching_types) {
    if (!branching_types) {
        return 0;
    }
    return count_branching_iter(node, branching_types);
}

// Loop node-type names across tree-sitter grammars, for loop-nesting depth.
bool cbm_is_loop_node_type(const char *kind) {
    static const char *const loops[] = {
        "for_statement", "while_statement", "do_statement", "do_while_statement",
        "for_in_statement", "for_of_statement", "for_each_statement", "foreach_statement",
        "enhanced_for_statement", "for_range_loop", "c_style_for_statement", "for_expression",
        "while_expression", "loop_expression", "while_let_expression", "repeat_statement",
        "repeat_while_statement",
        // Pkl: `for (x in xs) { ... }` inside an object body.
        "forGenerator", "until", "while_modifier", "until_modifier", "for", "while", NULL};
    for (const char *const *l = loops; *l; l++) {
        if (strcmp(kind, *l) == 0) {
            return true;
        }
    }
    return false;
}

// Is `kind` a chained member/subscript access node? Language-agnostic generic
// set covering the common grammars; used only for the structural "access depth"
// smell, so unmatched grammars simply report 0 (never wrong, just silent).
static bool is_member_access_node(const char *kind) {
    static const char *const access[] = {"member_expression",
                                         "field_expression",
                                         "selector_expression",
                                         "field_access",
                                         "member_access_expression",
                                         "navigation_expression",
                                         "attribute",
                                         "subscript_expression",
                                         "subscript",
                                         "index_expression",
                                         "element_access_expression",
                                         "scoped_identifier",
                                         NULL};
    for (const char *const *a = access; *a; a++) {
        if (strcmp(kind, *a) == 0) {
            return true;
        }
    }
    return false;
}

// One traversal computing cyclomatic + cognitive + loop-nesting + access-depth
// metrics. Each frame carries its branch-, loop- and access-nesting depth so
// every metric (cognitive Campbell penalty, loop_depth polynomial-degree proxy,
// max chained access depth) is produced in a single walk.
void cbm_compute_complexity(TSNode node, const char **branching_types, cbm_complexity_t *out) {
    out->cyclomatic = 0;
    out->cognitive = 0;
    out->loop_count = 0;
    out->loop_depth = 0;
    out->max_access_depth = 0;
    if (!branching_types) {
        return;
    }
    struct cx_frame {
        TSNode node;
        int bdepth;
        int ldepth;
        int adepth;
    };
    struct cx_frame inline_stack[WALK_STACK_INLINE];
    struct cx_frame *stack = inline_stack;
    int cap = WALK_STACK_INLINE;
    int top = 0;
    stack[top].node = node;
    stack[top].bdepth = 0;
    stack[top].ldepth = 0;
    stack[top].adepth = 0;
    top++;
    while (top > 0) {
        struct cx_frame f = stack[--top];
        const char *kind = ts_node_type(f.node);
        bool is_branch = false;
        for (const char **t = branching_types; *t; t++) {
            if (strcmp(kind, *t) == 0) {
                is_branch = true;
                break;
            }
        }
        int child_b = f.bdepth;
        int child_l = f.ldepth;
        /* Chained member/subscript access: a.b.c.d nests as access(access(access(a))),
         * so each consecutive access node deepens the chain; non-access nodes reset it. */
        int child_a = 0;
        if (ts_node_is_named(f.node) && is_member_access_node(kind)) {
            child_a = f.adepth + 1;
            if (child_a > out->max_access_depth) {
                out->max_access_depth = child_a;
            }
        }
        if (is_branch) {
            out->cyclomatic++;
            out->cognitive += 1 + f.bdepth; /* +1 plus nesting penalty (Campbell) */
            child_b = f.bdepth + 1;
        }
        /* Only *named* nodes count as loops. In many grammars (Go, C, …) the
         * loop's `for`/`while` keyword is an anonymous child token whose node
         * type literally equals "for"/"while"; without this guard each loop is
         * counted twice and nesting depth is inflated by one. Named loop nodes
         * (e.g. Ruby's `while`/`until`/`for`) still match correctly. */
        if (ts_node_is_named(f.node) && cbm_is_loop_node_type(kind)) {
            out->loop_count++;
            int d = f.ldepth + 1;
            if (d > out->loop_depth) {
                out->loop_depth = d;
            }
            child_l = d;
        }
        uint32_t n = ts_node_child_count(f.node);
        if (top + (int)n > cap &&
            !cbm_walk_stack_reserve((void **)&stack, &cap, top + (int)n, sizeof(struct cx_frame),
                                    inline_stack, "compute_complexity")) {
            out->cyclomatic = CBM_WALK_METRIC_UNAVAILABLE;
            out->cognitive = CBM_WALK_METRIC_UNAVAILABLE;
            out->loop_count = CBM_WALK_METRIC_UNAVAILABLE;
            out->loop_depth = CBM_WALK_METRIC_UNAVAILABLE;
            out->max_access_depth = CBM_WALK_METRIC_UNAVAILABLE;
            break;
        }
        for (int i = (int)n - SKIP_ONE; i >= 0; i--) {
            stack[top].node = ts_node_child(f.node, (uint32_t)i);
            stack[top].bdepth = child_b;
            stack[top].ldepth = child_l;
            stack[top].adepth = child_a;
            top++;
        }
    }
    cbm_walk_stack_release(stack, inline_stack);
}

// --- Enclosing function detection ---

// Language-specific function node types for parent-chain walk
static const char *func_kinds_go[] = {"function_declaration", "method_declaration", NULL};
static const char *func_kinds_python[] = {"function_definition", NULL};
static const char *func_kinds_js[] = {"function_declaration", "method_definition", "arrow_function",
                                      "function_expression", NULL};
static const char *func_kinds_rust[] = {"function_item", NULL};
static const char *func_kinds_java[] = {"method_declaration", "constructor_declaration", NULL};
static const char *func_kinds_cpp[] = {"function_definition", NULL};
static const char *func_kinds_ruby[] = {"method", "singleton_method", NULL};
static const char *func_kinds_php[] = {"function_definition", "method_declaration", NULL};
static const char *func_kinds_lua[] = {"function_declaration", "function_definition", NULL};
static const char *func_kinds_scala[] = {"function_definition", NULL};
static const char *func_kinds_kotlin[] = {"function_declaration", NULL};
static const char *func_kinds_elixir[] = {"call", NULL}; // def/defp are call nodes
static const char *func_kinds_haskell[] = {"function", "value_definition", NULL};
static const char *func_kinds_ocaml[] = {"value_definition", "let_binding", NULL};
static const char *func_kinds_zig[] = {"function_declaration", "test_declaration", NULL};
static const char *func_kinds_bash[] = {"function_definition", NULL};
static const char *func_kinds_erlang[] = {"function_clause", NULL};
static const char *func_kinds_csharp[] = {"method_declaration", "constructor_declaration",
                                          "operator_declaration", NULL};
static const char *func_kinds_matlab[] = {"function_definition", NULL};
static const char *func_kinds_lean[] = {"def", "theorem", "instance", "abbrev", NULL};
static const char *func_kinds_form[] = {"procedure_definition", NULL};
static const char *func_kinds_magma[] = {"function_definition", "procedure_definition",
                                         "intrinsic_definition", NULL};
static const char *func_kinds_wolfram[] = {"set_delayed_top", "set_top", "set_delayed", "set",
                                           NULL};
static const char *func_kinds_generic[] = {"function_declaration", "function_definition",
                                           "method_declaration", "method_definition", NULL};

static const char **func_kinds_for_lang(CBMLanguage lang) {
    switch (lang) {
    case CBM_LANG_GO:
        return func_kinds_go;
    case CBM_LANG_PYTHON:
        return func_kinds_python;
    case CBM_LANG_JAVASCRIPT:
    case CBM_LANG_TYPESCRIPT:
    case CBM_LANG_TSX:
        return func_kinds_js;
    case CBM_LANG_RUST:
        return func_kinds_rust;
    case CBM_LANG_JAVA:
        return func_kinds_java;
    case CBM_LANG_CPP:
    case CBM_LANG_C:
        return func_kinds_cpp;
    case CBM_LANG_RUBY:
        return func_kinds_ruby;
    case CBM_LANG_PHP:
        return func_kinds_php;
    case CBM_LANG_LUA:
        return func_kinds_lua;
    case CBM_LANG_SCALA:
        return func_kinds_scala;
    case CBM_LANG_KOTLIN:
        return func_kinds_kotlin;
    case CBM_LANG_ELIXIR:
        return func_kinds_elixir;
    case CBM_LANG_HASKELL:
        return func_kinds_haskell;
    case CBM_LANG_OCAML:
        return func_kinds_ocaml;
    case CBM_LANG_ZIG:
        return func_kinds_zig;
    case CBM_LANG_BASH:
        return func_kinds_bash;
    case CBM_LANG_ERLANG:
        return func_kinds_erlang;
    case CBM_LANG_CSHARP:
        return func_kinds_csharp;
    case CBM_LANG_MATLAB:
        return func_kinds_matlab;
    case CBM_LANG_LEAN:
        return func_kinds_lean;
    case CBM_LANG_FORM:
        return func_kinds_form;
    case CBM_LANG_MAGMA:
        return func_kinds_magma;
    case CBM_LANG_WOLFRAM:
        return func_kinds_wolfram;
    default: {
        /* Enclosing-function drift fix (QUALITY_ANALYSIS gap #3): languages
         * without a curated func_kinds entry previously fell back to
         * func_kinds_generic, which misses their real function node types
         * (e.g. dart function_signature, perl subroutine_declaration_statement,
         * scss mixin_statement, nix function_expression, fortran subroutine,
         * cobol program_definition, verilog/vhdl, ...). The enclosing-function
         * walk then never found the parent function and attributed every
         * in-body call to the Module node. Use the language spec's
         * function_node_types (the single source of truth that extraction
         * already uses) when the curated switch has no entry. Curated languages
         * above are unchanged. */
        const CBMLangSpec *spec = cbm_lang_spec(lang);
        if (spec && spec->function_node_types && spec->function_node_types[0])
            return spec->function_node_types;
        return func_kinds_generic;
    }
    }
}

TSNode cbm_find_enclosing_func(TSNode node, CBMLanguage lang) {
    const char **kinds = func_kinds_for_lang(lang);
    TSNode cur = node;
    for (;;) {
        TSNode parent = ts_node_parent(cur);
        if (ts_node_is_null(parent)) {
            break;
        }
        const char *pk = ts_node_type(parent);
        for (const char **k = kinds; *k; k++) {
            if (strcmp(pk, *k) == 0) {
                return parent;
            }
        }
        cur = parent;
    }
    TSNode null_node = {0};
    return null_node;
}

// Check if a node type is a terminal C declarator name.
static bool is_c_terminal_name(const char *dk) {
    return strcmp(dk, "identifier") == 0 || strcmp(dk, "field_identifier") == 0 ||
           strcmp(dk, "operator_name") == 0 || strcmp(dk, "operator_cast") == 0 ||
           strcmp(dk, "destructor_name") == 0;
}

// Resolve name from a C++ qualified_identifier/scoped_identifier.
static TSNode resolve_qualified_name(TSNode decl) {
    static const char *name_kinds[] = {"operator_name", "operator_cast",    "destructor_name",
                                       "identifier",    "field_identifier", NULL};
    for (const char **k = name_kinds; *k; k++) {
        TSNode found = cbm_find_child_by_kind(decl, *k);
        if (!ts_node_is_null(found)) {
            return found;
        }
    }
    TSNode null_node = {0};
    return null_node;
}

bool cbm_c_qualifier_is_recovered(TSNode qid) {
    if (ts_node_is_null(qid)) {
        return false;
    }
    uint32_t nc = ts_node_child_count(qid);
    for (uint32_t i = 0; i < nc; i++) {
        TSNode c = ts_node_child(qid, i);
        if (!ts_node_is_named(c) && strcmp(ts_node_type(c), "::") == 0) {
            return ts_node_is_missing(c);
        }
    }
    return false;
}

/* A function DEFINITION's parameter list: empty, `(void)`, or every parameter
 * named (variadic `...` allowed). A function-like macro invocation that only
 * looks like a declarator — `TEST_BEGIN(test_name)`, whose one "parameter" is
 * an untyped identifier read as a type — fails this, so its macro name is never
 * mistaken for the defined function's name. */
static bool c_params_name_every_parameter(TSNode params) {
    enum { MAX_PARAMS_CHECKED = 64 }; /* indexed child access: keep it small */
    uint32_t nc = ts_node_named_child_count(params);
    if (nc > MAX_PARAMS_CHECKED) {
        return false;
    }
    for (uint32_t i = 0; i < nc; i++) {
        TSNode p = ts_node_named_child(params, i);
        const char *pk = ts_node_type(p);
        if (strcmp(pk, "comment") == 0 || strcmp(pk, "variadic_parameter") == 0) {
            continue;
        }
        if (!ts_node_is_null(ts_node_child_by_field_name(p, TS_FIELD("declarator")))) {
            continue;
        }
        /* `(void)`: the one parameter is an unnamed primitive type. */
        TSNode type = ts_node_child_by_field_name(p, TS_FIELD("type"));
        if (nc != 1 || ts_node_is_null(type) || strcmp(ts_node_type(type), "primitive_type") != 0) {
            return false;
        }
    }
    return true;
}

TSNode cbm_c_recovered_func_name(TSNode func_declarator) {
    TSNode null_node = {};
    if (ts_node_is_null(func_declarator) ||
        strcmp(ts_node_type(func_declarator), "function_declarator") != 0) {
        return null_node;
    }
    TSNode params = ts_node_child_by_field_name(func_declarator, TS_FIELD("parameters"));
    if (ts_node_is_null(params) || !c_params_name_every_parameter(params)) {
        return null_node;
    }
    TSNode err = ts_node_prev_sibling(params);
    if (ts_node_is_null(err) || strcmp(ts_node_type(err), "ERROR") != 0) {
        return null_node;
    }
    /* Only the macro-prefix shape: the ERROR holds nothing but bare identifiers
     * (the real name, possibly after further attribute macros). Any other token
     * means the region is not a declaration this rule can vouch for. */
    enum { MAX_PREFIX_TOKENS = 4 };
    uint32_t nc = ts_node_child_count(err);
    if (nc == 0 || nc > MAX_PREFIX_TOKENS) {
        return null_node;
    }
    TSNode last = null_node;
    for (uint32_t i = 0; i < nc; i++) {
        TSNode c = ts_node_child(err, i);
        const char *ck = ts_node_type(c);
        if (strcmp(ck, "identifier") != 0 && strcmp(ck, "type_identifier") != 0) {
            return null_node;
        }
        last = c;
    }
    return last;
}

// Macro-wrapped definition name — see the header for the full rationale (#946).
TSNode cbm_c_macro_wrapped_name_node(TSNode decl) {
    TSNode null_node = {0};
    if (ts_node_is_null(decl) || strcmp(ts_node_type(decl), "function_declarator") != 0) {
        return null_node;
    }
    TSNode macro = ts_node_child_by_field_name(decl, TS_FIELD("declarator"));
    if (ts_node_is_null(macro) || strcmp(ts_node_type(macro), "function_declarator") != 0) {
        return null_node;
    }
    // The macro itself is a plain or class-qualified name: FNAME / Cls::__API_HOOK.
    TSNode macro_name = ts_node_child_by_field_name(macro, TS_FIELD("declarator"));
    const char *mk = ts_node_is_null(macro_name) ? "" : ts_node_type(macro_name);
    if (strcmp(mk, "identifier") != 0 && strcmp(mk, "qualified_identifier") != 0) {
        return null_node;
    }
    // Exactly one argument, and that argument is a bare name: the grammar reads
    // it as a parameter whose type is the name, with no declarator or qualifier.
    // A multi-argument wrapper does not say which argument names the function.
    TSNode args = ts_node_child_by_field_name(macro, TS_FIELD("parameters"));
    if (ts_node_is_null(args) || ts_node_named_child_count(args) != SKIP_ONE) {
        return null_node;
    }
    TSNode arg = ts_node_named_child(args, 0);
    if (strcmp(ts_node_type(arg), "parameter_declaration") != 0 ||
        ts_node_named_child_count(arg) != SKIP_ONE) {
        return null_node;
    }
    TSNode name = ts_node_child_by_field_name(arg, TS_FIELD("type"));
    const char *nk = ts_node_is_null(name) ? "" : ts_node_type(name);
    if (strcmp(nk, "type_identifier") != 0 && strcmp(nk, "identifier") != 0) {
        return null_node;
    }
    return name;
}

/* `class MACRO_ Bad : public ns::Base {...}` with a macro the parse does not
 * know reads as a function of type `class MACRO_` whose declarator, without any
 * parameter list, is the base class or the word `final`. Neither names the
 * class, so there is no function to name. (`class MACRO_ Bad {...}` at least
 * gives the class's own name.) */
static bool cbm_c_declarator_misreads_base(TSNode func_node, TSNode decl) {
    TSNode type = ts_node_child_by_field_name(func_node, TS_FIELD("type"));
    const char *tk = ts_node_is_null(type) ? "" : ts_node_type(type);
    if ((strcmp(tk, "class_specifier") != 0 && strcmp(tk, "struct_specifier") != 0) ||
        !ts_node_is_null(ts_node_child_by_field_name(type, TS_FIELD("body")))) {
        return false;
    }
    const char *dk = ts_node_is_null(decl) ? "" : ts_node_type(decl);
    return strcmp(dk, "qualified_identifier") == 0 ||
           ((strcmp(dk, "identifier") == 0 || strcmp(dk, "template_function") == 0) &&
            !ts_node_is_null(cbm_find_child_by_kind(func_node, "ERROR")));
}

bool cbm_c_misread_qualified_head(TSNode func_node, TSNode *qualifier, TSNode *name) {
    TSNode decl = ts_node_child_by_field_name(func_node, TS_FIELD("declarator"));
    const char *dk = ts_node_is_null(decl) ? "" : ts_node_type(decl);
    while (strcmp(dk, "pointer_declarator") == 0 || strcmp(dk, "reference_declarator") == 0) {
        TSNode inner = ts_node_child_by_field_name(decl, TS_FIELD("declarator"));
        if (ts_node_is_null(inner) && ts_node_named_child_count(decl) > 0) {
            inner = ts_node_named_child(decl, ts_node_named_child_count(decl) - 1);
        }
        decl = inner;
        dk = ts_node_is_null(decl) ? "" : ts_node_type(decl);
    }
    if (strcmp(dk, "field_identifier") != 0) {
        return false;
    }
    TSNode error = cbm_find_child_by_kind(func_node, "ERROR");
    TSNode clause =
        ts_node_is_null(error) ? error : cbm_find_child_by_kind(error, "bitfield_clause");
    if (ts_node_is_null(clause)) {
        return false;
    }
    TSNode call = cbm_find_child_by_kind(clause, "call_expression");
    *qualifier = decl;
    *name = ts_node_is_null(call) ? call : ts_node_child_by_field_name(call, TS_FIELD("function"));
    return true;
}

/* `MACRO_A MACRO_B Foo(int x) : x_(x) {` with macros the parse does not know
 * reads as a function named after the first initializer, its real head in an
 * ERROR that ends with the ':' (fmt's fstring): the name in that head. */
static TSNode cbm_c_name_before_initializer(TSNode func_node) {
    TSNode error = cbm_find_child_by_kind(func_node, "ERROR");
    uint32_t count = ts_node_is_null(error) ? 0 : ts_node_child_count(error);
    if (count < 2 || strcmp(ts_node_type(ts_node_child(error, count - 1)), ":") != 0) {
        return TSNode{};
    }
    TSNode head = cbm_find_child_by_kind(error, "function_declarator");
    TSNode name =
        ts_node_is_null(head) ? head : ts_node_child_by_field_name(head, TS_FIELD("declarator"));
    return !ts_node_is_null(name) && is_c_terminal_name(ts_node_type(name)) ? name : TSNode{};
}

// Resolve function name from C/C++/CUDA/GLSL declarator chain. Shared canonical
// implementation — see the header for the full rationale (#438).
TSNode cbm_resolve_c_declarator_name_node(TSNode func_node) {
    TSNode decl = ts_node_child_by_field_name(func_node, TS_FIELD("declarator"));
    TSNode qualifier = {};
    TSNode member = {};
    if (cbm_c_declarator_misreads_base(func_node, decl) ||
        cbm_c_misread_qualified_head(func_node, &qualifier, &member)) {
        return TSNode{};
    }
    TSNode before_initializer = cbm_c_name_before_initializer(func_node);
    if (!ts_node_is_null(before_initializer)) {
        return before_initializer;
    }
    /* Set once a recovered `RetT::name` qualifier was stepped through: on that
     * path the C++ grammar names the function with a type_identifier. */
    bool recovered = false;
    for (int depth = 0; depth < CBM_DECLARATOR_DEPTH_LIMIT && !ts_node_is_null(decl); depth++) {
        const char *dk = ts_node_type(decl);
        if (is_c_terminal_name(dk) || (recovered && strcmp(dk, "type_identifier") == 0)) {
            return decl;
        }
        if (strcmp(dk, "function_declarator") == 0) {
            TSNode real = cbm_c_recovered_func_name(decl);
            if (!ts_node_is_null(real)) {
                return real;
            }
        }
        if (strcmp(dk, "qualified_identifier") == 0 || strcmp(dk, "scoped_identifier") == 0) {
            if (cbm_c_qualifier_is_recovered(decl)) {
                /* `API RetT name(...)`: the "scope" is the return type, the name
                 * side carries the real declarator chain. */
                decl = ts_node_child_by_field_name(decl, TS_FIELD("name"));
                recovered = true;
                continue;
            }
            /* `ns::Foo::bar`, `API std::string name`: the name is at the end of
             * the qualifier chain (upstream 3444fca2). */
            TSNode name = ts_node_child_by_field_name(decl, TS_FIELD("name"));
            const char *nk = ts_node_is_null(name) ? "" : ts_node_type(name);
            if (strcmp(nk, "qualified_identifier") == 0 || strcmp(nk, "scoped_identifier") == 0) {
                decl = name;
                depth--; /* bounded by the tree, not by the declarator depth */
                continue;
            }
            /* `template <> void Foo::bar<int>(int) {...}` */
            if (strcmp(nk, "template_function") == 0 || strcmp(nk, "template_method") == 0) {
                return ts_node_child_by_field_name(name, TS_FIELD("name"));
            }
            return resolve_qualified_name(decl);
        }
        /* #946: `FNAME(first)(void)` names the def `first`, not `FNAME` — every
         * definition wrapped by the same macro otherwise shares one QN. */
        TSNode wrapped = cbm_c_macro_wrapped_name_node(decl);
        if (!ts_node_is_null(wrapped)) {
            return wrapped;
        }
        TSNode inner = ts_node_child_by_field_name(decl, TS_FIELD("declarator"));
        if (ts_node_is_null(inner) && ts_node_named_child_count(decl) > 0) {
            inner = ts_node_named_child(decl, 0);
        }
        if (ts_node_is_null(inner)) {
            break;
        }
        decl = inner;
    }
    TSNode null_node = {0};
    return null_node;
}

/* The C-declarator grammars: same set resolve_func_name_c_family routes through
 * cbm_resolve_c_declarator_name_node. */
static bool c_declarator_lang(CBMLanguage lang) {
    return lang == CBM_LANG_C || lang == CBM_LANG_CPP || lang == CBM_LANG_CUDA ||
           lang == CBM_LANG_GLSL || lang == CBM_LANG_HLSL || lang == CBM_LANG_ISPC ||
           lang == CBM_LANG_SLANG || lang == CBM_LANG_OBJC;
}

bool cbm_c_reserved_func_name(const char *name) {
    /* Statement/operator keywords: error recovery over preprocessor-split code
     * reads `else if (a) (b) {` as a definition `else if(...) {...}`. */
    static const char *const kw[] = {"if",       "else", "for",     "while",   "do",
                                     "switch",   "case", "default", "return",  "break",
                                     "continue", "goto", "sizeof",  "typedef", NULL};
    if (!name) {
        return false;
    }
    for (const char *const *k = kw; *k; k++) {
        if (strcmp(name, *k) == 0) {
            return true;
        }
    }
    return false;
}

bool cbm_is_c_preprocessor_lang(CBMLanguage lang) {
    return lang == CBM_LANG_C || lang == CBM_LANG_CPP || lang == CBM_LANG_CUDA ||
           lang == CBM_LANG_GLSL || lang == CBM_LANG_OBJC || lang == CBM_LANG_ISPC;
}

// Convert a resolved function/method name node to its name string. Most nodes
// map directly to their text, but a C++ conversion-operator's `operator_cast`
// node spans the full "operator bool() const" — this grammar folds the parameter
// list and cv-qualifiers into the node. The method's name is only the
// "operator <type>" prefix, so truncate at the first '(' and trim trailing
// space. Without this the conversion operator is indexed as "operator bool()
// const", and a member lookup for "operator bool" (the implicit call in
// `if (obj)`) misses.
char *cbm_func_name_node_text(CBMArena *a, TSNode name_node, const char *source, CBMLanguage lang) {
    char *text = cbm_node_text(a, name_node, source);
    /* A C keyword is never a function name: the definition is an error-recovery
     * artifact. No name means no def and no call scope (calls inside fall back
     * to the enclosing scope), the same as any unnamed definition. */
    if (text && c_declarator_lang(lang) && cbm_c_reserved_func_name(text)) {
        return NULL;
    }
    if (text && strcmp(ts_node_type(name_node), "operator_cast") == 0) {
        char *paren = strchr(text, '(');
        if (paren) {
            while (paren > text && (paren[-1] == ' ' || paren[-1] == '\t')) {
                paren--;
            }
            *paren = '\0';
        }
    }
    /* C# `operator +` is named by its token alone, an anonymous node; any other C# name
     * is a named node. Spelled like C++'s `operator+` and `operator bool`, here so the
     * def name and the call-scope QN cannot disagree. */
    if (text && lang == CBM_LANG_CSHARP && !ts_node_is_named(name_node)) {
        bool word = text[0] >= 'a' && text[0] <= 'z'; /* operator true, operator false */
        return cbm_arena_sprintf(a, "operator%s%s", word ? " " : "", text);
    }
    /* Nix quoted attrpath segment: `"kebab-case" = a: a;` and `services."my.svc" = …`
     * are ordinary names that merely need quoting in source. The node text carries
     * the delimiters, so without this the def is named `"kebab-case"` — quotes and
     * all — and every consumer keying on the name (search, CALLS resolution, the
     * LSP join) would have to know to re-quote. This is the call-scope side; the
     * def side (extract_defs.cpp, which reads the name node directly) applies the
     * same shared helper, so the two spellings cannot disagree. */
    if (text && lang == CBM_LANG_NIX) {
        cbm_nix_strip_attr_quotes(text);
    }
    if (text && lang == CBM_LANG_HASKELL) {
        return cbm_haskell_operator_def_name(a, name_node, text);
    }
    return text;
}

/* Haskell infix-form operator definition: `a <+> b = …` resolves to the bare
 * `operator` node `<+>`, while the prefix form `(<+>) a b = …` is named by its
 * `prefix_id` text `(<+>)`. Parenthesise here, not in the resolver, so both
 * forms mint the same name; the def side (extract_defs.cpp extract_func_def)
 * and the call-scope side (cbm_func_name_node_text) both route through this
 * helper, so the def name and the call-scope QN cannot disagree (#2440,
 * upstream 72dc59fe). */
char *cbm_haskell_operator_def_name(CBMArena *a, TSNode name_node, char *text) {
    if (!text || strcmp(ts_node_type(name_node), "operator") != 0) {
        return text;
    }
    return cbm_arena_sprintf(a, "(%s)", text);
}

/* ── Nix attrpath helpers ───────────────────────────────────
 * A Nix binding's name is a PATH (`a.b.c = …`), whose segments may be quoted or
 * interpolated. These render it the way the rest of the extractor expects: leaf
 * segment as the name, leading segments as scope. Shared by the defs and unified
 * (call-scope) extractors so both compute the same QN — if they disagree, a CALLS
 * edge names a source node that does not exist and is dropped at write, which is
 * precisely how the function-header bug manifested. */

/* Bound on the interpolation scan below. An attrpath segment is an identifier or a
 * string, so its subtree is shallow; this only has to stop a pathological input. */
enum { NIX_ATTR_SCAN_MAX = 32 };

/* Strip one matching pair of surrounding double quotes, in place. */
void cbm_nix_strip_attr_quotes(char *text) {
    if (!text) {
        return;
    }
    size_t len = strlen(text);
    if (len >= CBM_QUOTE_PAIR && text[0] == '"' && text[len - SKIP_ONE] == '"') {
        memmove(text, text + SKIP_ONE, len - PAIR_LEN);
        text[len - PAIR_LEN] = '\0';
    }
}

/* True when a segment contains a `${...}` interpolation, and therefore has no
 * statically knowable name. Iterative and bounded — the lint forbids unlisted
 * recursion, and an attrpath segment is shallow by construction. */
bool cbm_nix_attr_is_interpolated(TSNode attr) {
    if (ts_node_is_null(attr)) {
        return false;
    }
    TSNode stack[NIX_ATTR_SCAN_MAX];
    int top = 0;
    stack[top++] = attr;
    while (top > 0) {
        TSNode cur = stack[--top];
        if (strcmp(ts_node_type(cur), "interpolation") == 0) {
            return true;
        }
        uint32_t n = ts_node_named_child_count(cur);
        for (uint32_t i = 0; i < n && top < NIX_ATTR_SCAN_MAX; i++) {
            stack[top++] = ts_node_named_child(cur, i);
        }
    }
    return false;
}

/* The leaf segment of an attrpath — the name. `attr` is a FIELD in this grammar,
 * not a node type (segments are identifier / string_expression / interpolation),
 * so iterate named children rather than matching on a type string. */
TSNode cbm_nix_attrpath_last_attr(TSNode attrpath) {
    TSNode last = {0};
    if (ts_node_is_null(attrpath)) {
        return last;
    }
    uint32_t n = ts_node_named_child_count(attrpath);
    if (n == 0) {
        return last;
    }
    return ts_node_named_child(attrpath, n - SKIP_ONE);
}

/* The scope prefix of an attrpath: every segment except the leaf, quote-stripped
 * and dot-joined. `a.b.fn = …` yields "a.b" so it qualifies identically to the
 * nested spelling `a = { b = { fn = …; }; }`. Returns NULL for a single-segment
 * path (no scope) or when a leading segment is interpolated (not nameable). */
const char *cbm_nix_attrpath_scope(CBMArena *a, TSNode attrpath, const char *source) {
    if (ts_node_is_null(attrpath)) {
        return NULL;
    }
    uint32_t n = ts_node_named_child_count(attrpath);
    if (n <= SKIP_ONE) {
        return NULL;
    }
    const char *scope = NULL;
    for (uint32_t i = 0; i + SKIP_ONE < n; i++) {
        TSNode seg = ts_node_named_child(attrpath, i);
        if (cbm_nix_attr_is_interpolated(seg)) {
            return NULL;
        }
        char *seg_text = cbm_node_text(a, seg, source);
        if (!seg_text || !seg_text[0]) {
            return NULL;
        }
        cbm_nix_strip_attr_quotes(seg_text);
        scope = scope ? cbm_arena_sprintf(a, "%s.%s", scope, seg_text) : seg_text;
    }
    return scope;
}

/* True when a Nix `binding`'s value is an attribute set, i.e. the binding names a
 * scope rather than defining a value. Deliberately excludes `let` bindings and
 * lambda-valued bindings: the former are lexical (C++ does not qualify by block
 * scope either), the latter are definitions in their own right. */
bool cbm_nix_binding_is_attrset_scope(TSNode node) {
    if (ts_node_is_null(node) || strcmp(ts_node_type(node), "binding") != 0) {
        return false;
    }
    TSNode value = ts_node_child_by_field_name(node, TS_FIELD("expression"));
    if (ts_node_is_null(value)) {
        return false;
    }
    const char *vk = ts_node_type(value);
    return strcmp(vk, "attrset_expression") == 0 || strcmp(vk, "rec_attrset_expression") == 0;
}

/* The scope QN contributed by a Nix `binding` whose value is an attribute set —
 * `setA = { … }` contributes "…file.setA", and a dotted `a.b = { … }` contributes
 * "…file.a.b". Returns saved_enclosing unchanged when the binding cannot name a
 * scope (empty or interpolated attrpath).
 *
 * Lives here, called by BOTH extract_defs.cpp and extract_unified.cpp, because
 * those two files carry separate compute_class_qn implementations. A def QN and a
 * call-scope QN that disagree by even one segment make the CALLS edge name a
 * source node that was never minted, and it is silently dropped at write. Sharing
 * the computation makes that class of drift impossible rather than merely
 * unlikely. */
const char *cbm_nix_binding_scope_qn(CBMExtractCtx *ctx, TSNode node, const char *saved_enclosing) {
    if (!ctx || ts_node_is_null(node) || strcmp(ts_node_type(node), "binding") != 0) {
        return saved_enclosing;
    }
    TSNode attrpath = ts_node_child_by_field_name(node, TS_FIELD("attrpath"));
    TSNode leaf = cbm_nix_attrpath_last_attr(attrpath);
    if (ts_node_is_null(leaf) || cbm_nix_attr_is_interpolated(leaf)) {
        return saved_enclosing;
    }
    char *leaf_text = cbm_node_text(ctx->arena, leaf, ctx->source);
    if (!leaf_text || !leaf_text[0]) {
        return saved_enclosing;
    }
    cbm_nix_strip_attr_quotes(leaf_text);
    const char *scope = cbm_nix_attrpath_scope(ctx->arena, attrpath, ctx->source);
    const char *rel = scope ? cbm_arena_sprintf(ctx->arena, "%s.%s", scope, leaf_text) : leaf_text;
    if (saved_enclosing) {
        return cbm_arena_sprintf(ctx->arena, "%s.%s", saved_enclosing, rel);
    }
    return cbm_fqn_compute_source_lang(ctx->arena, ctx->project, ctx->rel_path, rel, ctx->language);
}

/* The QN-relative name of a Nix binding: its attrpath scope joined to its leaf
 * name. `a.b.fn = …` yields "a.b.fn"; a bare `fn = …` yields "fn". Callers prepend
 * either the enclosing attrset scope or the module QN, so the two scope sources —
 * a dotted attrpath and an enclosing attrset — compose. Takes the already-resolved
 * leaf name rather than re-deriving it, so it cannot disagree with the name the
 * def was minted under. */
const char *cbm_nix_qn_name(CBMArena *a, TSNode func_node, const char *source, const char *name) {
    if (!name) {
        return NULL;
    }
    TSNode parent = ts_node_parent(func_node);
    if (ts_node_is_null(parent) || strcmp(ts_node_type(parent), "binding") != 0) {
        return name;
    }
    TSNode attrpath = ts_node_child_by_field_name(parent, TS_FIELD("attrpath"));
    const char *scope = cbm_nix_attrpath_scope(a, attrpath, source);
    return scope ? cbm_arena_sprintf(a, "%s.%s", scope, name) : name;
}

/* ── Elixir def-head guards (upstream a5a836cf) ─────────────── */

/* The guard sits on the head, not beside it: `def name(args) when guard` parses
 * as a single `when` binary_operator whose left operand is `name(args)`. The
 * operator field is an exact anonymous token, so the check is the token type
 * rather than the node kind — `def a + b` is a binary_operator head too, and
 * unwrapping it would name the function after its left parameter. */
bool cbm_elixir_is_when_guard(TSNode node) {
    if (ts_node_is_null(node) || strcmp(ts_node_type(node), "binary_operator") != 0) {
        return false;
    }
    TSNode op = ts_node_child_by_field_name(node, TS_FIELD("operator"));
    return !ts_node_is_null(op) && strcmp(ts_node_type(op), "when") == 0;
}

/* One `when` level off a def's first argument, or the node unchanged. There is
 * deliberately no named-child fallback for a missing `left`: tree-sitter-elixir
 * never builds a `when` operator without one (upstream measured 66 unwraps,
 * error-recovered parses included), and a fallback could hand back the guard
 * expression and name the function after it. Returning the node unchanged
 * degrades to the pre-guard behaviour, the safe direction. */
static TSNode elixir_unwrap_one_guard(TSNode first_arg) {
    if (!cbm_elixir_is_when_guard(first_arg)) {
        return first_arg;
    }
    TSNode lhs = ts_node_child_by_field_name(first_arg, TS_FIELD("left"));
    return ts_node_is_null(lhs) ? first_arg : lhs;
}

/* The head under every guard a def's first argument carries, or first_arg
 * unchanged when it carries none. tree-sitter-elixir nests multiple guards
 * right-associatively (`when(f(x), when(is_atom(x), is_binary(x)))`), so one
 * peel reaches the head; the loop runs to a fixed point so the contract is
 * "the head under EVERY guard". */
TSNode cbm_elixir_def_head_unwrap_guard(TSNode first_arg) {
    for (;;) {
        TSNode next = elixir_unwrap_one_guard(first_arg);
        if (ts_node_eq(next, first_arg)) {
            return first_arg;
        }
        first_arg = next;
    }
}

/* True when `node` is the head a def declares, or any of the `when` guard
 * operators wrapping it. A calls walk sees one node per visit: `def f(x) when g`
 * arrives as the inner `f(x)` call, `def f when g` only as the operator. */
bool cbm_elixir_def_head_is(TSNode signature, TSNode node) {
    for (;;) {
        if (ts_node_eq(signature, node)) {
            return true;
        }
        TSNode next = elixir_unwrap_one_guard(signature);
        if (ts_node_eq(next, signature)) {
            return false;
        }
        signature = next;
    }
}

static const char *func_node_name(CBMArena *a, TSNode func_node, const char *source,
                                  CBMLanguage lang) {
    // Wolfram: set_delayed_top/set_top/set_delayed/set — LHS is apply(user_symbol("f"), ...)
    if (lang == CBM_LANG_WOLFRAM) {
        const char *nk = ts_node_type(func_node);
        if (strcmp(nk, "set_delayed_top") == 0 || strcmp(nk, "set_top") == 0 ||
            strcmp(nk, "set_delayed") == 0 || strcmp(nk, "set") == 0) {
            if (ts_node_named_child_count(func_node) > 0) {
                TSNode lhs = ts_node_named_child(func_node, 0);
                if (strcmp(ts_node_type(lhs), "apply") == 0 && ts_node_named_child_count(lhs) > 0) {
                    TSNode head = ts_node_named_child(lhs, 0);
                    if (strcmp(ts_node_type(head), "user_symbol") == 0) {
                        return cbm_node_text(a, head, source);
                    }
                }
            }
            return NULL;
        }
    }

    TSNode name_node = ts_node_child_by_field_name(func_node, TS_FIELD("name"));
    if (!ts_node_is_null(name_node)) {
        return cbm_node_text(a, name_node, source);
    }
    // C#: an overloaded operator has no name field, its token names it.
    if (lang == CBM_LANG_CSHARP && strcmp(ts_node_type(func_node), "operator_declaration") == 0) {
        TSNode op = ts_node_child_by_field_name(func_node, TS_FIELD("operator"));
        return ts_node_is_null(op) ? NULL : cbm_func_name_node_text(a, op, source, lang);
    }
    // Arrow functions: check parent variable_declarator
    if (strcmp(ts_node_type(func_node), "arrow_function") == 0) {
        TSNode parent = ts_node_parent(func_node);
        if (!ts_node_is_null(parent) && strcmp(ts_node_type(parent), "variable_declarator") == 0) {
            TSNode vname = ts_node_child_by_field_name(parent, TS_FIELD("name"));
            if (!ts_node_is_null(vname)) {
                return cbm_node_text(a, vname, source);
            }
        }
    }
    // C/C++/CUDA/GLSL: function_definition carries its name in the declarator chain.
    if (strcmp(ts_node_type(func_node), "function_definition") == 0) {
        TSNode dn = cbm_resolve_c_declarator_name_node(func_node);
        if (!ts_node_is_null(dn)) {
            return cbm_func_name_node_text(a, dn, source, lang);
        }
    }
    return NULL;
}

const char *cbm_enclosing_func_qn(CBMArena *a, TSNode node, CBMLanguage lang, const char *source,
                                  const char *project, const char *rel_path, const char *module_qn,
                                  const CBMTestSpanMap *pp_test_spans, CBMExtractCtx *ctx) {
    TSNode func_node = cbm_find_enclosing_func(node, lang);
    if (ts_node_is_null(func_node)) {
        return module_qn;
    }
    /* The preprocessed view: a raw GoogleTest definition's body is that test. */
    if (pp_test_spans && strcmp(ts_node_type(func_node), "function_definition") == 0) {
        if (const char *raw_test = cbm_test_span_owner_qn(pp_test_spans, func_node)) {
            return raw_test;
        }
    }
    const char *name = func_node_name(a, func_node, source, lang);
    if (!name || !name[0]) {
        return module_qn;
    }
    /* GoogleTest TEST(Suite, Case): the def walk's TEST_Suite_Case (#1266). */
    if (const char *test_name = cbm_cpp_test_macro_name(a, cbm_cpp_test_macro_names_on(lang), name,
                                                        func_node, source)) {
        name = test_name;
    }

    // Check if the function is inside a class — compute classQN.funcName.
    // For nested classes the class QN must carry the FULL nesting chain
    // (Outer.Inner, not just Inner) so it matches the class/method node QN the
    // def walk produces via compute_class_qn (extract_defs.c). Qualifying with
    // only the innermost class under-qualified the enclosing QN, so a call
    // inside a nested-class method sourced to the file node instead of its
    // method node and failed to join the LSP-resolved call by caller QN.
    const CBMLangSpec *spec = cbm_lang_spec(lang);
    if (spec && spec->class_node_types) {
        // Build the dotted class chain from the outermost enclosing class down
        // to the innermost. Walk parents collecting class names innermost-first,
        // then prepend each as we ascend so the result reads Outer.Inner.
        const char *class_chain = NULL;
        for (TSNode cur = ts_node_parent(func_node); !ts_node_is_null(cur);
             cur = ts_node_parent(cur)) {
            if (!cbm_kind_in_set(cur, spec->class_node_types) ||
                cbm_outside_class_text(ctx, cur, func_node, lang, source)) {
                continue;
            }
            TSNode class_name = ts_node_child_by_field_name(cur, TS_FIELD("name"));
            if (ts_node_is_null(class_name)) {
                continue;
            }
            char *cname = cbm_node_text(a, class_name, source);
            if (!cname || !cname[0]) {
                continue;
            }
            class_chain = class_chain ? cbm_arena_sprintf(a, "%s.%s", cname, class_chain) : cname;
        }
        const char *space = ctx ? cbm_cpp_namespace_qn(ctx, func_node) : NULL;
        if (space) {
            return class_chain ? cbm_arena_sprintf(a, "%s.%s.%s", space, class_chain, name)
                               : cbm_arena_sprintf(a, "%s.%s", space, name);
        }
        if (class_chain) {
            const char *class_qn = cbm_fqn_compute(a, project, rel_path, class_chain);
            return cbm_arena_sprintf(a, "%s.%s", class_qn, name);
        }
    }

    return cbm_fqn_compute(a, project, rel_path, name);
}

// --- Cached enclosing function QN ---

const char *cbm_enclosing_func_qn_cached(CBMExtractCtx *ctx, TSNode node) {
    uint32_t pos = ts_node_start_byte(node);

    // Check cache: find a function range that contains this position.
    // Linear scan is fine for EFC_SIZE=CBM_SZ_64 (all entries fit in ~1 cache line).
    for (int i = 0; i < ctx->ef_cache.count; i++) {
        EFCEntry *e = &ctx->ef_cache.entries[i];
        if (pos >= e->start_byte && pos < e->end_byte) {
            return e->qn;
        }
    }

    // Cache miss: compute via parent walk
    const char *qn =
        cbm_enclosing_func_qn(ctx->arena, node, ctx->language, ctx->source, ctx->project,
                              ctx->rel_path, ctx->module_qn, ctx->pp_test_spans, ctx);

    // Cache the result: find the enclosing function's byte range
    TSNode func_node = cbm_find_enclosing_func(node, ctx->language);
    if (!ts_node_is_null(func_node) && ctx->ef_cache.count < EFC_SIZE) {
        EFCEntry *e = &ctx->ef_cache.entries[ctx->ef_cache.count++];
        e->start_byte = ts_node_start_byte(func_node);
        e->end_byte = ts_node_end_byte(func_node);
        e->qn = qn;
    }

    return qn;
}

// --- Module-level detection ---

// Module-level parent kind tables
static const char *module_parents_go[] = {"source_file", NULL};
static const char *module_parents_rust[] = {"source_file", "mod_item", NULL};
static const char *module_parents_java[] = {"program", "class_body", NULL};
static const char *module_parents_kotlin[] = {"source_file", "class_body", NULL};
static const char *module_parents_scala[] = {"compilation_unit", "template_body", NULL};
static const char *module_parents_csharp[] = {"compilation_unit", "class_declaration",
                                              "namespace_declaration", NULL};
static const char *module_parents_php[] = {"program", NULL};
static const char *module_parents_ruby[] = {"program", "class", "module", NULL};
static const char *module_parents_c[] = {"translation_unit", NULL};
static const char *module_parents_zig[] = {"source_file", NULL};
static const char *module_parents_bash[] = {"program", NULL};
static const char *module_parents_erlang[] = {"source", "source_file", NULL};
static const char *module_parents_haskell[] = {"declarations", NULL};
static const char *module_parents_ocaml[] = {"compilation_unit", NULL};
static const char *module_parents_elixir[] = {"source", NULL};
static const char *module_parents_html[] = {"document", NULL};
static const char *module_parents_css[] = {"stylesheet", NULL};
static const char *module_parents_sql[] = {"source_file", "program", "statement", NULL};
static const char *module_parents_toml[] = {"document", "table", "table_array_element", NULL};
static const char *module_parents_config[] = {
    "document", "table", "table_array_element", "section", "object", "element", "array", NULL};
static const char *module_parents_hcl[] = {"config_file", NULL};
static const char *module_parents_makefile[] = {"makefile", NULL};
static const char *module_parents_commonlisp[] = {"source", NULL};
static const char *module_parents_matlab[] = {"source_file", NULL};
static const char *module_parents_form[] = {"source_file", NULL};
static const char *module_parents_magma[] = {"source_file", NULL};
/* tree-sitter-properties roots at `file`. */
static const char *module_parents_properties[] = {"file", "source_file", NULL};

// Check if parent node kind matches direct-or-grandparent for scripting languages.
// Returns true if pk matches root_kind, or pk matches wrapper_kind and grandparent is root_kind.
static bool check_script_module_level(TSNode parent, const char *pk, const char *root_kind,
                                      const char *wrapper_kind) {
    if (strcmp(pk, root_kind) == 0) {
        return true;
    }
    if (wrapper_kind && strcmp(pk, wrapper_kind) == 0) {
        TSNode gp = ts_node_parent(parent);
        return !ts_node_is_null(gp) && strcmp(ts_node_type(gp), root_kind) == 0;
    }
    return false;
}

// Get the module-level parent type list for table-driven languages.
static const char **get_module_parents(CBMLanguage lang) {
    switch (lang) {
    case CBM_LANG_GO:
        return module_parents_go;
    case CBM_LANG_RUST:
        return module_parents_rust;
    case CBM_LANG_JAVA:
        return module_parents_java;
    case CBM_LANG_KOTLIN:
        return module_parents_kotlin;
    case CBM_LANG_SCALA:
        return module_parents_scala;
    case CBM_LANG_CSHARP:
        return module_parents_csharp;
    case CBM_LANG_PHP:
        return module_parents_php;
    case CBM_LANG_RUBY:
        return module_parents_ruby;
    case CBM_LANG_C:
    case CBM_LANG_CPP:
    case CBM_LANG_OBJC:
        return module_parents_c;
    case CBM_LANG_ZIG:
        return module_parents_zig;
    case CBM_LANG_BASH:
        return module_parents_bash;
    case CBM_LANG_ERLANG:
        return module_parents_erlang;
    case CBM_LANG_HASKELL:
        return module_parents_haskell;
    case CBM_LANG_OCAML:
        return module_parents_ocaml;
    case CBM_LANG_ELIXIR:
        return module_parents_elixir;
    case CBM_LANG_HTML:
        return module_parents_html;
    case CBM_LANG_CSS:
    case CBM_LANG_SCSS:
        return module_parents_css;
    case CBM_LANG_SQL:
        return module_parents_sql;
    case CBM_LANG_TOML:
        return module_parents_toml;
    case CBM_LANG_HCL:
        return module_parents_hcl;
    case CBM_LANG_JSON:
    case CBM_LANG_INI:
    case CBM_LANG_XML:
    case CBM_LANG_MARKDOWN:
        return module_parents_config;
    case CBM_LANG_SWIFT:
        return module_parents_zig;
    case CBM_LANG_DART:
        return module_parents_php;
    case CBM_LANG_PERL:
    case CBM_LANG_GROOVY:
    case CBM_LANG_DOCKERFILE: // top-level instructions are children of source_file
        return module_parents_zig;
    case CBM_LANG_R:
        return module_parents_php;
    case CBM_LANG_MAKEFILE:
        return module_parents_makefile;
    case CBM_LANG_COMMONLISP:
        return module_parents_commonlisp;
    case CBM_LANG_MATLAB:
        return module_parents_matlab;
    case CBM_LANG_LEAN:
        return module_parents_zig;
    case CBM_LANG_FORM:
        return module_parents_form;
    case CBM_LANG_MAGMA:
        return module_parents_magma;
    case CBM_LANG_PROPERTIES:
        return module_parents_properties;
    case CBM_LANG_GOMOD: // require_directive lives at source_file top level
        return module_parents_zig;
    default:
        return NULL;
    }
}

/* Variant that takes the node's parent DIRECTLY. The callers in
 * extract_defs.c iterate a known parent's children, so they already
 * have the parent — passing it here avoids ts_node_parent(node), which
 * is O(n) per call (tree-sitter nodes carry no parent pointer; the
 * parent is found by rescanning from the root). On a pathologically
 * large file (e.g. a 583k-line generated/fixture file with tens of
 * thousands of top-level statements) the old per-child ts_node_parent
 * made extraction O(n²) and effectively hung. */
bool cbm_is_module_level_p(TSNode parent, CBMLanguage lang) {
    if (ts_node_is_null(parent)) {
        return false;
    }
    const char *pk = ts_node_type(parent);

    // Languages with wrapper-pattern (expression_statement/export_statement/assignment_statement)
    if (lang == CBM_LANG_PYTHON) {
        return check_script_module_level(parent, pk, "module", "expression_statement");
    }
    if (lang == CBM_LANG_JAVASCRIPT || lang == CBM_LANG_TYPESCRIPT || lang == CBM_LANG_TSX) {
        return check_script_module_level(parent, pk, "program", "export_statement");
    }
    if (lang == CBM_LANG_LUA) {
        return check_script_module_level(parent, pk, "chunk", "assignment_statement");
    }
    if (lang == CBM_LANG_YAML) {
        return strcmp(pk, "document") == 0 || strcmp(pk, "stream") == 0 ||
               strcmp(pk, "block_mapping") == 0;
    }

    // Table lookup for the rest
    const char **parents = get_module_parents(lang);
    if (parents) {
        for (const char **p = parents; *p; p++) {
            if (strcmp(pk, *p) == 0) {
                return true;
            }
        }
    }
    return false;
}

/* Back-compat wrapper: computes the parent via ts_node_parent (O(n)).
 * Prefer cbm_is_module_level_p at call sites that already know the
 * parent (the common case — iterating a parent's children). */
bool cbm_is_module_level(TSNode node, CBMLanguage lang) {
    return cbm_is_module_level_p(ts_node_parent(node), lang);
}

// --- FQN computation ---
// Mirrors Go's fqn.Compute(): project + path_parts_dotted + name

// Internal helper: find extension start in basename (returns length without ext)
static size_t strip_ext_len(const char *s, size_t len) {
    for (size_t i = len; i > 0; i--) {
        if (s[i - SKIP_ONE] == '.') {
            /* A dot at the very start of a filename segment (index 0, or right
             * after a '/') is a DOTFILE marker (".env", ".gitignore"), NOT an
             * extension separator. Stripping there leaves an empty stem whose
             * module QN collides with the parent directory/project root. Keep
             * the whole name as the stem; the leading dot is dropped later in
             * append_path_segments. */
            if (i - SKIP_ONE == 0 || s[i - SKIP_ONE - SKIP_ONE] == '/') {
                return len;
            }
            return i - SKIP_ONE;
        }
        if (s[i - SKIP_ONE] == '/') {
            break;
        }
    }
    return len;
}

// Check if a path part should be skipped (Python __init__, JS/TS index).
static bool should_skip_fqn_part(const char *part, size_t part_len, bool is_last, bool has_name) {
    if (!is_last || !has_name) {
        return false;
    }
    if (part_len == INIT_FILE_LEN && memcmp(part, "__init__", INIT_FILE_LEN) == 0) {
        return true;
    }
    if (part_len == INDEX_FILE_LEN && memcmp(part, "index", INDEX_FILE_LEN) == 0) {
        return true;
    }
    return false;
}

// Append dotted path segments from rel_path (extension-stripped) to output buffer.
static char *append_path_segments(char *out, const char *rel_path, size_t plen, bool has_name) {
    const char *start = rel_path;
    const char *end_ptr = rel_path + plen;
    while (start < end_ptr) {
        const char *slash = (const char *)memchr(start, '/', end_ptr - start);
        const char *part_end = slash ? slash : end_ptr;
        size_t part_len = (size_t)(part_end - start);

        if (part_len > 0) {
            bool is_last = (part_end == end_ptr);
            if (!should_skip_fqn_part(start, part_len, is_last, has_name)) {
                /* Drop a leading '.' from a dotfile / hidden-dir segment
                 * (".env" -> "env", ".github" -> "github"). Otherwise the QN
                 * separator '.' plus the segment's own leading '.' produce a
                 * malformed "proj..env" double-dot, and a root dotfile's empty
                 * stem collides with the project QN. */
                const char *seg = start;
                size_t seg_len = part_len;
                if (seg[0] == '.') {
                    seg++;
                    seg_len--;
                }
                if (seg_len > 0) {
                    *out++ = '.';
                    memcpy(out, seg, seg_len);
                    out += seg_len;
                }
            }
        }
        start = part_end + SKIP_ONE;
    }
    return out;
}

char *cbm_fqn_compute(CBMArena *a, const char *project, const char *rel_path, const char *name) {
    if (!project)
        project = "";
    if (!rel_path)
        rel_path = "";
    size_t proj_len = strlen(project);
    size_t path_len = strlen(rel_path);
    size_t name_len = name ? strlen(name) : 0;

    size_t max_len = proj_len + SKIP_ONE + path_len + SKIP_ONE + name_len + SKIP_ONE;
    char *buf = (char *)cbm_arena_alloc(a, max_len);
    if (!buf) {
        return NULL;
    }

    char *out = buf;
    memcpy(out, project, proj_len);
    out += proj_len;

    size_t plen = strip_ext_len(rel_path, path_len);
    out = append_path_segments(out, rel_path, plen, name && name_len > 0);

    if (name && name_len > 0) {
        *out++ = '.';
        memcpy(out, name, name_len);
        out += name_len;
    }
    *out = '\0';
    return buf;
}

size_t cbm_fqn_symbol_scope_len(const char *module_qn) {
    if (!module_qn) {
        return 0;
    }
    size_t len = strlen(module_qn);
    static const char suffix[] = ".__init__";
    size_t suffix_len = sizeof(suffix) - SKIP_ONE;
    if (len > suffix_len && memcmp(module_qn + len - suffix_len, suffix, suffix_len) == 0) {
        return len - suffix_len;
    }
    return len;
}

bool cbm_cjs_flat_pattern_entry(TSNode entry, TSNode *member, TSNode *local) {
    const char *kind = ts_node_type(entry);
    if (strcmp(kind, "shorthand_property_identifier_pattern") == 0) {
        *member = entry;
        *local = entry;
        return true;
    }
    if (strcmp(kind, "pair_pattern") != 0) {
        return false;
    }
    *member = ts_node_child_by_field_name(entry, TS_FIELD("key"));
    *local = ts_node_child_by_field_name(entry, TS_FIELD("value"));
    return !ts_node_is_null(*member) && !ts_node_is_null(*local) &&
           strcmp(ts_node_type(*member), "property_identifier") == 0 &&
           strcmp(ts_node_type(*local), "identifier") == 0;
}

/* `require('./x')` or `require('../x')`: one plain string, a relative path. */
static bool cjs_relative_require(TSNode call, const char *source) {
    static const char name[] = "require";
    const uint32_t name_len = sizeof(name) - SKIP_ONE;
    TSNode fn = ts_node_child_by_field_name(call, TS_FIELD("function"));
    TSNode args = ts_node_child_by_field_name(call, TS_FIELD("arguments"));
    if (ts_node_is_null(fn) || ts_node_is_null(args) ||
        strcmp(ts_node_type(fn), "identifier") != 0 ||
        ts_node_end_byte(fn) - ts_node_start_byte(fn) != name_len ||
        memcmp(source + ts_node_start_byte(fn), name, name_len) != 0 ||
        ts_node_named_child_count(args) != SKIP_ONE) {
        return false;
    }
    TSNode arg = ts_node_named_child(args, 0);
    uint32_t start = ts_node_start_byte(arg) + SKIP_ONE; /* past the quote */
    uint32_t end = ts_node_end_byte(arg);
    static const char up[] = "../";
    const uint32_t up_len = sizeof(up) - SKIP_ONE;
    return strcmp(ts_node_type(arg), "string") == 0 && end > start + up_len &&
           (memcmp(source + start, up, up_len) == 0 ||
            memcmp(source + start, up + SKIP_ONE, up_len - SKIP_ONE) == 0);
}

bool cbm_cjs_flat_require_pattern(TSNode declarator, const char *source) {
    if (ts_node_is_null(declarator) || !source ||
        strcmp(ts_node_type(declarator), "variable_declarator") != 0) {
        return false;
    }
    TSNode pattern = ts_node_child_by_field_name(declarator, TS_FIELD("name"));
    TSNode call = ts_node_child_by_field_name(declarator, TS_FIELD("value"));
    if (ts_node_is_null(pattern) || ts_node_is_null(call) ||
        strcmp(ts_node_type(pattern), "object_pattern") != 0 ||
        strcmp(ts_node_type(call), "call_expression") != 0 || !cjs_relative_require(call, source)) {
        return false;
    }
    bool any = false;
    uint32_t count = ts_node_named_child_count(pattern);
    for (uint32_t i = 0; i < count; i++) {
        TSNode entry = ts_node_named_child(pattern, i);
        TSNode member;
        TSNode local;
        if (cbm_cjs_flat_pattern_entry(entry, &member, &local)) {
            any = true;
        } else if (strcmp(ts_node_type(entry), "comment") != 0) {
            return false;
        }
    }
    /* Last, because a parent is found by descending from the root. */
    TSNode statement = any ? ts_node_parent(declarator) : TSNode{};
    TSNode file = ts_node_is_null(statement) ? statement : ts_node_parent(statement);
    return !ts_node_is_null(file) && strcmp(ts_node_type(file), "program") == 0;
}

bool cbm_fqn_index_scope(const char *rel_path, const char *module_qn, size_t *scope_len) {
    static const char stem[] = "index";
    static const char suffix[] = ".index";
    const size_t suffix_len = sizeof(suffix) - SKIP_ONE;
    if (!rel_path || !module_qn) {
        return false;
    }
    const char *slash = strrchr(rel_path, '/');
    const char *base = slash ? slash + SKIP_ONE : rel_path;
    const char *ext = strrchr(base, '.');
    size_t base_len = ext ? (size_t)(ext - base) : strlen(base);
    size_t len = strlen(module_qn);
    if (base_len != sizeof(stem) - SKIP_ONE || memcmp(base, stem, base_len) != 0 ||
        len <= suffix_len || memcmp(module_qn + len - suffix_len, suffix, suffix_len) != 0) {
        return false;
    }
    *scope_len = len - suffix_len;
    return true;
}

char *cbm_fqn_module(CBMArena *a, const char *project, const char *rel_path) {
    return cbm_fqn_compute(a, project, rel_path, NULL);
}

// True when a language derives its module from the CONTAINING DIRECTORY (Java
// package, Go package) rather than baking the filename stem into the module QN.
// For these languages a sibling file in the same dir shares the module, and the
// type/method name is appended once — so a class `Outer` in `Outer.java` is
// `proj.Outer`, not `proj.Outer.Outer`, and a method in `myapp/db/conn.go`
// belongs to module `proj.myapp.db`, not `proj.myapp.db.conn`.
static bool cbm_lang_module_is_dir(CBMLanguage lang) {
    return lang == CBM_LANG_JAVA || lang == CBM_LANG_GO;
}

char *cbm_fqn_module_source_lang(CBMArena *a, const char *project, const char *rel_path,
                                 CBMLanguage lang) {
    if (!cbm_lang_module_is_dir(lang)) {
        // All other languages keep the legacy filename-stem module QN.
        return cbm_fqn_module(a, project, rel_path);
    }
    if (!rel_path) {
        rel_path = "";
    }
    // Module is the CONTAINING DIRECTORY: strip the basename (last '/' segment).
    const char *last_slash = strrchr(rel_path, '/');
    if (!last_slash) {
        // Root file: dir is empty → module is just the project.
        return cbm_fqn_folder(a, project, "");
    }
    size_t dir_len = (size_t)(last_slash - rel_path);
    char *dir = (char *)cbm_arena_alloc(a, dir_len + SKIP_ONE);
    if (!dir) {
        return NULL;
    }
    memcpy(dir, rel_path, dir_len);
    dir[dir_len] = '\0';
    return cbm_fqn_folder(a, project, dir);
}

char *cbm_fqn_compute_source_lang(CBMArena *a, const char *project, const char *rel_path,
                                  const char *name, CBMLanguage lang) {
    if (!cbm_lang_module_is_dir(lang)) {
        // All other languages keep the legacy filename-stem symbol QN.
        return cbm_fqn_compute(a, project, rel_path, name);
    }
    char *module = cbm_fqn_module_source_lang(a, project, rel_path, lang);
    if (!module) {
        return NULL;
    }
    if (!name || !name[0]) {
        return module;
    }
    return cbm_arena_sprintf(a, "%s.%s", module, name);
}

char *cbm_fqn_folder(CBMArena *a, const char *project, const char *rel_dir) {
    // project.dir1.dir2
    size_t proj_len = strlen(project);
    size_t dir_len = strlen(rel_dir);
    size_t max_len = proj_len + SKIP_ONE + dir_len + SKIP_ONE;
    char *buf = (char *)cbm_arena_alloc(a, max_len);
    if (!buf) {
        return NULL;
    }

    char *out = buf;
    memcpy(out, project, proj_len);
    out += proj_len;

    if (dir_len > 0 && !(dir_len == SKIP_ONE && rel_dir[0] == '.')) {
        const char *start = rel_dir;
        const char *end_ptr = rel_dir + dir_len;
        while (start < end_ptr) {
            const char *slash = (const char *)memchr(start, '/', end_ptr - start);
            const char *part_end = slash ? slash : end_ptr;
            size_t part_len = (size_t)(part_end - start);
            if (part_len > 0) {
                *out++ = '.';
                memcpy(out, start, part_len);
                out += part_len;
            }
            start = part_end + SKIP_ONE;
        }
    }
    *out = '\0';
    return buf;
}

/* ── String literal classifier ──────────────────────────────────── */

// Check if a slash-prefixed string looks like a filesystem path.
static bool is_filesystem_path(const char *s, int len) {
    if (len <= MIN_SYS_PATH_LEN) {
        return false;
    }
    return strncmp(s, "/usr/", SLEN("/usr/")) == 0 || strncmp(s, "/bin/", SLEN("/bin/")) == 0 ||
           strncmp(s, "/etc/", SLEN("/etc/")) == 0 || strncmp(s, "/var/", SLEN("/var/")) == 0 ||
           strncmp(s, "/tmp/", SLEN("/tmp/")) == 0 || strncmp(s, "/opt/", SLEN("/opt/")) == 0 ||
           strncmp(s, "/home/", SLEN("/home/")) == 0 || strncmp(s, "/dev/", SLEN("/dev/")) == 0 ||
           strncmp(s, "/sys/", SLEN("/sys/")) == 0 || strncmp(s, "/proc/", SLEN("/proc/")) == 0;
}

// Check if a slash-prefixed string looks like a REST API path.
static bool is_rest_path(const char *s, int len) {
    if (is_filesystem_path(s, len)) {
        return false;
    }
    if (len > SKIP_ONE && s[len - SKIP_ONE] == '/') {
        return false; /* regex pattern */
    }
    if (s[SKIP_ONE] == '^') {
        return false; /* regex */
    }
    if (len == SKIP_ONE || (len == PAIR_LEN && s[SKIP_ONE] == '/')) {
        return false; /* bare / or // */
    }
    if (s[SKIP_ONE] == '.') {
        return false; /* relative path */
    }
    for (int i = SKIP_ONE; i < len && i < MAX_ROUTE_SCAN; i++) {
        char c = s[i];
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9')) {
            return true;
        }
    }
    return false;
}

static bool is_url_like(const char *s, int len) {
    if (len < MIN_ROUTE_LEN) {
        return false;
    }
    if (strstr(s, "://")) {
        return true;
    }
    if (s[0] == '/') {
        return is_rest_path(s, len);
    }
    return false;
}

static bool has_config_extension(const char *s, int len) {
    static const char *exts[] = {".toml", ".yaml", ".yml",  ".json",       ".ini",
                                 ".env",  ".cfg",  ".conf", ".properties", NULL};
    for (int i = 0; exts[i]; i++) {
        int elen = (int)strlen(exts[i]);
        if (len > elen && strcmp(s + len - elen, exts[i]) == 0) {
            return true;
        }
    }
    return false;
}

static bool is_env_var_pattern(const char *s, int len) {
    if (len < MIN_ROUTE_LEN || len > MAX_HEX_NAME_LEN) {
        return false;
    }
    bool has_upper = false;
    bool has_underscore = false;
    for (int i = 0; i < len; i++) {
        char c = s[i];
        if (c >= 'A' && c <= 'Z') {
            has_upper = true;
        } else if (c == '_') {
            has_underscore = true;
        } else if (c >= '0' && c <= '9') {
            /* digits ok */
        } else {
            return false;
        }
    }
    return has_upper && has_underscore;
}

int cbm_classify_string(const char *str, int len) {
    if (!str || len < PAIR_LEN) {
        return NOT_FOUND;
    }

    if (is_url_like(str, len)) {
        return CBM_STRREF_URL;
    }
    if (has_config_extension(str, len)) {
        return CBM_STRREF_CONFIG;
    }
    if (is_env_var_pattern(str, len)) {
        return CBM_STRREF_CONFIG;
    }

    return NOT_FOUND;
}

/* 1-based source-order ordinal of a top-level Go `init` function_declaration
 * among the file's `init`s. Unlike a line number, the ordinal is stable under
 * edits above the function: QNs are node identity, and a line-based suffix
 * would churn nodes on every unrelated insertion. One cursor pass over the
 * top-level declarations: ts_node_named_child(root, i) is O(i), so an indexed
 * loop is O(n^2) per init on a wide generated file. */
static int go_init_ordinal(TSNode fn_node, const char *source) {
    TSNode root = fn_node;
    for (TSNode p = ts_node_parent(root); !ts_node_is_null(p); p = ts_node_parent(p)) {
        root = p;
    }
    int ordinal = 0;
    TSTreeCursor cur = ts_tree_cursor_new(root);
    if (ts_tree_cursor_goto_first_child(&cur)) {
        do {
            TSNode child = ts_tree_cursor_current_node(&cur);
            if (strcmp(ts_node_type(child), "function_declaration") != 0) {
                continue;
            }
            TSNode name = ts_node_child_by_field_name(child, TS_FIELD("name"));
            if (ts_node_is_null(name)) {
                continue;
            }
            uint32_t start = ts_node_start_byte(name);
            if (ts_node_end_byte(name) - start != 4 || memcmp(source + start, "init", 4) != 0) {
                continue;
            }
            ordinal++;
            if (ts_node_eq(child, fn_node)) {
                break;
            }
        } while (ts_tree_cursor_goto_next_sibling(&cur));
    }
    ts_tree_cursor_delete(&cur);
    return ordinal;
}

/* Qualified name of a Go `init` function (upstream #1910). Go allows any
 * number of init() per package, even several in one file, so the flat
 * `pkg.init` collides and the graph upsert keeps one node. The QN folds in the
 * file basename and the init's per-file ordinal: `pkg.init#file.go:N`. Every
 * side that names an init calls this one function (the definition extractor,
 * compute_func_qn and the Go LSP's enclosing-function QN), so the three cannot
 * drift. A NULL base QN or path keeps base_qn as is. */
const char *cbm_go_init_qn(CBMArena *a, const char *base_qn, const char *rel_path, TSNode fn_node,
                           const char *source) {
    if (!base_qn || !rel_path) {
        return base_qn;
    }
    const char *base = strrchr(rel_path, '/');
    base = base ? base + 1 : rel_path;
    const char *qn =
        cbm_arena_sprintf(a, "%s#%s:%d", base_qn, base, go_init_ordinal(fn_node, source));
    return qn ? qn : base_qn;
}

/* Flatten a JS/TS `template_string` node into plain text (issue #1006).
 * String fragments are kept verbatim; each ${...} substitution becomes the
 * "{}" placeholder so client URLs built from template literals share the
 * canonical parameter shape of server-side route paths
 * (`/things/${id}/x` -> "/things/{}/x"). Returns NULL when the node yields
 * no text or exceeds the route-sized buffer. */
const char *cbm_template_string_text(CBMArena *a, TSNode node, const char *source) {
    enum { TPL_BUF = 512 };
    char buf[TPL_BUF];
    size_t pos = 0;
    uint32_t nc = ts_node_named_child_count(node);
    for (uint32_t i = 0; i < nc; i++) {
        TSNode c = ts_node_named_child(node, i);
        const char *k = ts_node_type(c);
        if (strcmp(k, "string_fragment") == 0) {
            char *frag = cbm_node_text(a, c, source);
            if (!frag) {
                continue;
            }
            size_t fl = strlen(frag);
            if (pos + fl >= TPL_BUF) {
                return NULL;
            }
            memcpy(buf + pos, frag, fl);
            pos += fl;
        } else if (strcmp(k, "template_substitution") == 0) {
            if (pos + PAIR_LEN >= TPL_BUF) {
                return NULL;
            }
            buf[pos++] = '{';
            buf[pos++] = '}';
        }
    }
    if (pos == 0) {
        return NULL;
    }
    return cbm_arena_strndup(a, buf, pos);
}
