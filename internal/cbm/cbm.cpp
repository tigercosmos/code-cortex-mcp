#include "cbm.h"
#include "arena.h"          // CBMArena, cbm_arena_init/alloc/strdup/destroy
#include "result_compact.h" // cbm_result_compact, cbm_work_arena_take/give/release
#include "helpers.h"
#include "lang_specs.h"
#include "extract_unified.h"
#include "lsp/go_lsp.h"
#include "lsp/c_lsp.h"
#include "lsp/php_lsp.h"
#include "lsp/py_lsp.h"
#include "lsp/ts_lsp.h"
#include "lsp/cs_lsp.h"
#include "lsp/java_lsp.h"
#include "lsp/kotlin_lsp.h"
#include "lsp/rust_lsp.h"
#include "lsp/lsp_work.h"
#include "preprocessor.h"
#include "sql_values.h" // #1735: literal INSERT rows kept out of the SQL parse
#include "foundation/compat.h"
#include "foundation/compat_fs.h"  // cbm_fopen — crash-supervisor per-file marker write
#include "foundation/hash_table.h" // CBMHashTable — crash-supervisor quarantine set
#include "foundation/limits.h"     // cbm_max_file_bytes — headers read by the #include lookup
#include "foundation/platform.h"   // cbm_safe_getenv — marker/quarantine paths
#include "tree_sitter/api.h" // TSParser, TSNode, TSTree, TSInput, TSLanguage, TSPoint, TSParseOptions, TSParseState
#include "foundation/constants.h"
#include "foundation/log.h" // cbm_log_warn -- extract.lsp.skipped / extract.walk.truncated
#include <mimalloc.h> // mi_malloc/mi_calloc/mi_realloc/mi_free/mi_usable_size — bind 3rd-party allocators (#424)
#if defined(CBM_BIND_TS_ALLOCATOR) && CBM_BIND_TS_ALLOCATOR
#include <sqlite3.h> // sqlite3_mem_methods, sqlite3_config, SQLITE_CONFIG_MALLOC — bind sqlite to mimalloc
#endif
#include <stdint.h> // uint32_t, uint64_t, int64_t
#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <time.h> // struct timespec, CLOCK_MONOTONIC
#include <string>
#include <string_view>
#include <unordered_set>
#include <algorithm>
#include <vector>

#include "foundation/cbm_atomic.h"

// Keep source ranges only for the current raw or preprocessed walk. A known
// primitive range can discharge its own pending work once, never another site.
struct CPPPendingOperators {
    struct Site {
        uint64_t range;
        bool discharged;
    };
    CBMFileResult *result;
    std::vector<Site> sites;
    bool prepared = false;
    CPPPendingOperators(CBMFileResult *r, bool enabled) : result(enabled ? r : nullptr) {
        if (result)
            result->cpp_operator_tracker = this;
    }
    void prepare() {
        std::sort(sites.begin(), sites.end(),
                  [](const Site &a, const Site &b) { return a.range < b.range; });
        prepared = true;
    }
    void finish() {
        if (result && result->cpp_operator_tracker == this)
            result->cpp_operator_tracker = nullptr;
    }
    ~CPPPendingOperators() {
        finish();
    }
};

void cbm_track_deferred_cpp_operator(CBMFileResult *result, uint32_t start, uint32_t end) {
    ++result->pending_cpp_operator_count;
    if (auto *tracker = static_cast<CPPPendingOperators *>(result->cpp_operator_tracker))
        tracker->sites.push_back({((uint64_t)start << 32) | end, false});
}

void cbm_discharge_builtin_cpp_operator(CBMFileResult *result, uint32_t start, uint32_t end) {
    if (!result)
        return;
    auto *tracker = static_cast<CPPPendingOperators *>(result->cpp_operator_tracker);
    if (!tracker || !tracker->prepared)
        return;
    uint64_t key = ((uint64_t)start << 32) | end;
    auto found = std::lower_bound(
        tracker->sites.begin(), tracker->sites.end(), key,
        [](const CPPPendingOperators::Site &site, uint64_t range) { return site.range < range; });
    if (found != tracker->sites.end() && found->range == key && !found->discharged) {
        found->discharged = true;
        --result->pending_cpp_operator_count;
    }
}

int cbm_materialize_deferred_cpp_operators(CBMFileResult *result) {
    if (!result || result->deferred_cpp_operator_count == 0)
        return 0;
    std::unordered_set<std::string> seen;
    auto key = [](const char *caller, std::string_view name, uint32_t byte) {
        std::string value(caller ? caller : "");
        value.push_back('\0');
        value.append(name);
        value.push_back('\0');
        value.append(std::to_string(byte));
        return value;
    };
    for (int i = 0; i < result->calls.count; ++i) {
        const auto &call = result->calls.items[i];
        if (call.requires_typed_resolution && call.callee_name)
            seen.insert(key(call.enclosing_func_qn, call.callee_name, call.source_byte));
    }
    int added = 0;
    for (int i = 0; i < result->resolved_calls.count; ++i) {
        const auto &resolved = result->resolved_calls.items[i];
        if (!resolved.binary_operator_line || !resolved.source_byte || !resolved.caller_qn ||
            !resolved.callee_qn)
            continue;
        // C++ member QNs use dots, with occasional :: in namespace prefixes.
        const char *leaf = strrchr(resolved.callee_qn, '.');
        leaf = leaf ? leaf + 1 : resolved.callee_qn;
        for (const char *scope = strstr(leaf, "::"); scope; scope = strstr(leaf, "::"))
            leaf = scope + 2;
        if (strncmp(leaf, "operator", 8) != 0)
            continue;
        const char *suffix = strstr(leaf, "@overload_");
        std::string_view name(leaf, suffix ? (size_t)(suffix - leaf) : strlen(leaf));
        if (!seen.insert(key(resolved.caller_qn, name, resolved.source_byte)).second)
            continue;
        CBMCall call = {0};
        call.callee_name = cbm_arena_strndup(&result->arena, name.data(), name.size());
        call.enclosing_func_qn = resolved.caller_qn;
        call.start_line = (int)resolved.binary_operator_line;
        call.source_byte = resolved.source_byte;
        call.requires_typed_resolution = true;
        cbm_calls_push(&result->calls, &result->arena, call);
        ++added;
    }
    return added;
}

// Atomic counters for profiling parse vs extraction time (nanoseconds).
static std::atomic<uint64_t> total_parse_ns = 0;
static std::atomic<uint64_t> total_extract_ns = 0;
static std::atomic<uint64_t> total_lsp_ns = 0;
static std::atomic<uint64_t> total_preprocess_ns = 0;
static std::atomic<uint64_t> total_files_preprocessed = 0;

/* Arena bytes attributed to each stage of cbm_extract_file, so the pipeline's
 * memory profile can say WHICH stage fills the per-file result arena that the
 * whole run then holds. Read via cbm_get_arena_stage_bytes. */
static std::atomic<uint64_t> arena_bytes_parse = 0;    /* module QN, error strings */
static std::atomic<uint64_t> arena_bytes_extract = 0;  /* defs/imports/unified walk */
static std::atomic<uint64_t> arena_bytes_lsp = 0;      /* per-file LSP scratch (freed per file) */
static std::atomic<uint64_t> arena_bytes_lsp_kept = 0; /* what the LSP leaves on the result */
static std::atomic<uint64_t> arena_bytes_pp = 0;       /* C/C++ preprocessed second pass */

void cbm_get_arena_stage_bytes(uint64_t *parse, uint64_t *extract, uint64_t *lsp,
                               uint64_t *lsp_kept, uint64_t *pp) {
    if (parse) {
        *parse = atomic_load(&arena_bytes_parse);
    }
    if (extract) {
        *extract = atomic_load(&arena_bytes_extract);
    }
    if (lsp) {
        *lsp = atomic_load(&arena_bytes_lsp);
    }
    if (lsp_kept) {
        *lsp_kept = atomic_load(&arena_bytes_lsp_kept);
    }
    if (pp) {
        *pp = atomic_load(&arena_bytes_pp);
    }
}

static std::atomic<uint64_t> total_files = 0;

// C/C++ preprocessor #define macros are extracted as Macro nodes (#375). On a
// macro-dense codebase (e.g. the Linux kernel: ~2.4M macros, 49% of all nodes)
// this is the dominant extraction cost, so it is gated to the full/advanced
// index modes. Default ON to preserve behavior for direct callers/tests; the
// pipeline sets it from the index mode before extraction. Set once pre-extract,
// read-only during, so a relaxed atomic is sufficient.
static std::atomic<int> g_extract_macros = 1;
void cbm_set_macro_extraction(int enabled) {
    atomic_store_explicit(&g_extract_macros, enabled ? 1 : 0, memory_order_relaxed);
}
int cbm_macro_extraction_enabled(void) {
    return atomic_load_explicit(&g_extract_macros, memory_order_relaxed);
}

#define NSEC_PER_SEC 1000000000ULL
#define USEC_TO_NSEC 1000ULL
/* Use compat.h's cbm_clock_gettime which accepts CLOCK_MONOTONIC (value
 * varies by platform: 1 on Linux/Windows, 6 on macOS). We pass the
 * platform value via the compat.h fallback. */
#if defined(CLOCK_MONOTONIC)
#define CBM_CLOCK_MONO CLOCK_MONOTONIC
#elif defined(__APPLE__)
#define CBM_CLOCK_MONO 6
#else
#define CBM_CLOCK_MONO 1
#endif

static uint64_t now_ns(void) {
    struct timespec ts;
    cbm_clock_gettime(CBM_CLOCK_MONO, &ts);
    return ((uint64_t)ts.tv_sec * NSEC_PER_SEC) + (uint64_t)ts.tv_nsec;
}

// cbm_get_profile returns accumulated parse/extract times and file count.
void cbm_get_profile(cbm_profile_out_t out) {
    *out.parse_ns = atomic_load(&total_parse_ns);
    *out.extract_ns = atomic_load(&total_extract_ns);
    *out.files = atomic_load(&total_files);
}

uint64_t cbm_get_lsp_ns(void) {
    return atomic_load(&total_lsp_ns);
}

uint64_t cbm_get_preprocess_ns(void) {
    return atomic_load(&total_preprocess_ns);
}

uint64_t cbm_get_files_preprocessed(void) {
    return atomic_load(&total_files_preprocessed);
}

// cbm_reset_profile zeros the profiling counters.
void cbm_reset_profile(void) {
    atomic_store(&total_parse_ns, 0);
    atomic_store(&total_extract_ns, 0);
    atomic_store(&total_lsp_ns, 0);
    atomic_store(&total_preprocess_ns, 0);
    atomic_store(&total_files_preprocessed, 0);
    atomic_store(&total_files, 0);
}

// --- Growable array push functions ---

#define GROW_ARRAY(arr, arena)                                                                 \
    do {                                                                                       \
        if ((arr)->count >= (arr)->cap) {                                                      \
            int new_cap = (arr)->cap == 0 ? CBM_SZ_32 : (arr)->cap * PAIR_LEN;                 \
            void *new_items =                                                                  \
                (void *)cbm_arena_alloc((arena), (size_t)new_cap * sizeof(*(arr)->items));     \
            if (!new_items)                                                                    \
                return;                                                                        \
            if ((arr)->items && (arr)->count > 0) {                                            \
                memcpy(new_items, (arr)->items, (size_t)(arr)->count * sizeof(*(arr)->items)); \
            }                                                                                  \
            (arr)->items = (__typeof__((arr)->items))new_items;                                \
            (arr)->cap = new_cap;                                                              \
        }                                                                                      \
    } while (0)

static bool cbm_is_ident_char(char c) {
    return isalnum((unsigned char)c) || c == '_';
}

/* True when a name continues past its first line break, so cutting it there
 * would change which definition it names:
 *   - an unclosed `<`, `(` or `[`: a C++ template-id split across lines
 *     (gtest's `Templates<T1, ..., T14,\n    T15, ...>` partial
 *     specializations, an explicit instantiation `Impl<\n    Role::kX>`).
 *     Cut, distinct specializations share `Templates<T1, ..., T14,` and
 *     merge (rocksdb: 84 Class nodes);
 *   - a trailing `operator` keyword whose operator sits on the next line
 *     (`operator\nbool`), or a trailing `::` (`operator N::\nT`): cut,
 *     conversion operators of a class share one truncated name. */
static bool cbm_name_continues_past_line(const char *text, const char *nl) {
    int depth = 0;
    for (const char *p = text; p < nl; p++) {
        if (*p == '<' || *p == '(' || *p == '[') {
            depth++;
        } else if ((*p == '>' || *p == ')' || *p == ']') && depth > 0) {
            depth--;
        }
    }
    if (depth > 0) {
        return true;
    }
    size_t n = (size_t)(nl - text);
    while (n > 0 && (text[n - 1] == ' ' || text[n - 1] == '\t')) {
        n--;
    }
    if (n >= 2 && text[n - 2] == ':' && text[n - 1] == ':') {
        return true; /* `operator N::\nT`: a scope operator never ends a name */
    }
    static const char kw[] = "operator";
    const size_t kw_len = sizeof(kw) - 1;
    if (n < kw_len || memcmp(text + n - kw_len, kw, kw_len) != 0) {
        return false;
    }
    return n == kw_len || !cbm_is_ident_char(text[n - kw_len - 1]);
}

/* Fold each line break, with the blanks around it, into at most one space,
 * so a name that continues past its first line reads as it would on one. */
static const char *cbm_fold_lines(CBMArena *a, const char *text) {
    size_t len = strlen(text);
    char *out = (char *)cbm_arena_alloc(a, len + 1);
    if (!out) {
        return text;
    }
    size_t n = 0;
    for (size_t i = 0; i < len;) {
        if (text[i] != '\r' && text[i] != '\n') {
            out[n++] = text[i++];
            continue;
        }
        while (n > 0 && (out[n - 1] == ' ' || out[n - 1] == '\t')) {
            n--;
        }
        while (i < len &&
               (text[i] == ' ' || text[i] == '\t' || text[i] == '\r' || text[i] == '\n')) {
            i++;
        }
        /* A space only where one is needed to keep tokens apart: between two
         * identifier characters (`operator bool`) or after a comma
         * (`T2, NoneT`); `Impl<Role>`, `operator()` join directly. */
        if (n > 0 && i < len && cbm_is_ident_char(text[i]) &&
            (cbm_is_ident_char(out[n - 1]) || out[n - 1] == ',')) {
            out[n++] = ' ';
        }
    }
    out[n] = '\0';
    return out;
}

/* A definition name never spans lines. Config extractors hand over a node's
 * whole text — a YAML block key, a Makefile recipe (`endif\n\n$(obj)/x.h`), a
 * ktest .conf directive — and the line break rode into the graph (upstream
 * probe: 8,301 Field nodes on elastic/elasticsearch, 91 kernel nodes). Cut at
 * the first line break and drop trailing blanks; the qualified name carries
 * the same text as its last segment and is cut the same way. A bracketed name
 * that continues past the break is folded onto one line instead (fork-only,
 * see cbm_name_continues_past_line). */
static const char *cbm_first_line(CBMArena *a, const char *text) {
    if (!text) {
        return text;
    }
    const char *nl = strpbrk(text, "\r\n");
    if (!nl) {
        return text;
    }
    if (cbm_name_continues_past_line(text, nl)) {
        return cbm_fold_lines(a, text);
    }
    size_t n = (size_t)(nl - text);
    while (n > 0 && (text[n - 1] == ' ' || text[n - 1] == '\t')) {
        n--;
    }
    char *cut = (char *)cbm_arena_alloc(a, n + 1);
    if (!cut) {
        return text;
    }
    memcpy(cut, text, n);
    cut[n] = '\0';
    return cut;
}

/* JS/TS files: a definition named by a literal token is the walker naming a
 * function or variable from an object key or a numeric pattern element —
 * `{}` (1,534 incoming CALLS on microsoft/TypeScript's test baselines), `1`,
 * a parenthesised type. An identifier starts with a letter, `_`, `$`, `#`
 * (private members) or a non-ASCII byte; anything else is not a name. */
static bool cbm_js_family_path(const char *path) {
    if (!path) {
        return false;
    }
    const char *dot = strrchr(path, '.');
    if (!dot) {
        return false;
    }
    static const char *const exts[] = {".js",  ".mjs", ".cjs", ".jsx", ".ts",
                                       ".mts", ".cts", ".tsx", NULL};
    for (int i = 0; exts[i]; i++) {
        if (strcmp(dot, exts[i]) == 0) {
            return true;
        }
    }
    return false;
}

static bool cbm_js_name_is_junk(const char *name, const char *label) {
    if (!name || !name[0]) {
        return false; /* empty names are handled by the callers' own rules */
    }
    unsigned char c = (unsigned char)name[0];
    /* A numeric name is a valid member key — `class C { 1() {} }`,
     * `{ 3() {} }` — so it is junk only as a Variable, where it is a
     * destructuring pattern element (`1`). */
    if (c >= '0' && c <= '9') {
        return label && strcmp(label, "Variable") == 0;
    }
    bool identifier_start = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '_' ||
                            c == '$' || c == '#' || c >= 0x80;
    /* Member names JS spells without an identifier start are still names:
     * computed keys (`[Symbol.iterator]`), string-literal keys (`"my-key"`,
     * `'x'`) and escaped identifiers (`А`). Upstream measured on the
     * TypeScript corpus: 1,531 `[…]` members, 97 quoted members, 154 escaped
     * identifiers — all real definitions. What remains ({…} patterns, numeric
     * literals, parenthesised types, `...rest`) is a token, not a name. */
    bool member_key_start = c == '[' || c == '"' || c == '\'' || c == '\\';
    return !identifier_start && !member_key_start;
}

void cbm_defs_push(CBMDefArray *arr, CBMArena *a, CBMDefinition def) {
    def.name = cbm_first_line(a, def.name);
    def.qualified_name = cbm_first_line(a, def.qualified_name);
    if (cbm_js_family_path(def.file_path) && cbm_js_name_is_junk(def.name, def.label)) {
        return;
    }
    GROW_ARRAY(arr, a);
    arr->items[arr->count++] = def;
}

void cbm_calls_push(CBMCallArray *arr, CBMArena *a, CBMCall call) {
    // Call records dominate large-file extraction. Reclaim superseded array
    // buffers instead of retaining every geometric copy in the bump arena.
    if (arr->count >= arr->cap) {
        if (arr->cap > INT_MAX / PAIR_LEN) {
            return;
        }
        int new_cap = arr->cap == 0 ? CBM_SZ_32 : arr->cap * PAIR_LEN;
        if ((size_t)new_cap > SIZE_MAX / sizeof(*arr->items)) {
            return;
        }
        auto *items =
            (CBMCall *)cbm_arena_grow_buffer(a, arr->items, (size_t)new_cap * sizeof(*arr->items));
        if (!items) {
            // LSP passes can append through a different scratch arena, and
            // scratch reclamation can copy arrays back into bump storage.
            // Preserve that ownership-transfer path without reallocating a
            // buffer owned by another arena or a slice of a bump block.
            GROW_ARRAY(arr, a);
        } else {
            arr->items = items;
            arr->cap = new_cap;
        }
    }
    arr->items[arr->count++] = call;
}

void cbm_imports_push(CBMImportArray *arr, CBMArena *a, CBMImport imp) {
    GROW_ARRAY(arr, a);
    arr->items[arr->count++] = imp;
}

bool cbm_imports_local_binds_runtime_name(const CBMImportArray *imports, const char *local_name) {
    if (!imports || !local_name) {
        return true;
    }
    bool seen = false;
    for (int i = 0; i < imports->count; i++) {
        const CBMImport *imp = &imports->items[i];
        if (!imp->local_name || strcmp(imp->local_name, local_name) != 0) {
            continue;
        }
        if (cbm_import_binds_runtime_name(imp)) {
            return true;
        }
        seen = true;
    }
    return !seen;
}

bool cbm_imports_have_type_only(const CBMImportArray *imports) {
    for (int i = 0; imports && i < imports->count; i++) {
        if (!cbm_import_binds_runtime_name(&imports->items[i])) {
            return true;
        }
    }
    return false;
}

void cbm_usages_push(CBMUsageArray *arr, CBMArena *a, CBMUsage usage) {
    GROW_ARRAY(arr, a);
    arr->items[arr->count++] = usage;
}

void cbm_throws_push(CBMThrowArray *arr, CBMArena *a, CBMThrow thr) {
    GROW_ARRAY(arr, a);
    arr->items[arr->count++] = thr;
}

void cbm_rw_push(CBMRWArray *arr, CBMArena *a, CBMReadWrite rw) {
    GROW_ARRAY(arr, a);
    arr->items[arr->count++] = rw;
}

void cbm_typerefs_push(CBMTypeRefArray *arr, CBMArena *a, CBMTypeRef tr) {
    GROW_ARRAY(arr, a);
    arr->items[arr->count++] = tr;
}

void cbm_envaccess_push(CBMEnvAccessArray *arr, CBMArena *a, CBMEnvAccess ea) {
    GROW_ARRAY(arr, a);
    arr->items[arr->count++] = ea;
}

void cbm_typeassign_push(CBMTypeAssignArray *arr, CBMArena *a, CBMTypeAssign ta) {
    GROW_ARRAY(arr, a);
    arr->items[arr->count++] = ta;
}

void cbm_fieldtype_push(CBMFieldTypeArray *arr, CBMArena *a, CBMFieldType ft) {
    GROW_ARRAY(arr, a);
    arr->items[arr->count++] = ft;
}

void cbm_stringref_push(CBMStringRefArray *arr, CBMArena *a, CBMStringRef sr) {
    GROW_ARRAY(arr, a);
    arr->items[arr->count++] = sr;
}

void cbm_infrabinding_push(CBMInfraBindingArray *arr, CBMArena *a, CBMInfraBinding ib) {
    GROW_ARRAY(arr, a);
    arr->items[arr->count++] = ib;
}

void cbm_impltrait_push(CBMImplTraitArray *arr, CBMArena *a, CBMImplTrait it) {
    GROW_ARRAY(arr, a);
    arr->items[arr->count++] = it;
}

void cbm_resolvedcall_push(CBMResolvedCallArray *arr, CBMArena *a, CBMResolvedCall rc) {
    GROW_ARRAY(arr, a);
    arr->items[arr->count++] = rc;
}

void cbm_channels_push(CBMChannelArray *arr, CBMArena *a, CBMChannel ch) {
    GROW_ARRAY(arr, a);
    arr->items[arr->count++] = ch;
}

// --- String input reader (for parse_with_options) ---

typedef struct {
    const char *string;
    uint32_t length;
    /* #2078: serve one "\n" at offset `length` -- see cbm_parse_source. */
    bool virtual_newline;
    /* The source holds a NUL byte: serve each one as U+0001 -- see cbm_string_read. */
    bool has_nul;
} CBMStringInput;

static const char *cbm_string_read(void *payload, uint32_t byte, TSPoint point,
                                   uint32_t *bytes_read) {
    (void)point;
    CBMStringInput *self = (CBMStringInput *)payload;
    if (byte >= self->length) {
        if (self->virtual_newline && byte == self->length) {
            *bytes_read = 1;
            return "\n";
        }
        *bytes_read = 0;
        return "";
    }
    const char *chunk = self->string + byte;
    uint32_t remaining = self->length - byte;
    if (self->has_nul) {
        /* Grammars take lookahead 0 for the end of the input, so a NUL inside a
         * string literal ended the file there. Offsets and node text are still
         * the source's own; only the parser sees the stand-in byte. */
        if (*chunk == '\0') {
            *bytes_read = 1;
            return "\x01";
        }
        const char *nul = (const char *)memchr(chunk, '\0', remaining);
        if (nul) {
            remaining = (uint32_t)(nul - chunk);
        }
    }
    *bytes_read = remaining;
    return chunk;
}

/* Where the parser stands after reading all `len` real bytes. */
static TSPoint cbm_source_end_point(const char *source, uint32_t len) {
    TSPoint end = {0, 0};
    const char *p = source;
    const char *stop = source + len;
    const char *nl;
    while (p < stop && (nl = (const char *)memchr(p, '\n', (size_t)(stop - p))) != NULL) {
        end.row++;
        p = nl + 1;
    }
    end.column = (uint32_t)(stop - p);
    return end;
}

/* #2078: parse every file as if its last line were terminated.
 *
 * Many grammars treat the line terminator as part of the construct it ends --
 * a markdown fence, heading or list marker, a Makefile recipe, a Dockerfile
 * instruction. A file whose last byte is not "\n" leaves that construct
 * unterminated: at best a zero-width MISSING token (#1610/#1746 excuse those at
 * EOF), at worst a WIDTH-BEARING error that costs the whole last line or, for a
 * one-line file, the whole file, and sometimes a silent loss (an unterminated
 * markdown heading produced no Section and no flag). The same bytes plus one
 * "\n" parse clean, so the absent newline is supplied instead of excused.
 *
 * The parser reads one virtual "\n" past EOF; afterwards a single tree edit
 * deletes it again. tree-sitter's own edit arithmetic then clamps every node
 * that reached into the virtual byte back to the real end -- byte offsets AND
 * row/column points -- so every consumer (def line ranges, node text, call
 * byte spans, parse-coverage ranges, the retained tree the LSP passes reuse)
 * sees only real bytes and real lines; nothing downstream needs to know. The
 * caller's buffer is never copied or written.
 *
 * A file that is empty or already ends in "\n" is parsed exactly as before. */
TSTree *cbm_parse_source(TSParser *parser, const char *source, uint32_t source_len,
                         TSParseOptions opts) {
    CBMStringInput input = {source, source_len, source_len > 0 && source[source_len - 1] != '\n',
                            source_len > 0 && memchr(source, '\0', source_len) != NULL};
    TSInput ts_input = {&input, cbm_string_read, TSInputEncodingUTF8, NULL};
    TSTree *tree = ts_parser_parse_with_options(parser, NULL, ts_input, opts);
    if (tree && input.virtual_newline) {
        TSPoint end = cbm_source_end_point(source, source_len);
        TSInputEdit drop_virtual_newline = {};
        drop_virtual_newline.start_byte = source_len;
        drop_virtual_newline.old_end_byte = source_len + 1;
        drop_virtual_newline.new_end_byte = source_len;
        drop_virtual_newline.start_point = end;
        drop_virtual_newline.old_end_point = {end.row + 1, 0};
        drop_virtual_newline.new_end_point = end;
        ts_tree_edit(tree, &drop_virtual_newline);
    }
    return tree;
}

// --- Parse timeout callback ---

/* Budget for the tree-sitter progress callback. The PRIMARY gate is per-thread
 * CPU time: a worker descheduled under contention burns WALL time but not CPU,
 * so a starved-but-parseable file must NOT be abandoned merely because the
 * budget elapsed in wall-clock against near-zero CPU. That false "parse
 * timeout" silently dropped a file's defs and, with them, every cross-file edge
 * those defs anchored. A generous WALL ceiling stays as a backstop so a
 * genuinely stuck/spinning parse still terminates in bounded time. */
enum { CBM_PARSE_WALL_CEILING_FACTOR = 12 }; /* ~60 s ceiling for the 5 s CPU budget */
/* A parse that used more than 1/N of the per-file budget disqualifies the file
 * from the unbudgeted LSP walks (see extract_file_impl_body). */
enum { CBM_LSP_BUDGET_SHARE_DIV = 2 };
/* The unified walk may spend this many parse budgets of thread CPU time: wide
 * enough for a 7,873-definition reference file (~10 s), tight enough to stop the
 * generated JIT tests (65-350 s). */
enum { CBM_WALK_BUDGET_FACTOR = 6 };
/* A tree deeper than this takes no per-file or cross-file LSP walk. Several
 * resolvers recurse once per tree level (cs_resolve_calls_in_node, the TS
 * process_node, go_/rust_eval_expr_type), and a left-nested `a + a + ... + a`
 * chain 16,000 terms long overflows an 8 MB stack in TS, Go and Rust; 8,000
 * passes in every language (measured 2026-09-26). The CPU budgets used to hide
 * this for C#, Go and Rust by accident — the unified walk was quadratic on deep
 * trees, so a deep file ran out of budget before its LSP walk — and once the
 * walk carried its own parent chain (upstream 8c1a9d61) nothing did. Depth is
 * a property of the file, so unlike the budgets this rule gives the same answer
 * on every machine. Half the verified-safe depth. */
enum { CBM_LSP_MAX_TREE_DEPTH = 4096 };

typedef struct {
    uint64_t cpu_deadline_ns;   // trip once this thread's CPU time passes it
    uint64_t cpu_idle_until_ns; // wall time before which the CPU budget cannot be spent
    uint64_t wall_ceiling_ns;   // hard wall backstop for a spinning/stuck parse
} CBMParseBudget;

#ifdef CBM_ENABLE_TEST_SEAMS
/* Deterministic RED-repro seam (armed by CBM_TEST_WALL_STALL_ON): when set, the
 * timeout callback reads the WALL clock this many ns ahead of reality while CPU
 * time is untouched, emulating a worker descheduled long enough for a wall-only
 * budget to elapse. Thread-local so it cannot leak across worker threads. */
static thread_local uint64_t tl_parse_wall_seam_offset_ns = 0;
#endif

/* tree-sitter's TSProgressCallback mandates a non-const TSParseState*. */
// cppcheck-suppress constParameterCallback
static bool cbm_timeout_cb(TSParseState *state) {
    const CBMParseBudget *budget = (const CBMParseBudget *)state->payload;
    uint64_t real_wall = now_ns();
    uint64_t wall = real_wall;
#ifdef CBM_ENABLE_TEST_SEAMS
    wall += tl_parse_wall_seam_offset_ns;
#endif
    if (wall > budget->wall_ceiling_ns) {
        return true;
    }
    /* A thread cannot burn more CPU than the wall time that passed, so until the
     * budget has elapsed in real wall time the CPU clock (a syscall) need not be
     * read. The seam offset is deliberately not applied here: it fakes wall time,
     * not CPU time. */
    if (real_wall <= budget->cpu_idle_until_ns) {
        return false;
    }
    return cbm_thread_cpu_time_ns() > budget->cpu_deadline_ns;
}

// --- Thread-local parser pool ---
// TSParser is not thread-safe, but can be reused across files on the same thread.
// We keep one parser per thread, and just switch language as needed.
// This avoids ~70K ts_parser_new()/ts_parser_delete() cycles on large repos.

static CBM_TLS TSParser *tl_parser = NULL;
static CBM_TLS CBMLanguage tl_parser_lang = CBM_LANG_COUNT; // invalid sentinel

// Get or create a thread-local parser configured for the given language.
static TSParser *get_thread_parser(const TSLanguage *ts_lang, CBMLanguage lang) {
    if (!tl_parser) {
        tl_parser = ts_parser_new();
        if (!tl_parser) {
            return NULL;
        }
        tl_parser_lang = CBM_LANG_COUNT;
    }
    if (tl_parser_lang != lang) {
        ts_parser_set_language(tl_parser, ts_lang);
        tl_parser_lang = lang;
    }
    return tl_parser;
}

// --- Allocator binding (defense-in-depth, #424) ---

/* Bind tree-sitter and sqlite3 to mimalloc explicitly so a correct
 * binary does NOT depend on the fragile MI_OVERRIDE symbol override. Under
 * MI_OVERRIDE=1 — particularly the Windows static-MinGW link with
 * --allow-multiple-definition — `malloc`/`free` can resolve to DIFFERENT
 * allocators (mimalloc vs the CRT) inside third-party libs, so a block
 * allocated by mimalloc gets freed by the CRT (or vice-versa), corrupting the
 * heap freelist (#424). Binding each library through one explicit allocator
 * eliminates that mismatch class generically, on every platform.
 *
 * Guarded to the production build (CBM_BIND_TS_ALLOCATOR=1, which CFLAGS_PROD
 * defines alongside MI_OVERRIDE=1). The test build is CRT + ASan, where binding
 * to mimalloc would mismatch ASan/CRT frees — there these binds compile to
 * no-ops and the build stays unchanged. */

/* SQLite on a dedicated mimalloc heap per thread: ON only in the index worker,
 * whose default heap holds the graph (SQLite churn on that heap paid mimalloc's
 * free-page search per allocation: upstream measured the kernel's coverage
 * publish at 132 s vs 9.4 s). OFF everywhere else: a thread-per-connection
 * server creates a heap per such thread, and deleting that heap at thread exit
 * leaves every block the shared connection keeps beyond the request (page
 * cache, statement cache, schema objects) on pages no heap owns any more --
 * upstream's Linux soak grew 180 KB per query, 11 -> 144 MB in ten minutes.
 * The switch exists in every build; where the allocator binds are compiled out
 * (this fork's CMake build never defines CBM_BIND_TS_ALLOCATOR) it changes
 * nothing. mi_free is heap-agnostic, so the free path is untouched either way. */
static cbm_atomic_int g_sqlite_dedicated_heap;

void cbm_sqlite_dedicated_heap(bool on) {
    atomic_store_explicit(&g_sqlite_dedicated_heap, on ? 1 : 0, memory_order_relaxed);
}

bool cbm_sqlite_dedicated_heap_enabled(void) {
    return atomic_load_explicit(&g_sqlite_dedicated_heap, memory_order_relaxed) != 0;
}

#if defined(CBM_BIND_TS_ALLOCATOR) && CBM_BIND_TS_ALLOCATOR
#include <assert.h>

/* One heap per thread, created on first use while the switch is on; the
 * thread's heap is released with the thread. NULL = the calling thread's
 * default heap (plain mi_malloc), which is the pre-switch behaviour. */
static thread_local mi_heap_t *tl_sqlite_heap;

static mi_heap_t *sqlite_heap(void) {
    if (!cbm_sqlite_dedicated_heap_enabled()) {
        return NULL;
    }
    if (!tl_sqlite_heap) {
        tl_sqlite_heap = mi_heap_new();
    }
    return tl_sqlite_heap;
}

/* sqlite3 mem methods backed by mimalloc. sqlite's xMalloc/xRealloc/xSize use
 * `int` sizes; wrap with size_t casts. xRoundup rounds to an 8-byte boundary
 * (sqlite requires 8-byte-aligned roundup, and mimalloc honors that alignment).
 * Field order matches struct sqlite3_mem_methods exactly:
 * xMalloc, xFree, xRealloc, xSize, xRoundup, xInit, xShutdown, pAppData. */
static void *cbm_sqlite_malloc(int n) {
    mi_heap_t *heap = sqlite_heap();
    return heap ? mi_heap_malloc(heap, (size_t)n) : mi_malloc((size_t)n);
}
static void cbm_sqlite_free(void *p) {
    mi_free(p);
}
static void *cbm_sqlite_realloc(void *p, int n) {
    mi_heap_t *heap = sqlite_heap();
    return heap ? mi_heap_realloc(heap, p, (size_t)n) : mi_realloc(p, (size_t)n);
}
static int cbm_sqlite_size(void *p) {
    return (int)mi_usable_size(p);
}
static int cbm_sqlite_roundup(int n) {
    return (n + 7) & ~7; /* round up to 8-byte boundary */
}
static int cbm_sqlite_meminit(void *appdata) {
    (void)appdata;
    return SQLITE_OK;
}
static void cbm_sqlite_memshutdown(void *appdata) {
    (void)appdata;
}
#endif /* CBM_BIND_TS_ALLOCATOR */

void cbm_alloc_init(void) {
#if defined(CBM_BIND_TS_ALLOCATOR) && CBM_BIND_TS_ALLOCATOR
    static int alloc_bound = 0; /* single-threaded startup; plain int is fine */
    if (alloc_bound) {
        return;
    }
    alloc_bound = 1;

    /* tree-sitter runtime (was previously bound in cbm_init; consolidated here). */
    ts_set_allocator(mi_malloc, mi_calloc, mi_realloc, mi_free);

    /* sqlite3. SQLITE_CONFIG_MALLOC MUST run before sqlite3_initialize / the
     * first sqlite3_open* — otherwise sqlite3_config returns SQLITE_MISUSE
     * silently and the binding is ignored. cbm_alloc_init() runs as the very
     * first statement of main(), before cbm_mcp_server_new → cbm_store_open*. */
    static sqlite3_mem_methods cbm_sqlite_mem = {
        cbm_sqlite_malloc,      /* xMalloc */
        cbm_sqlite_free,        /* xFree */
        cbm_sqlite_realloc,     /* xRealloc */
        cbm_sqlite_size,        /* xSize */
        cbm_sqlite_roundup,     /* xRoundup */
        cbm_sqlite_meminit,     /* xInit */
        cbm_sqlite_memshutdown, /* xShutdown */
        NULL,                   /* pAppData */
    };
    int sqlite_rc = sqlite3_config(SQLITE_CONFIG_MALLOC, &cbm_sqlite_mem);
    assert(sqlite_rc == SQLITE_OK && "SQLITE_CONFIG_MALLOC must run before sqlite3_initialize");
    (void)sqlite_rc;
#endif /* CBM_BIND_TS_ALLOCATOR */
}

// --- Init/Shutdown ---

static int cbm_initialized = 0;

int cbm_init(void) {
    if (cbm_initialized) {
        return 0;
    }
    enum { CBM_INIT_DONE = 1 };
    cbm_initialized = CBM_INIT_DONE;
    /* Defense-in-depth allocator binds (idempotent). main() calls cbm_alloc_init
     * first; this covers non-main entry points (pipeline passes call cbm_init).
     * For sqlite the SQLITE_CONFIG_MALLOC bind only takes effect if it runs
     * before sqlite initializes — main() guarantees that ordering; here it is a
     * best-effort idempotent re-assert for paths that never hit main(). */
    cbm_alloc_init();
    return 0;
}

void cbm_reset_thread_parser(void) {
    // Release parser's internal slab-allocated subtrees (stack, cached token).
    // Must be called BEFORE cbm_slab_reset_thread() to avoid corrupting
    // live slab chunks that the parser still references.
    if (tl_parser) {
        ts_parser_reset(tl_parser);
    }
}

void cbm_destroy_thread_parser(void) {
    // Full cleanup: delete the parser. Call on worker thread exit.
    if (tl_parser) {
        ts_parser_delete(tl_parser);
        tl_parser = NULL;
        tl_parser_lang = CBM_LANG_COUNT;
    }
    /* This thread is done extracting: drop the parked working arena too.
     * Every worker-exit path already calls this, so one site covers them. */
    cbm_work_arena_release();
}

void cbm_shutdown(void) {
    // Clean up thread-local parser for the calling thread.
    // Note: other threads' TLS parsers are freed when those threads exit.
    cbm_destroy_thread_parser();
    cbm_initialized = 0;
}

// --- Bottleneck call-name classification (language-agnostic heuristics) ---

// Case-insensitive equality for short callee names.
static bool name_ieq(const char *a, const char *b) {
    for (; *a && *b; a++, b++) {
        if (tolower((unsigned char)*a) != tolower((unsigned char)*b)) {
            return false;
        }
    }
    return *a == '\0' && *b == '\0';
}

static bool name_in_set(const char *name, const char *const *set) {
    for (const char *const *s = set; *s; s++) {
        if (name_ieq(name, *s)) {
            return true;
        }
    }
    return false;
}

// Linear-scan / membership calls: a hit inside a loop is the textbook hidden
// O(n^2) (cf. Olivo et al., PLDI'15) that syntactic loop-depth alone misses.
static bool is_linear_scan_name(const char *n) {
    static const char *const set[] = {"find",    "indexof",   "contains", "includes", "search",
                                      "lookup",  "strstr",    "strchr",   "strrchr",  "memchr",
                                      "find_if", "findindex", "count",    "index",    NULL};
    return name_in_set(n, set);
}

// Allocation / growable-append calls: repeated inside a loop is the classic
// accidental reallocation / string-concat O(n^2). Names are deliberately
// conservative; meaningless in some languages → simply never matches there.
static bool is_alloc_name(const char *n) {
    static const char *const set[] = {"malloc",  "calloc",    "realloc",      "strdup", "strndup",
                                      "append",  "push_back", "emplace_back", "concat", "strcat",
                                      "strncat", "push",      "pushback",     NULL};
    return name_in_set(n, set);
}

// Extract the receiver identifier from a def's receiver text — Go's
// "(s *Store)" / "(s Store)" → "s". Stores the identifier start in *out and
// returns its length; returns 0 for unnamed receivers ("(*Store)", "(Store)"),
// where no second token follows the identifier (a lone token is the TYPE, not
// a name — such methods have no receiver variable to call through anyway).
static size_t receiver_ident(const char *recv_text, const char **out) {
    const char *p = recv_text;
    if (*p == '(') {
        p++;
    }
    while (*p == ' ' || *p == '\t') {
        p++;
    }
    const char *start = p;
    while ((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') || (*p >= '0' && *p <= '9') ||
           *p == '_') {
        p++;
    }
    size_t len = (size_t)(p - start);
    if (len == 0) {
        return 0; // "(*Store)": leading '*', no identifier
    }
    while (*p == ' ' || *p == '\t') {
        p++;
    }
    if (*p == ')' || *p == '\0') {
        return 0; // "(Store)": single token is the type, receiver unnamed
    }
    *out = start;
    return len;
}

// Whether a callee expression targets the same instance/class as the enclosing
// def, i.e. counts as genuine self-recursion rather than a same-named call on a
// different receiver. callee_name may be bare ("recur") or qualified
// ("self.recur", "this.recur", "super().save", "axios.get", "self.obj.recur").
//
// Bare names have no receiver → assume self-call (free function calling itself
// by bare name; preserves prior behavior). Qualified names: the receiver chain
// is everything before the LAST '.', and the WHOLE chain must name the same
// object — self/this/cls/@self, or the enclosing def's own receiver identifier
// (Go: `s` in `func (s *Store) save()`, from CBMDefinition.receiver). Matching
// the whole chain (not its first segment) keeps self.obj.recur() out: it
// targets self's FIELD obj, a different object. super() is the parent class and
// any other receiver (axios, console, ...) a different target. See #599.
static bool is_self_receiver(const char *callee_name, const char *def_receiver) {
    if (!callee_name || !callee_name[0]) {
        return false;
    }
    const char *dot = strrchr(callee_name, '.');
    if (!dot) {
        return true; // bare name → self-recursion candidate
    }
    size_t rlen = (size_t)(dot - callee_name);
    static const char *const self_receivers[] = {"self", "this", "cls", "@self", NULL};
    for (int i = 0; self_receivers[i]; i++) {
        size_t sl = strlen(self_receivers[i]);
        if (rlen == sl && strncmp(callee_name, self_receivers[i], sl) == 0) {
            return true;
        }
    }
    if (def_receiver) {
        const char *rid = NULL;
        size_t ril = receiver_ident(def_receiver, &rid);
        if (ril > 0 && ril == rlen && strncmp(callee_name, rid, ril) == 0) {
            return true; // call through the enclosing method's own receiver
        }
    }
    return false; // super() / axios / console / self.obj / any other receiver
}

// Count parameters from a signature string like "(int a, Foo* b, cb (*)(int,int))".
// Fallback for languages where param_names isn't populated (e.g. C keeps only the
// signature text). Counts commas at the top paren level; treats "()"/"(void)" as 0.
// Approximate by design (a structural smell, not an exact arity).
static int count_params_from_signature(const char *sig) {
    if (!sig) {
        return 0;
    }
    const char *p = sig;
    while (*p && *p != '(') {
        p++;
    }
    if (*p != '(') {
        return 0;
    }
    p++;
    const char *list = p;
    int depth = 0;
    int commas = 0;
    bool any = false;
    for (; *p; p++) {
        char ch = *p;
        if (ch == '(' || ch == '[' || ch == '{' || ch == '<') {
            depth++;
        } else if (ch == ')') {
            if (depth == 0) {
                break;
            }
            depth--;
        } else if (ch == ']' || ch == '}' || ch == '>') {
            if (depth > 0) {
                depth--;
            }
        } else if (ch == ',' && depth == 0) {
            commas++;
        } else if (!isspace((unsigned char)ch)) {
            any = true;
        }
    }
    if (!any) {
        return 0; /* "()" */
    }
    if (commas == 0) {
        while (*list == ' ' || *list == '\t') {
            list++;
        }
        if (strncmp(list, "void", 4) == 0 &&
            (list[4] == ')' || list[4] == ' ' || list[4] == '\0')) {
            return 0; /* C "(void)" */
        }
    }
    return commas + 1;
}

// --- Main extraction function ---

/* Test-only deterministic fault injection for the crash/hang supervisor tests.
 * Gated entirely behind env vars that are never set in production; a matching
 * rel_path either aborts (a fault signal the supervisor classifies as a crash)
 * or spins forever (an external-scanner infinite loop the quiet-timeout kills).
 * This gives an honest guard — green iff the supervisor actually contains a real
 * fault — instead of a fixture that may stop faulting once a root cause is fixed. */
/* Crash-supervisor per-file marker JOURNAL (Stage 3c skip-and-continue,
 * parallel-safe). Recovery re-runs are PARALLEL (there are no sequential
 * production runs), so a single overwrite-style marker would race across
 * workers and — worse — go stale during non-extract phases, blaming
 * whatever file was extracted LAST (that mis-quarantined four innocent
 * ms-typescript fixtures, one 15-minute retry at a time). Instead every
 * worker APPENDS one short line per event: "S <rel_path>" when it STARTS
 * work on a file, "D <rel_path>" when it finishes it. A single short
 * append of one line is atomic in practice on every target platform, and
 * the parent discards a torn final line by design. The parent's suspect
 * set after a crash/hang = files with an S but no D — exactly the
 * in-flight set; a file is only quarantined after appearing in the
 * suspect set of TWO CONSECUTIVE failed runs, so a stale or merely
 * unlucky in-flight file is never quarantined alone. The env var is set
 * solely by the supervisor during recovery — a no-op on normal runs. */
static void cbm_index_mark(const char *rel_path, char event) {
    char marker_path[CBM_SZ_4K];
    const char *mf =
        cbm_safe_getenv("CBM_INDEX_MARKER_FILE", marker_path, sizeof(marker_path), NULL);
    if (!mf || !mf[0] || !rel_path || !rel_path[0]) {
        return;
    }
    FILE *f = cbm_fopen(mf, "ab");
    if (f) {
        (void)fprintf(f, "%c %s\n", event, rel_path);
        (void)fclose(f);
    }
}

void cbm_index_mark_start(const char *rel_path) {
    cbm_index_mark(rel_path, 'S');
}

void cbm_index_mark_done(const char *rel_path) {
    cbm_index_mark(rel_path, 'D');
}

/* ── Crash-quarantine set (Stage 3c skip-and-continue) ──────────────────────
 * After a crash the supervisor re-runs the worker single-threaded, passing
 * CBM_INDEX_QUARANTINE_FILE — a newline-delimited list of repo-relative paths
 * that already crashed the indexer and MUST NOT be extracted again. Owned here,
 * next to the other env-driven extract hooks (marker + fault injector), so the
 * single hard guard lives at the one choke point every pass funnels through
 * (cbm_extract_file): whether a pass re-extracts from disk on a cache miss
 * (sequential pass_calls/usages/semantic) or extracts fresh, a quarantined file
 * short-circuits to an empty result and never reaches the parser/crash. The
 * pipeline extract loops separately REPORT the skip as phase="crash" via
 * cbm_index_is_quarantined() so the crasher surfaces in the response skipped[].
 * Loaded once, lazily; read-only after load (safe for the parallel workers,
 * though recovery runs single-threaded). Unset env ⇒ empty set ⇒ cheap no-op. */
static CBMHashTable *g_quarantine_set = NULL;
enum { CBM_QSET_UNINIT = 0, CBM_QSET_INITING = 1, CBM_QSET_INITED = 2 };
static atomic_int g_quarantine_state = CBM_QSET_UNINIT;

static void cbm_quarantine_load(void) {
    char quarantine_path[CBM_SZ_4K];
    const char *qf = cbm_safe_getenv("CBM_INDEX_QUARANTINE_FILE", quarantine_path,
                                     sizeof(quarantine_path), NULL);
    if (!qf || !qf[0]) {
        return; /* normal path: empty set */
    }
    FILE *f = cbm_fopen(qf, "rb");
    if (!f) {
        return;
    }
    CBMHashTable *set = cbm_ht_create(16);
    if (!set) {
        (void)fclose(f);
        return;
    }
    char line[2048];
    while (fgets(line, sizeof(line), f)) {
        size_t len = strlen(line);
        while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r')) {
            line[--len] = '\0';
        }
        if (len == 0) {
            continue;
        }
        /* Line format: "path\tphase" where phase is "crash" or "hang". A bare
         * "path" line (no tab) is tolerated and defaults to phase "crash" for
         * backward compatibility with older quarantine files. */
        char *tab = strchr(line, '\t');
        const char *phase = "crash";
        if (tab) {
            *tab = '\0';
            if (tab[1]) {
                phase = tab + 1;
            }
        }
        if (line[0] == '\0') {
            continue; /* empty path (line began with a tab) — skip */
        }
        /* The table borrows the key + value pointers, so dup both. Intentionally
         * never freed: the set lives for the whole (short-lived worker) process.
         * The value stores the phase so cbm_index_quarantine_phase() can report
         * "crash" vs "hang"; membership (cbm_index_is_quarantined) is value != NULL. */
        char *pval = cbm_strdup(phase);
        if (!pval) {
            continue;
        }
        if (cbm_ht_has(set, line)) {
            /* Duplicate path line: reuse the stored key (the table borrows key
             * pointers, so a fresh copy would leak on replace) and free the
             * value it displaces. */
            free(cbm_ht_set(set, line, (void *)pval));
        } else {
            char *key = cbm_strdup(line);
            if (key) {
                cbm_ht_set(set, key, (void *)pval);
            } else {
                /* Partial failure: don't leak the value copy. */
                free(pval);
            }
        }
    }
    (void)fclose(f);
    g_quarantine_set = set;
}

bool cbm_index_is_quarantined(const char *rel_path) {
    if (!rel_path || !rel_path[0]) {
        return false;
    }
    int state = atomic_load(&g_quarantine_state);
    if (state != CBM_QSET_INITED) {
        /* First caller wins the CAS and loads; racers spin until INITED.
         * Same once-init pattern as cbm_ui_log_init (http_server.c). */
        state = CBM_QSET_UNINIT;
        if (atomic_compare_exchange_strong(&g_quarantine_state, &state, CBM_QSET_INITING)) {
            cbm_quarantine_load();
            atomic_store(&g_quarantine_state, CBM_QSET_INITED);
        } else {
            while (atomic_load(&g_quarantine_state) != CBM_QSET_INITED) {
                cbm_usleep(1000); /* 1ms */
            }
        }
    }
    return g_quarantine_set && cbm_ht_has(g_quarantine_set, rel_path);
}

/* Mark a file whose tree is deeper than CBM_LSP_MAX_TREE_DEPTH as LSP-skipped,
 * and say so in the log. */
static void cbm_lsp_skip_for_depth(CBMFileResult *result, uint32_t depth, const char *rel_path) {
    result->lsp_skipped = true;
    result->lsp_skip_reason = CBM_LSP_SKIP_TREE_DEPTH;
    char depth_text[CBM_SZ_32];
    snprintf(depth_text, sizeof(depth_text), "%u", depth);
    cbm_log_warn("extract.lsp.skipped", "reason", "tree_depth", "depth", depth_text, "path",
                 rel_path ? rel_path : "");
}

const char *cbm_lsp_skip_reason_name(uint8_t reason) {
    switch (reason) {
    case CBM_LSP_SKIP_PARSE_BUDGET:
        return "parse_budget";
    case CBM_LSP_SKIP_FILE_BUDGET:
        return "file_budget";
    case CBM_LSP_SKIP_WALK_BUDGET:
        return "walk_budget";
    case CBM_LSP_SKIP_TEST_SEAM:
        return "test_seam";
    case CBM_LSP_SKIP_TREE_DEPTH:
        return "tree_depth";
    case CBM_LSP_SKIP_EVAL_DEPTH:
        return "eval_depth";
    case CBM_LSP_SKIP_EVAL_MEMO:
        return "eval_memo";
    case CBM_LSP_SKIP_EVAL_SCOPE:
        return "eval_scope";
    default:
        return "unknown";
    }
}

const char *cbm_index_quarantine_phase(const char *rel_path) {
    /* cbm_index_is_quarantined drives the lazy once-load and returns true only
     * when the set is loaded and holds rel_path — so on true, g_quarantine_set is
     * non-NULL and the stored value is the phase string ("crash"/"hang"). */
    if (!cbm_index_is_quarantined(rel_path)) {
        return NULL;
    }
    return (const char *)cbm_ht_get(g_quarantine_set, rel_path);
}

static void cbm_test_fault_inject(const char *rel_path) {
    if (!rel_path || !rel_path[0]) {
        return;
    }
    const char *crash_on = getenv("CBM_TEST_CRASH_ON");
    if (crash_on && crash_on[0] && strstr(rel_path, crash_on)) {
        abort(); /* SIGABRT → WIFSIGNALED → classified as a crash */
    }
    const char *hang_on = getenv("CBM_TEST_HANG_ON");
    if (hang_on && hang_on[0] && strstr(rel_path, hang_on)) {
        for (;;) {
            /* Busy-spin: the supervisor's quiet-timeout kills + reports us. */
        }
    }
    const char *exit_on = getenv("CBM_TEST_EXIT_ON");
    if (exit_on && exit_on[0] && strstr(rel_path, exit_on)) {
        exit(1); /* Nonzero exit code → CBM_PROC_EXIT_NONZERO → classified as "error" */
    }
}

static CBMFileResult *cbm_extract_file_impl(const char *source, int source_len,
                                            CBMLanguage language, const char *project,
                                            const char *rel_path, int64_t timeout_micros,
                                            const char **extra_defines, const char **include_paths,
                                            const CBMExtractOptions *options);

/* Best-effort parse-coverage collection (#963). Walks only the has_error paths
 * of the tree and records the 1-based line ranges of the TOP-MOST ERROR/MISSING
 * nodes (does not descend into an error subtree — one range per failed region).
 * Bounded by CBM_MAX_ERROR_REGIONS so pathological input can't blow up the
 * output. The ranges mark where constructs were dropped; they are a detection
 * aid, never a completeness proof.
 *
 * `dropped` counts the ranges the cap threw away, so a clipped list cannot read
 * as a complete one: cbm_error_ranges_str turns a non-zero count into a
 * trailing "+<N>" marker. The preprocessed-parse refinement splits one
 * whole-file range into many small ones, which pushes real files into a cap
 * that used to be unreachable (upstream measured cli.c and test_cli.c landing
 * on exactly 64), so the clip is live behaviour and the cap moves to 256. */
#define CBM_MAX_ERROR_REGIONS 256
typedef struct {
    uint32_t starts[CBM_MAX_ERROR_REGIONS];
    uint32_t ends[CBM_MAX_ERROR_REGIONS];
    int count;
    int dropped;
} cbm_error_regions_t;

static void cbm_error_regions_push(cbm_error_regions_t *acc, TSNode n) {
    TSPoint start = ts_node_start_point(n);
    TSPoint end = ts_node_end_point(n);
    uint32_t start_line = start.row + 1;
    uint32_t end_line = end.row + 1;

    /* A node that ends at column 0 stopped right after the previous line's
     * newline, so it holds no text on the row it points at. Counting that row
     * named a line past the end of the file whenever the region ran to EOF
     * (upstream: a 326-line PowerShell script reported "245-327"). */
    if (end.column == 0 && end.row > start.row) {
        end_line = end.row;
    }

    /* One line can carry several error nodes; repeating the same range says
     * nothing new. Only an EXACT repeat of the range just pushed is dropped —
     * never a merely overlapping one. Each range is judged separately later by
     * cbm_region_uncovered_gaps, and merging 3-3 into 2-3 would hand the wider
     * range's covering definition to an error it does not explain, making a
     * real failure vanish (the Perl #1838 malformed fixture has exactly that
     * 2-3 / 3-3 shape upstream). Runs BEFORE the cap check, so a repeat is never
     * counted as a range the cap threw away. */
    if (acc->count > 0 && start_line == acc->starts[acc->count - 1] &&
        end_line == acc->ends[acc->count - 1]) {
        return;
    }

    if (acc->count >= CBM_MAX_ERROR_REGIONS) {
        acc->dropped++;
        return;
    }
    acc->starts[acc->count] = start_line;
    acc->ends[acc->count] = end_line;
    acc->count++;
}

/* A file that does not end with a newline leaves the grammar's mandatory line
 * terminator MISSING. That node is ZERO-WIDTH and sits at EOF.
 *
 * It is not a miss. The parser consumed no source for it — start_byte ==
 * end_byte — so by construction nothing was dropped: no construct can live in a
 * zero-byte span, and every real instruction above it parsed normally. This is a
 * property of the grammar's terminator rule, not of the file.
 *
 * Flagging it made the verdict arbitrary. Grammars whose terminator token is
 * VISIBLE (dockerfile, tcl, fish, gomod, hyprlang) reported parse_partial for a
 * missing final newline; grammars whose terminator is HIDDEN (ini, fsharp,
 * beancount, requirements, gitignore, sshconfig, kconfig) reported nothing for
 * exactly the same omission, because a hidden node is invisible to
 * ts_node_child(). Whether a user was told their file was partially parsed
 * depended on a grammar-authoring accident.
 *
 * The cost is not cosmetic: a phantom parse_partial writes a
 * "<project>::missed" shadow row into the project's own database.
 *
 * Deliberately narrow — ZERO-WIDTH AT EOF ONLY. A MISSING or ERROR node with
 * WIDTH still counts even at EOF (a Makefile whose last recipe line is
 * unterminated really does lose the recipe), and anything before EOF is
 * untouched.
 *
 * #1746: trailing blanks are extras owned by no node, so the Dockerfile grammar
 * parks that zero-width missing newline BEFORE a trailing blank run rather than
 * at raw EOF (`ENTRYPOINT ["a"] ` + EOF sits one byte short of source_len).
 * Treat "at EOF" as EOF modulo a trailing run of blanks — every blank except
 * newline, deliberately not a hand-picked subset, because a terminated final
 * line produces no MISSING terminator at all. The widening applies only when the
 * missing token is itself a newline; the exact-EOF rule above stays as broad as
 * it was. */
static bool cbm_is_blank_not_newline(char c) {
    return c == ' ' || c == '\t' || c == '\v' || c == '\f' || c == '\r';
}

static bool cbm_is_eof_terminator_miss(TSNode n, const char *source, int source_len) {
    if (!ts_node_is_missing(n) || source_len < 0) {
        return false;
    }
    uint32_t start = ts_node_start_byte(n);
    uint32_t end = ts_node_end_byte(n);
    if (start != end || end > (uint32_t)source_len) {
        return false;
    }
    if (end == (uint32_t)source_len) {
        return true;
    }
    if (!source || strcmp(ts_node_type(n), "\n") != 0) {
        return false;
    }
    for (uint32_t i = end; i < (uint32_t)source_len; i++) {
        if (!cbm_is_blank_not_newline(source[i])) {
            return false;
        }
    }
    return true;
}

/* Walks to the end even after the cap is full, so `dropped` is the real number
 * of ranges lost rather than a lower bound. Cheap: the walk never descends into
 * an ERROR subtree, so it only visits the spine of nodes containing an error.
 *
 * Visits, in source order, every ERROR or MISSING node that is top-most in its
 * chain. The descent follows the nesting of the construct that failed — every
 * ancestor of the failing node carries ts_node_has_error — so the recursive
 * child-index walk this replaced used one stack frame per nesting level of the
 * indexed file, and a deep enough nest ran the worker thread out of stack. The
 * cursor keeps that path on the heap; it stops on exactly the visible children
 * ts_node_child enumerates, in the same order (upstream 4d582ad0). */
template <typename Visit>
static void cbm_walk_error_nodes(TSNode n, const char *source, int source_len, const Visit &visit) {
    TSTreeCursor cursor = ts_tree_cursor_new(n);
    if (!ts_tree_cursor_goto_first_child(&cursor)) {
        ts_tree_cursor_delete(&cursor);
        return;
    }
    int depth = 0; /* 0 while on a direct child of n */
    for (;;) {
        TSNode c = ts_tree_cursor_current_node(&cursor);
        bool descend = false;
        if (ts_node_is_missing(c) || strcmp(ts_node_type(c), "ERROR") == 0) {
            /* An absent final newline only means nothing was dropped. Anything
             * else is the top-most region; do not descend. */
            if (!cbm_is_eof_terminator_miss(c, source, source_len)) {
                visit(c);
            }
        } else if (ts_node_has_error(c)) {
            descend = true;
        }
        if (descend && ts_tree_cursor_goto_first_child(&cursor)) {
            depth++;
            continue;
        }
        bool done = false;
        while (!ts_tree_cursor_goto_next_sibling(&cursor)) {
            if (depth == 0) {
                done = true;
                break;
            }
            (void)ts_tree_cursor_goto_parent(&cursor);
            depth--;
        }
        if (done) {
            break;
        }
    }
    ts_tree_cursor_delete(&cursor);
}

static void cbm_collect_error_regions(TSNode n, cbm_error_regions_t *acc, const char *source,
                                      int source_len) {
    cbm_walk_error_nodes(n, source, source_len,
                         [acc](TSNode c) { cbm_error_regions_push(acc, c); });
}

/* 1-based line count of `src` where every newline starts a new line, so a
 * trailing newline opens an (empty) last line. */
static uint32_t cbm_newline_line_count(const char *src, int src_len) {
    uint32_t n = 1;
    for (int i = 0; i < src_len; i++) {
        if (src[i] == '\n') {
            n++;
        }
    }
    return n;
}

/* ── Preprocessed-parse line map (#963) ───────────────────────────────────
 *
 * The raw parse is preprocessor-blind. When an #ifdef splits a brace it sees
 * both branches at once, the braces do not balance, and the ERROR node swallows
 * the whole construct — at file scope the whole FILE. The second parse, on
 * preprocessed source, does not have that problem: the preprocessor already
 * picked one branch. So build one byte per ORIGINAL line and cut the raw
 * ranges down to the lines the second parse cannot vouch for. Lines in the
 * branch the preprocessor threw away never appear in the second parse, so they
 * stay flagged — they really are missing from the graph.
 *
 * CBM_LINE_PP_PARSED — the preprocessed parse covered this original line and
 *                      found no error on it.
 * CBM_LINE_NO_CODE   — blank, comment-only, or a preprocessor directive. A
 *                      reported range never begins or ends on one. Directives
 *                      are here because the preprocessor CONSUMES them, so the
 *                      second parse can never vouch for one; the known cost is
 *                      that a #define the raw parse really dropped no longer
 *                      shows up on its own. */
enum : uint8_t { CBM_LINE_PP_PARSED = 1u, CBM_LINE_NO_CODE = 2u };

static bool cbm_is_directive_line(const char *line, int len) {
    int i = 0;
    while (i < len && (line[i] == ' ' || line[i] == '\t')) {
        i++;
    }
    return i < len && line[i] == '#';
}

/* True when the line ends with a backslash continuation. */
static bool cbm_line_continues(const char *line, int len) {
    int end = len;
    while (end > 0 && (line[end - 1] == ' ' || line[end - 1] == '\t' || line[end - 1] == '\r')) {
        end--;
    }
    return end > 0 && line[end - 1] == '\\';
}

/* Set CBM_LINE_NO_CODE on every line of `src` that holds no construct. One
 * pass; carries block-comment and directive-continuation state across lines. */
static void cbm_mark_no_code_lines(const char *src, int src_len, uint8_t *map,
                                   uint32_t line_count) {
    bool in_block = false;
    bool in_directive = false;
    uint32_t line = 1;
    int i = 0;
    while (i <= src_len && line <= line_count) {
        int end = i;
        while (end < src_len && src[end] != '\n') {
            end++;
        }
        bool has_code = false;
        bool line_starts_in_block = in_block;
        for (int j = i; j < end; j++) {
            if (in_block) {
                if (src[j] == '*' && j + 1 < end && src[j + 1] == '/') {
                    in_block = false;
                    j++;
                }
                continue;
            }
            if (src[j] == '/' && j + 1 < end && src[j + 1] == '*') {
                in_block = true;
                j++;
                continue;
            }
            if (src[j] == '/' && j + 1 < end && src[j + 1] == '/') {
                break; /* rest of the line is a comment */
            }
            if (src[j] == '"' || src[j] == '\'') {
                /* A literal is code, and a slash-star comment marker inside it must
                 * not open a block: skip to the closing quote on this line. */
                char quote = src[j];
                for (j++; j < end && src[j] != quote; j++) {
                    if (src[j] == '\\' && j + 1 < end) {
                        j++;
                    }
                }
                has_code = true;
                continue;
            }
            if (src[j] != ' ' && src[j] != '\t' && src[j] != '\r') {
                has_code = true;
            }
        }
        bool directive =
            !line_starts_in_block && (in_directive || cbm_is_directive_line(src + i, end - i));
        if (!has_code || directive) {
            map[line] |= CBM_LINE_NO_CODE;
        }
        in_directive = directive && cbm_line_continues(src + i, end - i);
        line++;
        i = end + 1;
    }
}

/* Build the original-line map from the preprocessed parse. Returns NULL when
 * the expanded parse is itself a total loss (root is ERROR — it vouches for
 * nothing) or on allocation failure; the caller then keeps the raw ranges, so
 * OOM only costs precision, never correctness. The map lives in `a` so it
 * outlives the expanded source and its tree. */
static uint8_t *cbm_build_pp_line_map(CBMArena *a, const char *source, int source_len,
                                      const CBMPreprocessedSource *pp, TSNode pp_root,
                                      const char *expanded, int expanded_len, uint32_t *out_lines) {
    *out_lines = 0;
    if (!pp || !pp->original_line_by_expanded_line || !pp->belongs_to_main_file ||
        pp->expanded_line_count <= 0 || strcmp(ts_node_type(pp_root), "ERROR") == 0) {
        return nullptr;
    }
    uint32_t orig_lines = cbm_newline_line_count(source, source_len);
    auto *map = (uint8_t *)cbm_arena_alloc(a, (size_t)orig_lines + 2);
    int exp_lines = pp->expanded_line_count;
    auto *bad_rows = (uint8_t *)calloc((size_t)exp_lines + 2, 1);
    if (!map || !bad_rows) {
        free(bad_rows);
        return nullptr;
    }
    memset(map, 0, (size_t)orig_lines + 2);
    cbm_mark_no_code_lines(source, source_len, map, orig_lines);
    /* Mark the EXPANDED rows that sit under an ERROR/MISSING node of the
     * preprocessed tree. Not the region collector: its cap would stop marking. */
    cbm_walk_error_nodes(pp_root, expanded, expanded_len, [bad_rows, exp_lines](TSNode c) {
        uint32_t s = ts_node_start_point(c).row + 1;
        uint32_t e = ts_node_end_point(c).row + 1;
        for (uint32_t r = s; r <= e && r <= (uint32_t)exp_lines; r++) {
            bad_rows[r] = 1;
        }
    });
    /* An expanded line only vouches for its original line when it HAS text:
     * the preprocessor emits a blank line where it dropped a branch, and a blank
     * line proves nothing about the code that used to be there. */
    uint32_t eline = 1;
    bool eline_has_text = false;
    for (int ci = 0; ci <= expanded_len; ci++) {
        if (ci < expanded_len && expanded[ci] != '\n') {
            char ch = expanded[ci];
            if (ch != ' ' && ch != '\t' && ch != '\r') {
                eline_has_text = true;
            }
            continue;
        }
        if (eline_has_text && (int)eline <= exp_lines && !bad_rows[eline] &&
            pp->belongs_to_main_file[eline]) {
            uint32_t orig = pp->original_line_by_expanded_line[eline];
            if (orig >= 1 && orig <= orig_lines) {
                map[orig] |= CBM_LINE_PP_PARSED;
            }
        }
        eline++;
        eline_has_text = false;
    }
    free(bad_rows);
    *out_lines = orig_lines;
    return map;
}

/* Recovery subtraction (#963): tree-sitter error recovery plus the
 * ERROR-descending def walker often still extract constructs INSIDE a failed
 * region (verified: a function in an #ifdef-split ERROR region and even a
 * `def broken(:` both came back as defs). The lines a definition that STARTS
 * inside the region covers are therefore in the graph, and only the lines no
 * definition covers can honestly be called missed. Container defs
 * (Module/Package) are ignored: a file-spanning Module node is not evidence
 * the region's constructs survived.
 *
 * This used to be all-or-nothing — a region stayed flagged whole unless every
 * line was covered. Upstream's kernel probe: one ERROR node that swallowed the
 * second half of kernel/sched/core.c survived because of the comment and macro
 * lines between its 286 extracted functions, and the coverage report said 68 %
 * of the scheduler was unindexed. Now the uncovered gaps are reported instead,
 * and a gap holding only blank, comment or preprocessor lines is not a miss at
 * all. */
static uint32_t *cbm_line_offsets(const char *src, int src_len, uint32_t *out_lines) {
    uint32_t lines = 1;
    for (int i = 0; i < src_len; i++) {
        if (src[i] == '\n') {
            lines++;
        }
    }
    auto *offs = (uint32_t *)malloc((size_t)(lines + 1) * sizeof(uint32_t));
    if (!offs) {
        *out_lines = 0;
        return NULL;
    }
    uint32_t n = 0;
    offs[n++] = 0;
    for (int i = 0; i < src_len && n < lines; i++) {
        if (src[i] == '\n') {
            offs[n++] = (uint32_t)i + 1;
        }
    }
    offs[n] = (uint32_t)src_len;
    *out_lines = n;
    return offs;
}

/* How a language comments and quotes, for the residual-coverage line checks. */
typedef struct {
    bool block;            /* C-style block comments exist */
    bool hash;             /* `#` starts a line comment */
    bool raw_cpp;          /* C++ raw strings R"delim( ... )delim" */
    bool hash_directive;   /* `#` starts a preprocessor directive */
    bool multiline_quotes; /* a "..." literal may span lines */
    bool verbatim_at;      /* C# verbatim strings @"..." (may span lines) */
} cbm_comment_syntax_t;

static cbm_comment_syntax_t cbm_comment_syntax(CBMLanguage lang) {
    cbm_comment_syntax_t syn = {true, false, false, false, false, false};
    switch (lang) {
    /* `#` comments and no block comments: tracking C-style openers there
     * would let a docstring or string holding one hide real code. */
    case CBM_LANG_PYTHON:
    case CBM_LANG_RUBY:
    case CBM_LANG_BASH:
    case CBM_LANG_ZSH:
    case CBM_LANG_FISH:
    case CBM_LANG_ELIXIR:
    case CBM_LANG_PERL:
    case CBM_LANG_R:
    case CBM_LANG_YAML:
    case CBM_LANG_TOML:
    case CBM_LANG_DOCKERFILE:
    case CBM_LANG_JULIA:
    case CBM_LANG_MAKEFILE:
    case CBM_LANG_CMAKE:
    case CBM_LANG_MESON:
    case CBM_LANG_INI:
    case CBM_LANG_GDSCRIPT:
    case CBM_LANG_POWERSHELL:
    case CBM_LANG_NIM:
    case CBM_LANG_AWK:
    case CBM_LANG_TCL:
    case CBM_LANG_CRYSTAL:
    case CBM_LANG_STARLARK:
    case CBM_LANG_DOTENV:
    case CBM_LANG_PROPERTIES:
    case CBM_LANG_SSHCONFIG:
    case CBM_LANG_REQUIREMENTS:
    case CBM_LANG_GN:
    case CBM_LANG_KCONFIG:
    case CBM_LANG_BITBAKE:
    case CBM_LANG_PUPPET:
    case CBM_LANG_PO:
    case CBM_LANG_GITATTRIBUTES:
    case CBM_LANG_GITIGNORE:
    case CBM_LANG_K8S:
    case CBM_LANG_KUSTOMIZE:
    case CBM_LANG_MOJO:
        syn.block = false;
        syn.hash = true;
        break;
    case CBM_LANG_PHP:
    case CBM_LANG_HCL:
    case CBM_LANG_NIX:
        syn.hash = true;
        syn.multiline_quotes = true;
        break;
    case CBM_LANG_RUST:
        syn.multiline_quotes = true;
        break;
    case CBM_LANG_CPP:
    case CBM_LANG_CUDA:
        syn.raw_cpp = true;
        syn.hash_directive = true;
        break;
    case CBM_LANG_C:
    case CBM_LANG_OBJC:
    case CBM_LANG_HLSL:
    case CBM_LANG_GLSL:
    case CBM_LANG_ISPC:
    case CBM_LANG_SLANG:
        syn.hash_directive = true;
        break;
    case CBM_LANG_CSHARP:
        syn.hash_directive = true;
        syn.verbatim_at = true;
        break;
    default:
        break;
    }
    return syn;
}

/* Per line: 1 when the line STARTS inside a block comment. One lexer pass
 * that skips literals and line comments, so a comment opener inside a
 * string does not open a comment. Literals that may span lines keep their
 * state across the newline: backslash-continued strings, "..." where the
 * language allows it (Rust, PHP, Nix, HCL), C++ raw strings, C# verbatim
 * strings, Rust raw strings (r#"..."#), backtick strings (Go, JS/TS
 * templates) and triple-quoted strings (Kotlin, Swift, Java, Scala, Dart). A plain quote
 * still ends at the end of its line, so an unclosed `'a` lifetime cannot
 * swallow the file. In a language without block comments every line starts
 * outside one. NULL on OOM. */
static uint8_t *cbm_line_comment_state(const char *src, int src_len, uint32_t nlines,
                                       cbm_comment_syntax_t syn) {
    auto *starts_in_comment = (uint8_t *)calloc((size_t)nlines + 2, 1);
    if (!starts_in_comment || !syn.block) {
        return starts_in_comment;
    }
    enum { LX_CODE, LX_BLOCK, LX_STRING, LX_LINE, LX_RAW, LX_BACKTICK, LX_TRIPLE } state = LX_CODE;
    enum { RAW_DELIM_MAX = 16 };
    char quote = 0;
    char raw_close[RAW_DELIM_MAX + 3]; /* `)delim"` or `"###` */
    size_t raw_close_len = 0;
    uint32_t line = 1;
    for (int i = 0; i < src_len; i++) {
        char c = src[i];
        char next = i + 1 < src_len ? src[i + 1] : '\0';
        if (c == '\n') {
            /* A plain quote ends at the end of its line unless the language
             * lets "..." span lines; `'` always does (a Rust lifetime `'a`
             * has no closing quote). */
            bool string_spans = state == LX_STRING && syn.multiline_quotes && quote == '"';
            if ((state == LX_STRING && !string_spans) || state == LX_LINE) {
                state = LX_CODE;
            }
            line++;
            if (line <= nlines) {
                starts_in_comment[line] = state == LX_BLOCK ? 1 : 0;
            }
            continue;
        }
        switch (state) {
        case LX_CODE: {
            bool ident_before = i > 0 && (isalnum((unsigned char)src[i - 1]) || src[i - 1] == '_');
            if (c == '/' && next == '*') {
                state = LX_BLOCK;
                i++;
            } else if ((c == '/' && next == '/') || (c == '#' && syn.hash)) {
                state = LX_LINE;
            } else if (syn.raw_cpp && c == 'R' && next == '"') {
                /* R"delim( ... )delim" — the delimiter is at most 16 chars. */
                int j = i + 2;
                size_t d = 0;
                while (j < src_len && src[j] != '(' && d < RAW_DELIM_MAX && src[j] != '\n') {
                    raw_close[1 + d++] = src[j++];
                }
                if (j < src_len && src[j] == '(') {
                    raw_close[0] = ')';
                    raw_close[1 + d] = '"';
                    raw_close_len = d + 2;
                    state = LX_RAW;
                    i = j;
                }
            } else if (c == 'r' && !ident_before && (next == '#' || next == '"')) {
                /* Rust raw string: r"..." or r#"..."# with any number of #. */
                int j = i + 1;
                size_t hashes = 0;
                while (j < src_len && src[j] == '#' && hashes < RAW_DELIM_MAX) {
                    hashes++;
                    j++;
                }
                if (j < src_len && src[j] == '"') {
                    raw_close[0] = '"';
                    for (size_t h = 0; h < hashes; h++) {
                        raw_close[1 + h] = '#';
                    }
                    raw_close_len = hashes + 1;
                    state = LX_RAW;
                    i = j;
                }
            } else if (syn.verbatim_at && c == '@' && next == '"') {
                /* C# @"..." ends at the first quote (a doubled "" closes
                 * and reopens, which lands in the same place). */
                raw_close[0] = '"';
                raw_close_len = 1;
                state = LX_RAW;
                i++;
            } else if (c == '`') {
                state = LX_BACKTICK;
            } else if (c == '"' && next == '"' && i + 2 < src_len && src[i + 2] == '"') {
                state = LX_TRIPLE;
                i += 2;
            } else if (c == '"' || c == '\'') {
                state = LX_STRING;
                quote = c;
            }
            break;
        }
        case LX_BLOCK:
            if (c == '*' && next == '/') {
                state = LX_CODE;
                i++;
            }
            break;
        case LX_STRING:
            if (c == '\\' && next == '\n') {
                /* A backslash-newline continues the literal on the next line. */
                i++;
                line++;
                if (line <= nlines) {
                    starts_in_comment[line] = 0;
                }
            } else if (c == '\\') {
                i++;
            } else if (c == quote) {
                state = LX_CODE;
            }
            break;
        case LX_RAW:
            if ((size_t)(src_len - i) >= raw_close_len &&
                memcmp(src + i, raw_close, raw_close_len) == 0) {
                i += (int)raw_close_len - 1;
                state = LX_CODE;
            }
            break;
        case LX_BACKTICK:
            if (c == '\\' && next != '\n') {
                i++;
            } else if (c == '`') {
                state = LX_CODE;
            }
            break;
        case LX_TRIPLE:
            if (c == '"' && next == '"' && i + 2 < src_len && src[i + 2] == '"') {
                state = LX_CODE;
                i += 2;
            }
            break;
        case LX_LINE:
            break;
        }
    }
    return starts_in_comment;
}

/* What the residual-coverage line checks read about one file. */
typedef struct {
    const char *src;
    const uint32_t *offs;      /* line starts; NULL on OOM */
    const uint8_t *in_comment; /* per line; NULL on OOM */
    uint32_t nlines;
    bool hash_inert; /* a `#` line is a comment or a directive */
} cbm_line_ctx_t;

/* A 1-based line that holds nothing a reader would call missed code: blank,
 * inside a block comment, a comment line, or — where `#` starts a comment or
 * a preprocessor directive, not a CSS `#id` selector — a `#` line (the
 * import pass owns #include; #if/#endif carry no construct of their own).
 * Block-comment state comes from cbm_line_comment_state, so a statement that
 * starts with a dereference (`*p = 5;`, `* p = 5;`) is code, and a ` * text`
 * continuation line is not. Without line offsets (OOM) every line counts as
 * inert, which reports less, never a false gap; without the comment state
 * (OOM) a leading `*` is read as a continuation, the same direction. */
static bool cbm_line_is_inert(const cbm_line_ctx_t *lc, uint32_t line) {
    if (!lc->src || !lc->offs || line == 0 || line > lc->nlines) {
        return true;
    }
    const char *p = lc->src + lc->offs[line - 1];
    const char *end = lc->src + lc->offs[line];
    if (lc->in_comment && lc->in_comment[line]) {
        const char *close = NULL;
        for (const char *q = p; q + 1 < end; q++) {
            if (q[0] == '*' && q[1] == '/') {
                close = q;
                break;
            }
        }
        if (!close) {
            return true; /* the whole line is comment */
        }
        p = close + 2; /* code may follow the comment's end */
    }
    for (;;) {
        while (p < end && (*p == ' ' || *p == '\t' || *p == '\r')) {
            p++;
        }
        if (p >= end || *p == '\n' || (p[0] == '/' && p + 1 < end && p[1] == '/')) {
            return true;
        }
        if (!(p[0] == '/' && p + 1 < end && p[1] == '*')) {
            break;
        }
        /* A block comment opening the line: what follows its same-line end
         * decides, so a statement after a closed note comment is code. */
        const char *q = p + 2;
        while (q + 1 < end && !(q[0] == '*' && q[1] == '/')) {
            q++;
        }
        if (q + 1 >= end) {
            return true; /* the comment runs past this line */
        }
        p = q + 2;
    }
    if (p[0] == '*' && !lc->in_comment) {
        return true;
    }
    return p[0] == '#' && lc->hash_inert;
}

static void cbm_regions_emit_gap(cbm_error_regions_t *out, uint32_t gs, uint32_t ge,
                                 const cbm_line_ctx_t *lc) {
    bool live = false;
    for (uint32_t l = gs; l <= ge && !live; l++) {
        live = !cbm_line_is_inert(lc, l);
    }
    if (!live) {
        return;
    }
    if (out->count < CBM_MAX_ERROR_REGIONS) {
        out->starts[out->count] = gs;
        out->ends[out->count] = ge;
        out->count++;
    } else {
        out->dropped++;
    }
}

/* Replace [rs, re] by the sub-ranges no in-region definition covers. */
static void cbm_region_uncovered_gaps(uint32_t rs, uint32_t re, const CBMDefArray *defs,
                                      const cbm_line_ctx_t *lc, cbm_error_regions_t *out) {
    enum { MAX_COVER_DEFS = 1024 };
    uint32_t starts[MAX_COVER_DEFS];
    uint32_t ends[MAX_COVER_DEFS];
    int n = 0;
    for (int i = 0; i < defs->count && n < MAX_COVER_DEFS; i++) {
        const CBMDefinition *d = &defs->items[i];
        if (!d->label || strcmp(d->label, "Module") == 0 || strcmp(d->label, "Package") == 0) {
            continue;
        }
        if (d->start_line < rs || d->start_line > re) {
            continue; /* recovery evidence must originate inside the region */
        }
        /* A one-line definition salvaged from inside an error region is the
         * walker's guess at broken text (`def x(:` comes back as a def, a
         * mis-parsed `static _Thread_local int x` as a Variable named `int`);
         * only a construct whose body spans lines proves it was understood.
         * Conservative: real one-line variables and macros inside a failed
         * region keep their line flagged. */
        if (d->end_line <= d->start_line) {
            continue;
        }
        starts[n] = d->start_line;
        ends[n] = d->end_line;
        n++;
    }
    if (n == 0) {
        cbm_regions_emit_gap(out, rs, re, lc);
        return;
    }
    /* Insertion-sort by start, then sweep and emit the gaps in [rs, re]. */
    for (int i = 1; i < n; i++) {
        uint32_t s = starts[i];
        uint32_t e = ends[i];
        int j = i - 1;
        while (j >= 0 && starts[j] > s) {
            starts[j + 1] = starts[j];
            ends[j + 1] = ends[j];
            j--;
        }
        starts[j + 1] = s;
        ends[j + 1] = e;
    }
    uint32_t cursor = rs;
    for (int i = 0; i < n; i++) {
        if (starts[i] > cursor) {
            cbm_regions_emit_gap(out, cursor, starts[i] - 1, lc);
        }
        if (ends[i] + 1 > cursor) {
            cursor = ends[i] + 1;
        }
    }
    if (cursor <= re) {
        cbm_regions_emit_gap(out, cursor, re, lc);
    }
}

/* #961: true when 1-based `line` of `src` contains `name` (used to verify a
 * def recovered from EXPANDED source really lives on that ORIGINAL line —
 * rejects header-inlined defs whose physical expanded lines alias unrelated
 * raw lines when compile_commands include paths are present). */
static bool cbm_line_contains(const char *src, int src_len, uint32_t line, const char *name) {
    if (!src || !name || !name[0] || line == 0) {
        return false;
    }
    uint32_t cur = 1;
    int i = 0;
    while (i < src_len && cur < line) {
        if (src[i] == '\n') {
            cur++;
        }
        i++;
    }
    if (cur != line) {
        return false;
    }
    int end = i;
    while (end < src_len && src[end] != '\n') {
        end++;
    }
    size_t nlen = strlen(name);
    for (int j = i; j + (int)nlen <= end; j++) {
        if (strncmp(src + j, name, nlen) == 0) {
            return true;
        }
    }
    return false;
}

static bool cbm_identifier_char(char c) {
    return isalnum((unsigned char)c) || c == '_';
}

/* True when a definition's head shows its name in the ORIGINAL text: on its
 * first line, or, FORK, on a later line of its span when it starts with a
 * `template <...>` of its own (a templated definition starts there here; the
 * callers check the definition syntax around the name). */
static bool cbm_def_head_contains(const char *src, int src_len, const CBMDefinition *d) {
    if (cbm_line_contains(src, src_len, d->start_line, d->name)) {
        return true;
    }
    if (!src || !d->name || d->start_line == 0) {
        return false;
    }
    int i = 0;
    for (uint32_t line = 1; i < src_len && line < d->start_line; i++) {
        line += src[i] == '\n';
    }
    while (i < src_len && (src[i] == ' ' || src[i] == '\t')) {
        i++;
    }
    const int keyword = (int)sizeof("template") - 1;
    if (i + keyword >= src_len || strncmp(src + i, "template", keyword) != 0 ||
        cbm_identifier_char(src[i + keyword])) {
        return false;
    }
    for (uint32_t line = d->start_line + 1; line <= d->end_line; line++) {
        if (cbm_line_contains(src, src_len, line, d->name)) {
            return true;
        }
    }
    return false;
}

/* Verify that the mapped original span contains callable-definition syntax,
 * not merely the name at a macro invocation or call site. */
static bool cbm_span_contains_callable_def(const char *src, int src_len, uint32_t start_line,
                                           uint32_t end_line, const char *name) {
    if (!src || src_len <= 0 || !name || !name[0] || start_line == 0 || end_line < start_line) {
        return false;
    }
    int span_start = 0;
    uint32_t line = 1;
    while (span_start < src_len && line < start_line) {
        if (src[span_start++] == '\n') {
            line++;
        }
    }
    if (line != start_line) {
        return false;
    }
    int span_end = span_start;
    while (span_end < src_len && line <= end_line) {
        if (src[span_end++] == '\n') {
            line++;
        }
    }
    size_t name_len = strlen(name);
    for (int pos = span_start; pos + (int)name_len <= span_end; pos++) {
        if (strncmp(src + pos, name, name_len) != 0 ||
            (pos > 0 && cbm_identifier_char(src[pos - 1])) ||
            (pos + (int)name_len < src_len && cbm_identifier_char(src[pos + name_len]))) {
            continue;
        }
        int before = pos;
        while (before > span_start && isspace((unsigned char)src[before - 1])) {
            before--;
        }
        if (before > span_start && strchr("(,=!?[.", src[before - 1])) {
            continue;
        }
        int open = pos + (int)name_len;
        while (open < span_end && isspace((unsigned char)src[open])) {
            open++;
        }
        if (open >= span_end || src[open] != '(') {
            continue;
        }
        int depth = 0;
        int close = -1;
        for (int i = open; i < span_end; i++) {
            if (src[i] == '(') {
                depth++;
            } else if (src[i] == ')' && --depth == 0) {
                close = i;
                break;
            }
        }
        if (close < 0) {
            continue;
        }
        for (int i = close + 1; i < span_end; i++) {
            if (src[i] == '{') {
                return true;
            }
            if (src[i] == ';') {
                break;
            }
        }
    }
    return false;
}

/* #1989: type-def counterpart of cbm_span_contains_callable_def. A rescued
 * class/struct/enum definition has its name followed by a base clause (':') or
 * a body ('{'), not a parameter list, so the callable validator would reject
 * every type def pulled from the expanded tree. */
static bool cbm_span_contains_type_def(const char *src, int src_len, uint32_t start_line,
                                       uint32_t end_line, const char *name) {
    if (!src || src_len <= 0 || !name || !name[0] || start_line == 0 || end_line < start_line) {
        return false;
    }
    int span_start = 0;
    uint32_t line = 1;
    while (span_start < src_len && line < start_line) {
        if (src[span_start++] == '\n') {
            line++;
        }
    }
    if (line != start_line) {
        return false;
    }
    int span_end = span_start;
    while (span_end < src_len && line <= end_line) {
        if (src[span_end++] == '\n') {
            line++;
        }
    }
    size_t name_len = strlen(name);
    for (int pos = span_start; pos + (int)name_len <= span_end; pos++) {
        if (strncmp(src + pos, name, name_len) != 0 ||
            (pos > 0 && cbm_identifier_char(src[pos - 1])) ||
            (pos + (int)name_len < src_len && cbm_identifier_char(src[pos + name_len]))) {
            continue;
        }
        int open = pos + (int)name_len;
        while (open < span_end && isspace((unsigned char)src[open])) {
            open++;
        }
        // Base clause (": public B"), body ("{"), or template args ("<...").
        if (open < span_end && (src[open] == ':' || src[open] == '{' || src[open] == '<')) {
            return true;
        }
    }
    return false;
}

/* #1989: label buckets for the misparse-correction gates. A raw def extracted
 * from a broken `class MOD_API Foo` shape lands under a callable label while
 * the expanded tree yields a proper type label for the same name. */
static bool cbm_def_label_is_type(const char *label) {
    return label != NULL && (strcmp(label, "Class") == 0 || strcmp(label, "Enum") == 0 ||
                             strcmp(label, "Interface") == 0 || strcmp(label, "Type") == 0 ||
                             strcmp(label, "Struct") == 0 || strcmp(label, "Union") == 0);
}

static bool cbm_def_label_is_callable(const char *label) {
    return label != NULL && (strcmp(label, "Function") == 0 || strcmp(label, "Method") == 0);
}

// Published call locations refer to the original file, even when type resolution
// ran against expanded source. Header-owned and unmapped calls belong elsewhere.
static uint32_t cbm_preprocessed_main_call_line(const CBMPreprocessedSource *pp, uint32_t line,
                                                uint32_t original_lines) {
    if (!pp || !pp->original_line_by_expanded_line || !pp->belongs_to_main_file ||
        pp->expanded_line_count <= 0 || !line || line > (uint32_t)pp->expanded_line_count ||
        !pp->belongs_to_main_file[line]) {
        return 0;
    }
    uint32_t original = pp->original_line_by_expanded_line[line];
    return original && original <= original_lines ? original : 0;
}

static void cbm_remap_preprocessed_calls(CBMFileResult *result, int first_call, int first_resolved,
                                         const CBMPreprocessedSource *pp, const char *source,
                                         int source_len) {
    uint32_t original_lines = 1;
    for (int i = 0; i < source_len; ++i) {
        if (source[i] == '\n') {
            ++original_lines;
        }
    }
    int keep = first_call;
    for (int i = first_call; i < result->calls.count; ++i) {
        CBMCall call = result->calls.items[i];
        uint32_t original =
            cbm_preprocessed_main_call_line(pp, (uint32_t)call.start_line, original_lines);
        if (!original) {
            continue;
        }
        call.start_line = (int)original;
        // source_byte stays in the expanded view for its paired LSP lookup.
        // The line map cannot prove a raw byte offset; never invent one.
        result->calls.items[keep++] = call;
    }
    result->calls.count = keep;
    keep = first_resolved;
    for (int i = first_resolved; i < result->resolved_calls.count; ++i) {
        CBMResolvedCall resolved = result->resolved_calls.items[i];
        if (resolved.binary_operator_line) {
            uint32_t original =
                cbm_preprocessed_main_call_line(pp, resolved.binary_operator_line, original_lines);
            if (!original) {
                // Deferred counts describe syntactic candidates, not resolved
                // records. Keep them conservative instead of guessing a decrement.
                continue;
            }
            resolved.binary_operator_line = original;
        }
        result->resolved_calls.items[keep++] = resolved;
    }
    result->resolved_calls.count = keep;
}

/* Remap an expanded-source definition back to the original input file. Every
 * line in the definition must be attributable to the main file; generated
 * macro bodies, included headers, and ambiguous spans fail closed. */
static bool cbm_remap_preprocessed_def(CBMDefinition *def, const CBMPreprocessedSource *pp) {
    if (!def || !pp || !pp->original_line_by_expanded_line || !pp->belongs_to_main_file ||
        def->start_line == 0 || def->end_line < def->start_line ||
        def->end_line > (uint32_t)pp->expanded_line_count) {
        return false;
    }

    uint32_t original_start = pp->original_line_by_expanded_line[def->start_line];
    uint32_t original_end = pp->original_line_by_expanded_line[def->end_line];
    if (!original_start || !original_end || original_end < original_start) {
        return false;
    }
    for (uint32_t line = def->start_line; line <= def->end_line; line++) {
        if (!pp->belongs_to_main_file[line] || !pp->original_line_by_expanded_line[line]) {
            return false;
        }
    }

    def->start_line = original_start;
    def->end_line = original_end;
    def->lines = (int)(original_end - original_start + 1);
    return true;
}

/* FORK: upstream marks a signature-suffixed C++ overload QN with qn_sig_off;
 * here preserve_cpp_overloads spells it `...@overload_<n>`. */
static bool cbm_qn_has_overload_suffix(const CBMDefinition *d) {
    return d->qualified_name && strstr(d->qualified_name, "@overload_") != NULL;
}

/* ── One definition, two parses: which copy the rescue keeps ──────────────
 *
 * The #961/#1989 rescue re-extracts definitions from the preprocessed parse to
 * recover what the raw parse LOST. When an expanded def d and a raw def r sit
 * at the same site (same label, name and start line, cbm_raw_def_same_site)
 * but carry different QNs, the two parses scoped ONE definition differently,
 * and adopting d minted a second node for it. One decision, in the rescue:
 *
 *   - By default the RAW copy wins and d is not adopted. The expanded parse is
 *     no better judge of scope: it nests utilcode.h's classes inside
 *     CUnorderedArrayWithAllocator, puts rapidjson reader.h's StackStream and
 *     NumberStream specializations at file scope instead of inside
 *     GenericReader, and picks one of the `namespace SVR` / `namespace WKS`
 *     branches of coreclr gc's #ifdef. What the expanded pass gave d's QN
 *     (call and usage scopes, resolved targets, members only it saw) moves to
 *     r's QN (cbm_requalify_result).
 *   - EXCEPT when r's enclosing scope exists only because of a raw ERROR
 *     region the expanded parse resolved (cbm_misnested_raw_twin). A
 *     macro-generated body (`struct s { mixed_members };`, the kernel's
 *     lib/tests/randstruct_kunit.c) keeps the raw field list from closing, and
 *     every later struct of the file nests inside it; the expanded parse gets
 *     them flat. Then d REPLACES r, and whatever carried r's QN or sat under it
 *     (Fields, nested definitions, call/usage scopes, resolved member
 *     references) moves to d's QN (cbm_requalify_result). Every condition is
 *     required:
 *       - d lies in a raw ERROR region;
 *       - r's QN is d's scope plus at least one more segment: the raw parse
 *         nested the definition DEEPER under the same outer scope;
 *       - r's immediate raw parent p is a raw type definition whose span holds
 *         r, and the expanded parse has p too (same label, name and start
 *         line) but closes it BEFORE d starts;
 *       - a raw ERROR region lies between p's opening and d: the raw parse
 *         lost p's closing brace there;
 *       - the original text closes p's braces on exactly the line where the
 *         expanded parse closes p (comments, literals and directive lines
 *         skipped): the source itself ends p there, so no expanded error
 *         closed p early (a local expanded error, such as an attribute macro
 *         the expanded pass does not know, leaves that intact).
 *     A real nested type keeps its nesting: the expanded parse still holds it
 *     inside p, so r is not replaced, and r's own QN follows p's move. */
/* Per expanded def of the rescue: CBM_PP_DEF_UNMAPPED, CBM_PP_DEF_NO_TWIN, or
 * the index of the raw def it replaces. */
enum { CBM_PP_DEF_UNMAPPED = -2, CBM_PP_DEF_NO_TWIN = -1 };

typedef struct {
    const CBMDefinition *defs; /* raw defs [0, raw_count) */
    int raw_count;
    const CBMDefinition *exp; /* FORK: expanded defs live in their own set */
    int exp_count;
    const int *pp_state;                 /* one per expanded def */
    const cbm_error_regions_t *raw_regs; /* original lines */
    const char *source;                  /* the original file */
    int source_len;
} cbm_twin_ctx_t;

/* The losing copy's QN and the winner's. raw_wins: the expanded copy lost (the
 * default); otherwise a mis-nested raw twin lost to its flat expanded copy. */
typedef struct {
    const char *from;
    const char *to;
    bool raw_wins;
} cbm_requalify_rule_t;

/* Record that `from` now names `to`, allocating room for one rule per expanded
 * def (`cap`) on first use; an allocation failure only skips the move. */
static void cbm_requalify_push(cbm_requalify_rule_t **rules, int *n, int cap, const char *from,
                               const char *to, bool raw_wins) {
    if (!from || !to || strcmp(from, to) == 0 || *n >= cap) {
        return;
    }
    if (!*rules) {
        *rules = (cbm_requalify_rule_t *)calloc((size_t)cap, sizeof(cbm_requalify_rule_t));
        if (!*rules) {
            return;
        }
    }
    (*rules)[(*n)++] = cbm_requalify_rule_t{from, to, raw_wins};
}

/* True when raw def `r` and the remapped expanded def `d` are one definition's
 * site: same label and name, starting on the same original line. */
static bool cbm_raw_def_same_site(const CBMDefinition *r, const CBMDefinition *d) {
    return r->name && d->name && r->label && d->label && r->start_line == d->start_line &&
           strcmp(r->name, d->name) == 0 && strcmp(r->label, d->label) == 0;
}

/* True when callable `r` is what a parse that keeps the export macro makes of
 * type `d` (`class MOD_API Foo : public Base {...}` read as a function): it
 * covers the class head and is named after the class, or it ends with the class
 * and is named after a base (#1989). It may start above the class, on the
 * `template <...>` line. A real method lies inside the class, below its head. */
static bool cbm_callable_misreads_type(const CBMDefinition *r, const CBMDefinition *d) {
    if (!r->name || !d->name || !cbm_def_label_is_callable(r->label) ||
        !cbm_def_label_is_type(d->label) || r->start_line > d->start_line ||
        r->end_line < d->start_line) {
        return false;
    }
    if (strcmp(r->name, d->name) == 0) {
        return true;
    }
    for (const char **b = d->base_classes; b && *b && r->end_line == d->end_line; b++) {
        if (strcmp(*b, r->name) == 0) {
            return true;
        }
    }
    return false;
}

/* True when raw def `r` holds the QN of the expanded type `d` only because the
 * raw parse misread that type: the head read as a function, or a constructor
 * that fell out of the class as a free Function (#1989, #3498). Several such
 * constructors are an overload family, whose anchor has no line of its own. */
static bool cbm_raw_def_is_type_artifact(const CBMDefinition *r, const CBMDefinition *d) {
    if (!cbm_def_label_is_type(d->label) || !r->label || cbm_def_label_is_type(r->label) ||
        !r->name || !d->name || strcmp(r->name, d->name) != 0 || !r->qualified_name ||
        !d->qualified_name) {
        return false;
    }
    size_t len = strlen(d->qualified_name);
    if (strncmp(r->qualified_name, d->qualified_name, len) != 0 ||
        (r->qualified_name[len] != '\0' &&
         strncmp(r->qualified_name + len, "@overload_", sizeof("@overload_") - 1) != 0)) {
        return false;
    }
    return strcmp(r->label, "OverloadSet") == 0 ||
           (r->start_line >= d->start_line && r->end_line <= d->end_line) ||
           cbm_callable_misreads_type(r, d);
}

/* True when another raw def of a different label already holds raw def j's
 * QN. A raw copy that lost its scope can collide with a misparsed raw def of
 * that name (coreclr inc/holder.h: Class `AddressInitHolder` outside its
 * `BaseWrapper` scope vs the raw parse's FORCEINLINE constructor read as a
 * Function), and the graph keeps one node per QN -- "raw wins" would then
 * keep neither the class nor its correctly scoped expanded copy. */
static bool cbm_raw_qn_held_by_other_label(const CBMDefinition *defs, int count, int j) {
    const CBMDefinition *r = &defs[j];
    if (!r->qualified_name || !r->label) {
        return false;
    }
    for (int k = 0; k < count; k++) {
        const CBMDefinition *o = &defs[k];
        if (k != j && o->qualified_name && o->label &&
            strcmp(o->qualified_name, r->qualified_name) == 0 && strcmp(o->label, r->label) != 0) {
            return true;
        }
    }
    return false;
}

static bool cbm_regions_overlap(const cbm_error_regions_t *regs, uint32_t lo, uint32_t hi) {
    for (int i = 0; i < regs->count; i++) {
        if (regs->starts[i] <= hi && regs->ends[i] >= lo) {
            return true;
        }
    }
    return false;
}

/* `qn` (length `len`) is `<scope>.<name>`; returns the scope length, or 0. */
static size_t cbm_qn_scope_len(const char *qn, size_t len, const char *name, size_t name_len) {
    if (len <= name_len + 1 || qn[len - name_len - 1] != '.' ||
        strcmp(qn + len - name_len, name) != 0) {
        return 0;
    }
    return len - name_len - 1;
}

/* The raw type def whose QN is `r`'s scope (`scope_len` bytes of r's QN) and
 * whose span holds r, or NULL. */
static const CBMDefinition *cbm_misnested_raw_parent(const CBMDefinition *defs, int raw_count,
                                                     const CBMDefinition *r, size_t scope_len) {
    for (int k = 0; k < raw_count; k++) {
        const CBMDefinition *p = &defs[k];
        if (p != r && p->qualified_name && p->name && cbm_def_label_is_type(p->label) &&
            p->start_line <= r->start_line && p->end_line >= r->end_line &&
            strncmp(p->qualified_name, r->qualified_name, scope_len) == 0 &&
            p->qualified_name[scope_len] == '\0') {
            return p;
        }
    }
    return NULL;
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

/* Index of the '}' that closes the first '{' at or after `i`, or -1 when a '}'
 * comes first or none closes it by `end_line`. *line is the line of `i` and
 * follows the scan. Comments, literals and directive lines are skipped. */
static int cbm_closing_brace(const char *src, int len, int i, uint32_t *line, uint32_t end_line) {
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

/* One flag per expanded def, still on expanded lines: set for a type whose
 * braces do not close where the expanded parse ends it. An error in its body
 * stretched it over what follows (fmt's core.h: `basic_format_args` over every
 * free function after it), so its span proves no membership. A type parsed
 * without an error closes where the text does. NULL when there is none.
 * FORK: where the braces do close, `true_end` (one per def, may be NULL) gets
 * the line, and cbm_end_runaway_types puts what follows back outside. */
static char *cbm_find_runaway_types(const CBMExtractCtx *pp_ctx, const CBMDefArray *defs,
                                    uint32_t *true_end) {
    char *runaway = NULL;
    TSTreeCursor cur = ts_tree_cursor_new(pp_ctx->root);
    for (bool more = defs->count > 0; more;) {
        TSNode node = ts_tree_cursor_current_node(&cur);
        bool enter = ts_node_has_error(node);
        const char *kind = ts_node_type(node);
        if (enter &&
            (strcmp(kind, "class_specifier") == 0 || strcmp(kind, "struct_specifier") == 0 ||
             strcmp(kind, "union_specifier") == 0)) {
            TSNode body = ts_node_child_by_field_name(node, TS_FIELD("body"));
            uint32_t first = ts_node_start_point(node).row + 1;
            uint32_t last = ts_node_end_point(node).row + 1;
            uint32_t line = first;
            int close = ts_node_is_null(body)
                            ? -1
                            : cbm_closing_brace(pp_ctx->source, pp_ctx->source_len,
                                                (int)ts_node_start_byte(body), &line, UINT32_MAX);
            bool closes = ts_node_is_null(body) || close == (int)ts_node_end_byte(body) - 1;
            if (!closes && !runaway) {
                runaway = (char *)calloc((size_t)defs->count, 1);
            }
            for (int i = 0; !closes && runaway && i < defs->count; i++) {
                const CBMDefinition *d = &defs->items[i];
                if (d->start_line == first && d->end_line == last &&
                    cbm_def_label_is_type(d->label)) {
                    runaway[i] = 1;
                    if (true_end && close >= 0 && line < last) {
                        true_end[i] = line;
                    }
                }
            }
        }
        if (enter && ts_tree_cursor_goto_first_child(&cur)) {
            continue;
        }
        while (more && !ts_tree_cursor_goto_next_sibling(&cur)) {
            more = ts_tree_cursor_goto_parent(&cur);
        }
    }
    ts_tree_cursor_delete(&cur);
    return runaway;
}

/* True when the ORIGINAL text, read from the start of `start_line`, opens a
 * brace and closes it again exactly on `end_line`: the source itself ends the
 * definition there. */
static bool cbm_source_braces_close_on(const char *src, int len, uint32_t start_line,
                                       uint32_t end_line) {
    uint32_t line = 1;
    int i = 0;
    for (; i < len && line < start_line; i++) {
        line += src[i] == '\n';
    }
    return cbm_closing_brace(src, len, i, &line, end_line) >= 0 && line == end_line;
}

/* True when raw parent `rp` encloses the expanded def at `di` only because of
 * a raw ERROR region: the raw parse failed between rp's opening and that def,
 * and the expanded parse has rp too but closes it before the def starts, on
 * the line where the original text closes it. */
static bool cbm_raw_parent_is_error_artifact(const cbm_twin_ctx_t *c, const CBMDefinition *rp,
                                             int di) {
    const CBMDefinition *d = &c->exp[di];
    if (!cbm_regions_overlap(c->raw_regs, rp->start_line, d->start_line)) {
        return false;
    }
    for (int e = 0; e < c->exp_count; e++) {
        const CBMDefinition *ep = &c->exp[e];
        if (c->pp_state[e] != CBM_PP_DEF_UNMAPPED && ep->start_line == rp->start_line &&
            ep->end_line < d->start_line && ep->name && ep->label &&
            strcmp(ep->name, rp->name) == 0 && strcmp(ep->label, rp->label) == 0 &&
            cbm_source_braces_close_on(c->source, c->source_len, ep->start_line, ep->end_line)) {
            return true;
        }
    }
    return false;
}

/* Index of the raw def that the expanded def at `di` replaces under the rule
 * above, or CBM_PP_DEF_NO_TWIN. */
static int cbm_misnested_raw_twin(const cbm_twin_ctx_t *c, int di) {
    const CBMDefinition *d = &c->exp[di];
    if (!d->name || !d->label || !d->qualified_name || cbm_qn_has_overload_suffix(d) ||
        !cbm_regions_overlap(c->raw_regs, d->start_line, d->end_line)) {
        return CBM_PP_DEF_NO_TWIN;
    }
    size_t name_len = strlen(d->name);
    size_t d_scope =
        cbm_qn_scope_len(d->qualified_name, strlen(d->qualified_name), d->name, name_len);
    if (d_scope == 0) {
        return CBM_PP_DEF_NO_TWIN;
    }
    for (int j = 0; j < c->raw_count; j++) {
        const CBMDefinition *r = &c->defs[j];
        if (!cbm_raw_def_same_site(r, d) || !r->qualified_name || cbm_qn_has_overload_suffix(r)) {
            continue;
        }
        size_t r_scope =
            cbm_qn_scope_len(r->qualified_name, strlen(r->qualified_name), d->name, name_len);
        /* Deeper under d's own scope: "<d scope>.<at least one segment>". */
        if (r_scope <= d_scope + 1 || r->qualified_name[d_scope] != '.' ||
            strncmp(r->qualified_name, d->qualified_name, d_scope) != 0) {
            continue;
        }
        const CBMDefinition *rp = cbm_misnested_raw_parent(c->defs, c->raw_count, r, r_scope);
        if (rp && cbm_raw_parent_is_error_artifact(c, rp, di)) {
            return j;
        }
    }
    return CBM_PP_DEF_NO_TWIN;
}

/* Remap every expanded def to original lines and find the raw twin each one
 * replaces: pp_state[i] becomes CBM_PP_DEF_UNMAPPED, CBM_PP_DEF_NO_TWIN or the
 * twin's raw index. Returns the number of twins found. FORK: the expanded defs
 * are the separate recovered set, `exp`. */
static int cbm_prepare_preprocessed_defs(const CBMDefinition *raw, int raw_count,
                                         CBMDefinition *exp, int exp_count,
                                         const CBMPreprocessedSource *pp,
                                         const cbm_error_regions_t *raw_regs, const char *source,
                                         int source_len, int *pp_state) {
    for (int i = 0; i < exp_count; i++) {
        pp_state[i] =
            cbm_remap_preprocessed_def(&exp[i], pp) ? CBM_PP_DEF_NO_TWIN : CBM_PP_DEF_UNMAPPED;
    }
    cbm_twin_ctx_t ctx = {raw, raw_count, exp, exp_count, pp_state, raw_regs, source, source_len};
    int twins = 0;
    for (int i = 0; i < exp_count; i++) {
        if (pp_state[i] == CBM_PP_DEF_UNMAPPED) {
            continue;
        }
        int twin = cbm_misnested_raw_twin(&ctx, i);
        if (twin >= 0) {
            pp_state[i] = twin;
            twins++;
        }
    }
    return twins;
}

/* `qn` with the longest rule prefix ("<from>" or "<from>.<rest>") replaced
 * by that rule's "<to>"; `qn` itself when no rule applies. With
 * `replacements_only`, raw_wins rules are not applied. */
static const char *cbm_requalify_qn(CBMArena *a, const char *qn, const cbm_requalify_rule_t *rules,
                                    int rule_count, bool replacements_only) {
    if (!qn) {
        return qn;
    }
    int best = -1;
    size_t best_len = 0;
    for (int i = 0; i < rule_count; i++) {
        if (!rules[i].from || (replacements_only && rules[i].raw_wins)) {
            continue;
        }
        size_t len = strlen(rules[i].from);
        if (len > best_len && strncmp(qn, rules[i].from, len) == 0 &&
            (qn[len] == '\0' || qn[len] == '.')) {
            best = i;
            best_len = len;
        }
    }
    if (best < 0) {
        return qn;
    }
    const char *moved = cbm_arena_sprintf(a, "%s%s", rules[best].to, qn + best_len);
    return moved ? moved : qn;
}

/* Move everything the losing copies owned to the winners' QNs: definitions
 * nested under them (Fields, nested types, expanded-only members) and every
 * scope or target QN the result carries (call and usage scopes, resolved
 * callers and targets), so no child and no edge is left on a QN with no node.
 * A losing expanded QN that a kept definition still carries (a raw def at
 * another site, a second expanded copy) leaves nothing dangling and does not
 * move. A raw winner can itself sit under a mis-nested twin that moved: its
 * final QN is resolved first. */
static void cbm_requalify_result(CBMArena *a, CBMFileResult *r, cbm_requalify_rule_t *rules,
                                 int n) {
    for (int i = 0; i < n; i++) {
        for (int k = 0; rules[i].raw_wins && k < r->defs.count; k++) {
            const char *kept = r->defs.items[k].qualified_name;
            if (kept && strcmp(kept, rules[i].from) == 0) {
                rules[i].from = NULL;
                break;
            }
        }
    }
    for (int i = 0; i < n; i++) {
        if (rules[i].from && rules[i].raw_wins) {
            rules[i].to = cbm_requalify_qn(a, rules[i].to, rules, n, true);
        }
    }
    for (int i = 0; i < r->defs.count; i++) {
        CBMDefinition *d = &r->defs.items[i];
        d->qualified_name = cbm_requalify_qn(a, d->qualified_name, rules, n, false);
        d->parent_class = cbm_requalify_qn(a, d->parent_class, rules, n, false);
    }
    for (int i = 0; i < r->calls.count; i++) {
        CBMCall *c = &r->calls.items[i];
        c->enclosing_func_qn = cbm_requalify_qn(a, c->enclosing_func_qn, rules, n, false);
    }
    for (int i = 0; i < r->usages.count; i++) {
        CBMUsage *u = &r->usages.items[i];
        u->enclosing_func_qn = cbm_requalify_qn(a, u->enclosing_func_qn, rules, n, false);
    }
    for (int i = 0; i < r->throws.count; i++) {
        CBMThrow *t = &r->throws.items[i];
        t->enclosing_func_qn = cbm_requalify_qn(a, t->enclosing_func_qn, rules, n, false);
    }
    for (int i = 0; i < r->rw.count; i++) {
        CBMReadWrite *w = &r->rw.items[i];
        w->enclosing_func_qn = cbm_requalify_qn(a, w->enclosing_func_qn, rules, n, false);
    }
    for (int i = 0; i < r->type_refs.count; i++) {
        CBMTypeRef *t = &r->type_refs.items[i];
        t->enclosing_func_qn = cbm_requalify_qn(a, t->enclosing_func_qn, rules, n, false);
    }
    for (int i = 0; i < r->env_accesses.count; i++) {
        CBMEnvAccess *e = &r->env_accesses.items[i];
        e->enclosing_func_qn = cbm_requalify_qn(a, e->enclosing_func_qn, rules, n, false);
    }
    for (int i = 0; i < r->type_assigns.count; i++) {
        CBMTypeAssign *t = &r->type_assigns.items[i];
        t->enclosing_func_qn = cbm_requalify_qn(a, t->enclosing_func_qn, rules, n, false);
    }
    for (int i = 0; i < r->string_refs.count; i++) {
        CBMStringRef *s = &r->string_refs.items[i];
        s->enclosing_func_qn = cbm_requalify_qn(a, s->enclosing_func_qn, rules, n, false);
    }
    for (int i = 0; i < r->channels.count; i++) {
        CBMChannel *c = &r->channels.items[i];
        c->enclosing_func_qn = cbm_requalify_qn(a, c->enclosing_func_qn, rules, n, false);
    }
    for (int i = 0; i < r->resolved_calls.count; i++) {
        CBMResolvedCall *c = &r->resolved_calls.items[i];
        c->caller_qn = cbm_requalify_qn(a, c->caller_qn, rules, n, false);
        c->callee_qn = cbm_requalify_qn(a, c->callee_qn, rules, n, false);
    }
    /* FORK: the C member-access owner rows carry scope and target QNs too. */
    for (int i = 0; i < r->field_refs.count; i++) {
        CBMResolvedCall *c = &r->field_refs.items[i];
        c->caller_qn = cbm_requalify_qn(a, c->caller_qn, rules, n, false);
        c->callee_qn = cbm_requalify_qn(a, c->callee_qn, rules, n, false);
    }
}

/* FORK: end each runaway type where its braces close (`true_end`, expanded
 * lines), take what follows out of it, and move the scopes the expanded pass
 * recorded with it: `core.basic_format_args.print` is the free function
 * `core.print`. A QN a real member carries as well does not move. */
static void cbm_end_runaway_types(CBMArena *a, CBMFileResult *result, CBMDefArray *defs,
                                  char *runaway, const uint32_t *true_end) {
    cbm_requalify_rule_t *rules = NULL;
    int rule_count = 0;
    for (int t = 0; t < defs->count; t++) {
        CBMDefinition *type = &defs->items[t];
        const char *dot = type->qualified_name ? strrchr(type->qualified_name, '.') : NULL;
        if (!true_end[t] || !dot) {
            continue;
        }
        const char *type_qn = type->qualified_name;
        const size_t type_len = strlen(type_qn);
        const uint32_t last = type->end_line;
        type->end_line = true_end[t];
        type->lines = (int)(type->end_line - type->start_line + 1);
        runaway[t] = 0;
        auto outside = [&](const char *qn) -> const char * {
            if (!qn || strncmp(qn, type_qn, type_len) != 0 || qn[type_len] != '.') {
                return qn;
            }
            return cbm_arena_sprintf(a, "%.*s%s", (int)(dot - type_qn), type_qn, qn + type_len);
        };
        for (int k = 0; k < defs->count; k++) {
            CBMDefinition *d = &defs->items[k];
            if (d->start_line <= type->end_line || d->end_line > last || d == type) {
                continue;
            }
            const char *from = d->qualified_name;
            const char *to = outside(from);
            if (!to || to == from) {
                continue;
            }
            d->qualified_name = to;
            if (d->parent_class && strcmp(d->parent_class, type_qn) == 0) {
                d->parent_class = NULL;
                if (d->label && strcmp(d->label, "Method") == 0) {
                    d->label = "Function";
                }
            } else {
                const char *parent = outside(d->parent_class);
                d->parent_class = parent ? parent : d->parent_class;
            }
            cbm_requalify_push(&rules, &rule_count, 2 * defs->count, from, to, true);
            /* The expanded calls name an overload's scope by its family. */
            if (const char *suffix = strstr(from, "@overload_")) {
                const char *family = cbm_arena_strndup(a, from, (size_t)(suffix - from));
                cbm_requalify_push(&rules, &rule_count, 2 * defs->count, family, outside(family),
                                   true);
            }
        }
    }
    /* A family anchor has no line: it follows its overloads, or stays with
     * those that are members. */
    for (int k = 0; rule_count > 0 && k < defs->count; k++) {
        CBMDefinition *set = &defs->items[k];
        if (!set->label || strcmp(set->label, "OverloadSet") != 0 || !set->qualified_name) {
            continue;
        }
        const size_t len = strlen(set->qualified_name);
        bool member = false;
        for (int i = 0; i < defs->count && !member; i++) {
            const char *q = defs->items[i].qualified_name;
            member = q && strncmp(q, set->qualified_name, len) == 0 && q[len] == '@';
        }
        for (int i = 0; !member && i < rule_count; i++) {
            if (rules[i].from && strcmp(rules[i].from, set->qualified_name) == 0) {
                set->qualified_name = rules[i].to;
                set->parent_class = NULL;
                break;
            }
        }
    }
    int kept = 0;
    for (int i = 0; i < rule_count; i++) {
        bool held = false;
        for (int k = 0; k < defs->count && !held; k++) {
            const char *q = defs->items[k].qualified_name;
            held = q && strcmp(q, rules[i].from) == 0;
        }
        if (!held) {
            rules[kept++] = rules[i];
        }
    }
    if (kept > 0) {
        cbm_requalify_result(a, result, rules, kept);
    }
    free(rules);
}

/* A raw free Function (`from`) that is the misread copy of a rescued class's
 * method (`to`), and the method's original lines (#3498). */
typedef struct {
    const char *from;
    const char *to;
    uint32_t start_line;
    uint32_t end_line;
} cbm_body_move_t;

static void cbm_body_move_push(cbm_body_move_t **moves, int *n, int cap, const char *from,
                               const CBMDefinition *to) {
    if (!from || !to->qualified_name || strcmp(from, to->qualified_name) == 0 || *n >= cap ||
        to->start_line == 0 || to->end_line < to->start_line) {
        return;
    }
    if (!*moves) {
        *moves = (cbm_body_move_t *)calloc((size_t)cap, sizeof(cbm_body_move_t));
        if (!*moves) {
            return;
        }
    }
    (*moves)[(*n)++] = cbm_body_move_t{from, to->qualified_name, to->start_line, to->end_line};
}

/* Move what the raw pass found inside each moved body to the method's QN.
 * Unlike cbm_requalify_result this renames no definition and no resolved
 * target: a real free `swap(a, b)` beside a rescued `Slice::swap` keeps its QN
 * and its callers. Raw calls (the first `raw_calls`, `raw_resolved` records; the
 * expanded pass scopes its own right) move only from inside the method's lines.
 * FORK: the other records carry no position here, so they move only when no
 * kept definition still carries `from`. */
static void cbm_requalify_method_bodies(CBMFileResult *r, const cbm_body_move_t *moves, int n,
                                        const char *source, int source_len, int raw_calls,
                                        int raw_resolved) {
    uint32_t nlines = 0;
    uint32_t *offs = cbm_line_offsets(source, source_len, &nlines);
    for (int m = 0; offs && m < n; m++) {
        const cbm_body_move_t *mv = &moves[m];
        if (mv->start_line > nlines) {
            continue;
        }
        uint32_t lo = offs[mv->start_line - 1];
        uint32_t hi = mv->end_line < nlines ? offs[mv->end_line] : (uint32_t)source_len;
        auto is_from = [&](const char *qn) { return qn && strcmp(qn, mv->from) == 0; };
        /* A call in one overload can name its scope by the family. */
        const char *suffix = strstr(mv->from, "@overload_");
        size_t family = suffix ? (size_t)(suffix - mv->from) : 0;
        auto is_scope = [&](const char *qn) {
            return is_from(qn) ||
                   (family && qn && strncmp(qn, mv->from, family) == 0 && qn[family] == '\0');
        };
        for (int i = 0; i < raw_calls && i < r->calls.count; i++) {
            CBMCall *c = &r->calls.items[i];
            if (is_scope(c->enclosing_func_qn) && (uint32_t)c->start_line >= mv->start_line &&
                (uint32_t)c->start_line <= mv->end_line) {
                c->enclosing_func_qn = mv->to;
            }
        }
        for (int i = 0; i < raw_resolved && i < r->resolved_calls.count; i++) {
            CBMResolvedCall *c = &r->resolved_calls.items[i];
            /* source_byte is the offset plus one, 0 when unknown. */
            if (is_scope(c->caller_qn) && c->source_byte > lo && c->source_byte <= hi) {
                c->caller_qn = mv->to;
            }
        }
        bool from_kept = false;
        for (int k = 0; k < r->defs.count && !from_kept; k++) {
            from_kept = is_from(r->defs.items[k].qualified_name);
        }
        if (from_kept) {
            continue;
        }
        auto move_all = [&](auto &arr) {
            for (int i = 0; i < arr.count; i++) {
                if (is_from(arr.items[i].enclosing_func_qn)) {
                    arr.items[i].enclosing_func_qn = mv->to;
                }
            }
        };
        move_all(r->usages);
        move_all(r->rw);
        move_all(r->throws);
        move_all(r->type_refs);
        move_all(r->env_accesses);
        move_all(r->type_assigns);
        move_all(r->string_refs);
        move_all(r->channels);
        /* The owner rows join the usages and reads/writes by scope. */
        for (int i = 0; i < r->field_refs.count; i++) {
            if (is_from(r->field_refs.items[i].caller_qn)) {
                r->field_refs.items[i].caller_qn = mv->to;
            }
        }
    }
    free(offs);
}

static void cbm_subtract_recovered_regions(cbm_error_regions_t *regs, const CBMDefArray *defs,
                                           const char *src, int src_len, CBMLanguage language) {
    if (regs->count <= 0) {
        return;
    }
    uint32_t nlines = 0;
    uint32_t *offs = cbm_line_offsets(src, src_len, &nlines);
    cbm_comment_syntax_t syn = cbm_comment_syntax(language);
    uint8_t *in_comment = offs ? cbm_line_comment_state(src, src_len, nlines, syn) : NULL;
    cbm_line_ctx_t lc = {src, offs, in_comment, nlines, syn.hash || syn.hash_directive};
    cbm_error_regions_t out = {{0}, {0}, 0, regs->dropped};
    for (int i = 0; i < regs->count; i++) {
        cbm_region_uncovered_gaps(regs->starts[i], regs->ends[i], defs, &lc, &out);
    }
    free(in_comment);
    free(offs);
    *regs = out;
}

/* #1071: a function-like macro invocation whose argument is a type token
 * (e.g. ALLOC(int, n)) makes tree-sitter's C/C++ grammar emit an ERROR node — it
 * parses `int` in expression position — which would be recorded as a parse_partial
 * coverage gap. But the macro is #defined in THIS file, so nothing is actually
 * missing from the graph; it's a benign call the grammar can't parse without the
 * preprocessor. True if the [start_line, end_line] span contains a call `NAME(` to
 * a file-defined function-like macro (Macro label + a parameter signature). */
typedef struct {
    const char *name;
    int len;
} cbm_macro_name_t;

/* The names of this file's function-like macros, gathered once per file so the
 * per-line checks below do not rescan every definition. If the names could not
 * be copied, items is NULL while count stays non-zero, and the checks read the
 * definitions directly — slower, same answer. */
typedef struct {
    cbm_macro_name_t *items;
    int count;
    const CBMDefArray *defs;
} cbm_macro_names_t;

static bool cbm_is_function_like_macro(const CBMDefinition *d) {
    /* Function-like macros only: an object-like macro (#define PI 3.14) has no
     * parameter signature and can't be mistaken for a call. */
    return d->label && strcmp(d->label, "Macro") == 0 && d->signature && d->name && d->name[0];
}

static void cbm_collect_function_like_macros(CBMArena *arena, const CBMDefArray *defs,
                                             cbm_macro_names_t *out) {
    *out = {nullptr, 0, defs};
    int n = 0;
    for (int di = 0; di < defs->count; di++) {
        if (cbm_is_function_like_macro(&defs->items[di])) {
            n++;
        }
    }
    if (n == 0) {
        return;
    }
    out->count = n;
    out->items = (cbm_macro_name_t *)cbm_arena_alloc(arena, (size_t)n * sizeof(cbm_macro_name_t));
    if (!out->items) {
        return; /* checks read defs directly */
    }
    int k = 0;
    for (int di = 0; di < defs->count; di++) {
        const CBMDefinition *d = &defs->items[di];
        if (cbm_is_function_like_macro(d)) {
            out->items[k++] = {d->name, (int)strlen(d->name)};
        }
    }
}

/* True if [span_start, span_end) holds `NAME(` with NAME a whole identifier. */
static bool cbm_span_calls_name(const char *src, int src_len, int span_start, int span_end,
                                const char *name, int nlen) {
    for (int pos = span_start; pos + nlen <= span_end; pos++) {
        if (strncmp(src + pos, name, (size_t)nlen) != 0 ||
            (pos > 0 && cbm_identifier_char(src[pos - 1])) ||
            (pos + nlen < src_len && cbm_identifier_char(src[pos + nlen]))) {
            continue;
        }
        int open = pos + nlen;
        while (open < span_end && isspace((unsigned char)src[open])) {
            open++;
        }
        if (open < span_end && src[open] == '(') {
            return true; /* NAME( ... ) — an invocation of this file's macro */
        }
    }
    return false;
}

static bool cbm_byte_span_is_macro_invocation(const char *src, int src_len, int span_start,
                                              int span_end, const cbm_macro_names_t *macros) {
    if (!src || src_len <= 0 || macros->count == 0 || span_start < 0 || span_end > src_len ||
        span_start >= span_end) {
        return false;
    }
    if (macros->items) {
        for (int mi = 0; mi < macros->count; mi++) {
            if (cbm_span_calls_name(src, src_len, span_start, span_end, macros->items[mi].name,
                                    macros->items[mi].len)) {
                return true;
            }
        }
        return false;
    }
    for (int di = 0; di < macros->defs->count; di++) {
        const CBMDefinition *d = &macros->defs->items[di];
        if (cbm_is_function_like_macro(d) && cbm_span_calls_name(src, src_len, span_start, span_end,
                                                                 d->name, (int)strlen(d->name))) {
            return true;
        }
    }
    return false;
}

/* Byte offset where every 1-based line starts, so finding a line's span costs
 * one table read instead of a walk from byte 0. line_count + 2 entries: [L] is
 * where line L starts and the last entry is the end of the source. A line the
 * file never reaches starts at the end, so its span is empty — the same answer
 * the walk gives. line_count must be cbm_newline_line_count(src, src_len).
 * Returns NULL on allocation failure; callers fall back to the walk, so the
 * answer never changes. */
static int *cbm_build_line_offsets(CBMArena *arena, const char *src, int src_len,
                                   uint32_t line_count) {
    auto *offsets = (int *)cbm_arena_alloc(arena, ((size_t)line_count + 2) * sizeof(int));
    if (!offsets) {
        return nullptr;
    }
    for (uint32_t l = 0; l <= line_count + 1; l++) {
        offsets[l] = src_len;
    }
    offsets[0] = 0;
    offsets[1] = 0;
    uint32_t line = 1;
    for (int i = 0; i < src_len; i++) {
        if (src[i] != '\n') {
            continue;
        }
        line++;
        if (line > line_count + 1) {
            break;
        }
        offsets[line] = i + 1;
    }
    return offsets;
}

#ifdef CBM_ENABLE_TEST_SEAMS
/* Source bytes this thread has read to locate and inspect regions for the
 * #1071 macro check. Lets a test pin the check's cost as a count instead of a
 * clock (#1735). Compiled only into seam-enabled test artifacts. */
static thread_local uint64_t tl_macro_line_scan_bytes = 0;
uint64_t cbm_test_macro_line_scan_bytes(void) {
    return tl_macro_line_scan_bytes;
}
#define CBM_MACRO_LINE_SCAN(n) (tl_macro_line_scan_bytes += (uint64_t)(n))
#else
#define CBM_MACRO_LINE_SCAN(n) ((void)0)
#endif

/* Same question by line number, for callers asking about one whole region.
 * Reads the span from line_offsets (built for line_count lines) when there is
 * one, and walks the source to find it otherwise. */
static bool cbm_span_is_macro_invocation(const char *src, int src_len, uint32_t start_line,
                                         uint32_t end_line, const cbm_macro_names_t *macros,
                                         const int *line_offsets, uint32_t line_count) {
    if (!src || src_len <= 0 || macros->count == 0 || start_line == 0 || end_line < start_line) {
        return false;
    }
    if (line_offsets) {
        if (start_line > line_count) {
            return false; /* the file never reaches the first line */
        }
        int span_end = end_line < line_count ? line_offsets[end_line + 1] : src_len;
        CBM_MACRO_LINE_SCAN(span_end - line_offsets[start_line]);
        return cbm_byte_span_is_macro_invocation(src, src_len, line_offsets[start_line], span_end,
                                                 macros);
    }
    int span_start = 0;
    uint32_t line = 1;
    while (span_start < src_len && line < start_line) {
        if (src[span_start++] == '\n') {
            line++;
        }
    }
    if (line != start_line) {
        CBM_MACRO_LINE_SCAN(span_start);
        return false;
    }
    int span_end = span_start;
    while (span_end < src_len && line <= end_line) {
        if (src[span_end++] == '\n') {
            line++;
        }
    }
    CBM_MACRO_LINE_SCAN(span_end);
    return cbm_byte_span_is_macro_invocation(src, src_len, span_start, span_end, macros);
}

/* True if [rs, re] is fully enclosed by an extracted callable definition (a
 * Function/Method body). A macro invocation INSIDE a real function body is an
 * expression-level use where nothing is missing (#1071). A TOP-LEVEL invocation
 * is different: the macro may itself expand to a definition that the original
 * span doesn't contain (#949), which must stay flagged. Restricting the #1071
 * suppression to in-body calls keeps that #949 gap honest and fails safe. */
static bool cbm_region_inside_callable(uint32_t rs, uint32_t re, const CBMDefArray *defs) {
    for (int i = 0; i < defs->count; i++) {
        const CBMDefinition *d = &defs->items[i];
        if (!d->label) {
            continue;
        }
        if (strcmp(d->label, "Function") != 0 && strcmp(d->label, "Method") != 0 &&
            strcmp(d->label, "Constructor") != 0 && strcmp(d->label, "Destructor") != 0) {
            continue;
        }
        if (d->start_line <= rs && d->end_line >= re && d->end_line > d->start_line) {
            return true;
        }
    }
    return false;
}

static void cbm_subtract_macro_invocation_regions(cbm_error_regions_t *regs,
                                                  const CBMDefArray *defs,
                                                  const cbm_macro_names_t *macros, const char *src,
                                                  int src_len, const int *line_offsets,
                                                  uint32_t line_count) {
    if (macros->count == 0) {
        return; /* no function-like macro, so no region is a benign invocation */
    }
    /* Both questions are pure, so asking the cheap one first changes no answer:
     * "is the region inside a function?" reads only the definition list, while
     * "is it a macro call?" has to read the region's source. A region no
     * function encloses -- every region of a file with no functions, such as a
     * SQL data dump -- never touches the source (#1735). */
    int kept = 0;
    for (int i = 0; i < regs->count; i++) {
        bool benign = cbm_region_inside_callable(regs->starts[i], regs->ends[i], defs) &&
                      cbm_span_is_macro_invocation(src, src_len, regs->starts[i], regs->ends[i],
                                                   macros, line_offsets, line_count);
        if (!benign) {
            regs->starts[kept] = regs->starts[i];
            regs->ends[kept] = regs->ends[i];
            kept++;
        }
    }
    regs->count = kept;
}

/* Push [start, end] after trimming no-code lines off both ends. A run made
 * only of directives, comments or blank lines disappears — there was never a
 * construct on it to lose. */
static void cbm_push_trimmed_run(cbm_error_regions_t *out, uint32_t start, uint32_t end,
                                 const uint8_t *map, uint32_t line_count) {
    while (start <= end && start <= line_count && (map[start] & CBM_LINE_NO_CODE)) {
        start++;
    }
    while (end >= start && end <= line_count && (map[end] & CBM_LINE_NO_CODE)) {
        end--;
    }
    if (start > end) {
        return;
    }
    if (out->count >= CBM_MAX_ERROR_REGIONS) {
        out->dropped++;
        return;
    }
    out->starts[out->count] = start;
    out->ends[out->count] = end;
    out->count++;
}

/* #949: a TOP-LEVEL macro invocation is the one place a clean second parse
 * proves nothing — the macro can expand to a whole definition the recovery
 * walker deliberately refuses to adopt, so the line must stay flagged. An
 * in-body invocation is the benign #1071 case, handled later by
 * cbm_subtract_macro_invocation_regions. */
static bool cbm_line_is_toplevel_macro_call(const char *src, int src_len, uint32_t line,
                                            const int *line_offsets, uint32_t line_count,
                                            const CBMDefArray *defs,
                                            const cbm_macro_names_t *macros) {
    return macros->count > 0 && !cbm_region_inside_callable(line, line, defs) &&
           cbm_span_is_macro_invocation(src, src_len, line, line, macros, line_offsets, line_count);
}

/* Cut every raw region down to the runs of lines the preprocessed parse could
 * not vouch for. This collapses a whole-file range on a file whose only real
 * problem is an #ifdef splitting a brace, but never clears a region outright:
 * the branch the preprocessor discarded is genuinely absent from the graph. */
static void cbm_refine_regions_with_pp_lines(cbm_error_regions_t *regs, const uint8_t *map,
                                             uint32_t line_count, const char *src, int src_len,
                                             const int *line_offsets, const CBMDefArray *defs,
                                             const cbm_macro_names_t *macros) {
    cbm_error_regions_t out = {};
    out.dropped = regs->dropped;
    for (int i = 0; i < regs->count; i++) {
        uint32_t run_start = 0;
        uint32_t run_end = 0;
        uint32_t end = regs->ends[i] < line_count ? regs->ends[i] : line_count;
        for (uint32_t line = regs->starts[i]; line <= end; line++) {
            if ((map[line] & CBM_LINE_PP_PARSED) &&
                !cbm_line_is_toplevel_macro_call(src, src_len, line, line_offsets, line_count, defs,
                                                 macros)) {
                if (run_start != 0) {
                    cbm_push_trimmed_run(&out, run_start, run_end, map, line_count);
                    run_start = 0;
                }
            } else {
                if (run_start == 0) {
                    run_start = line;
                }
                run_end = line;
            }
        }
        if (run_start != 0) {
            cbm_push_trimmed_run(&out, run_start, run_end, map, line_count);
        }
    }
    *regs = out;
}

/* Share of a file one range must cover before it stops being advice and
 * becomes noise ("look at lines 1 to 13047" of a 13046-line file). */
enum { CBM_UNUSABLE_PCT = 80 };

/* Number of 1-based lines in `src` given its cbm_newline_line_count: a final
 * newline closes the last line rather than opening another, and a missing one
 * still leaves a last line. */
static uint32_t cbm_count_lines(const char *src, int src_len, uint32_t newline_lines) {
    return src_len > 0 && src[src_len - 1] == '\n' ? newline_lines - 1 : newline_lines;
}

/* Serialize collected regions as "start-end,start-end,...", with a trailing
 * ",+<N>" when the cap threw N ranges away. The marker must stay a SUFFIX:
 * every reader stops at the first token that is not a range, so a marker in the
 * middle would silently hide everything after it. N can be non-zero while the
 * kept list is short (recovery and macro rules run after collection) — still
 * honest, because what the cap lost is unknown. */
static const char *cbm_error_ranges_str(CBMArena *a, const cbm_error_regions_t *regs) {
    if (regs->count <= 0 && regs->dropped <= 0) {
        return NULL;
    }
    enum { RANGE_MAX = 24 }; /* "4294967295-4294967295," */
    char *buf = (char *)cbm_arena_alloc(a, (size_t)(regs->count + 1) * RANGE_MAX);
    if (!buf) {
        return NULL;
    }
    buf[0] = '\0';
    size_t off = 0;
    for (int i = 0; i < regs->count; i++) {
        off += (size_t)snprintf(buf + off, RANGE_MAX, "%s%u-%u", i ? "," : "", regs->starts[i],
                                regs->ends[i]);
    }
    if (regs->dropped > 0) {
        snprintf(buf + off, RANGE_MAX, "%s+%d", off ? "," : "", regs->dropped);
    }
    return buf;
}

/* Public entry: run the extraction and journal completion. The DONE mark on
 * every ordinary return (including error/timeout results) tells the crash
 * supervisor this file did NOT kill the worker — only a file whose S has no
 * D is a crash/hang suspect. */
/* ── Statement-macro blanking (C/C++) ─────────────────────────────
 *
 * A macro invocation whose arguments are statements —
 *     SC_DECL_SERIALIZABLE(register_member("id", m_id); register_member(...);)
 * — is not parseable by tree-sitter-cpp, and its error recovery then swallows
 * every declaration that follows in the file. Measured on modmesh: class
 * recall 91.7%, with headers keeping only their FIRST class (World.hpp lost
 * WorldState and World), and nothing but a parse_partial range to show for it.
 *
 * Before parsing, blank such invocations in a copy: IDENT(...) where IDENT
 * looks like a macro (letters/digits/underscore only, at least 3 chars,
 * contains an upper-case letter, no lower-case), the parentheses balance,
 * and the argument text contains ';'. Every byte is replaced by a space
 * except newlines, so byte offsets and line numbers of everything else stay
 * identical and node text can still be read from the ORIGINAL source.
 * String and character literals and comments are skipped so a ';' or '('
 * inside them cannot mislead the scan. Returns NULL when nothing changed. */
static bool blank_macro_ident_ok(const char *s, int n) {
    if (n < 3) {
        return false;
    }
    bool upper = false;
    for (int i = 0; i < n; i++) {
        unsigned char c = (unsigned char)s[i];
        if (c >= 'A' && c <= 'Z') {
            upper = true;
        } else if (c >= 'a' && c <= 'z') {
            return false;
        } else if (!(c == '_' || (c >= '0' && c <= '9'))) {
            return false;
        }
    }
    return upper;
}

/* Advance past a literal or comment starting at src[i]; returns the index of
 * the first byte after it, or i when src[i] starts none. */
static int blank_skip_literal(const char *src, int len, int i) {
    /* C++ raw string: R"delim( ... )delim" (optionally u8R/uR/UR/LR). A '"'
     * or ';' inside it must not end the literal or count as a separator. */
    {
        int r = i;
        if ((src[r] == 'u' && r + 1 < len && src[r + 1] == '8')) {
            r += 2;
        } else if (src[r] == 'u' || src[r] == 'U' || src[r] == 'L') {
            r += 1;
        }
        if (r < len && src[r] == 'R' && r + 1 < len && src[r + 1] == '"' &&
            (i == 0 || !(isalnum((unsigned char)src[i - 1]) || src[i - 1] == '_'))) {
            int d0 = r + 2;
            int d1 = d0;
            while (d1 < len && src[d1] != '(' && d1 - d0 < 16 && src[d1] != '"' &&
                   src[d1] != '\\' && src[d1] != '\n') {
                d1++;
            }
            if (d1 < len && src[d1] == '(') {
                int dlen = d1 - d0;
                for (int k = d1 + 1; k + dlen + 1 < len; k++) {
                    if (src[k] == ')' && memcmp(src + k + 1, src + d0, (size_t)dlen) == 0 &&
                        src[k + 1 + dlen] == '"') {
                        return k + dlen + 2;
                    }
                }
                return len; /* unterminated: nothing after it is safe to touch */
            }
        }
    }
    if (src[i] == '"' || src[i] == '\'') {
        char q = src[i];
        int j = i + 1;
        while (j < len && src[j] != q && src[j] != '\n') {
            if (src[j] == '\\') {
                j++;
            }
            j++;
        }
        return j < len ? j + 1 : len;
    }
    if (src[i] == '/' && i + 1 < len && src[i + 1] == '/') {
        int j = i + 2;
        while (j < len && src[j] != '\n') {
            j++;
        }
        return j;
    }
    if (src[i] == '/' && i + 1 < len && src[i + 1] == '*') {
        int j = i + 2;
        while (j + 1 < len && !(src[j] == '*' && src[j + 1] == '/')) {
            j++;
        }
        return j + 1 < len ? j + 2 : len;
    }
    return i;
}

static char *cbm_blank_statement_macros(CBMArena *a, const char *src, int len) {
    char *out = NULL;
    int i = 0;
    while (i < len) {
        int skipped = blank_skip_literal(src, len, i);
        if (skipped != i) {
            i = skipped;
            continue;
        }
        unsigned char c = (unsigned char)src[i];
        bool ident_start = (c == '_' || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z'));
        bool prev_ident =
            i > 0 && ((unsigned char)src[i - 1] == '_' || isalnum((unsigned char)src[i - 1]));
        if (!ident_start || prev_ident) {
            i++;
            continue;
        }
        int start = i;
        while (i < len && (src[i] == '_' || isalnum((unsigned char)src[i]))) {
            i++;
        }
        if (!blank_macro_ident_ok(src + start, i - start)) {
            continue;
        }
        int j = i;
        while (j < len && (src[j] == ' ' || src[j] == '\t')) {
            j++;
        }
        if (j >= len || src[j] != '(') {
            continue;
        }
        /* Balanced scan of the argument list. */
        int depth = 0;
        bool has_semicolon = false;
        int k = j;
        int close = -1;
        while (k < len) {
            int sk = blank_skip_literal(src, len, k);
            if (sk != k) {
                k = sk;
                continue;
            }
            if (src[k] == '(') {
                depth++;
            } else if (src[k] == ')') {
                depth--;
                if (depth == 0) {
                    close = k;
                    break;
                }
            } else if (src[k] == ';') {
                has_semicolon = true;
            } else if (src[k] == '{' || src[k] == '}') {
                /* A brace inside macro args is a lambda or a block-in-args
                 * macro; leave those to the parser. */
                break;
            } else if (src[k] == '#' && (k == 0 || src[k - 1] == '\n')) {
                /* A preprocessor line inside the argument list means the
                 * parentheses may balance differently per #if branch; do not
                 * blank across it. */
                break;
            }
            k++;
        }
        if (close < 0 || !has_semicolon) {
            i = close > 0 ? close + 1 : i;
            continue;
        }
        if (!out) {
            out = (char *)cbm_arena_alloc(a, (size_t)len + 1);
            if (!out) {
                return NULL;
            }
            memcpy(out, src, (size_t)len);
            out[len] = '\0';
        }
        for (int b = start; b <= close; b++) {
            if (out[b] != '\n') {
                out[b] = ' ';
            }
        }
        i = close + 1;
    }
    return out;
}

/* ── Same-file duplicate definitions: the `variants` property ──────────────
 *
 * The graph keeps one node per qualified name. When one file defines a QN more
 * than once under one label -- both branches of an #if, a macro redefined per
 * platform, C++ overloads -- the node shows the winner's span and the other
 * definitions leave no trace. The member the graph keeps gets the group's
 * spans as CBMDefinition.variants (format in cbm.h), so the surviving node
 * carries them.
 *
 * C-preprocessor languages only (cbm_is_c_preprocessor_lang, the caller's
 * gate): conditional compilation is what the property describes. A repeated
 * QN elsewhere is a different matter -- a JSON file repeats one key thousands
 * of times -- and gets no list.
 *
 * Computed here from this file's defs alone: a pure function of the file,
 * hence deterministic, identical on the sequential and the parallel path, and
 * owned by the file under incremental re-extraction. Two defs with the same
 * span are one definition seen twice and count once; a group left with a
 * single span gets nothing. */

typedef struct {
    uint64_t key; /* hash of (QN, label) */
    uint32_t start;
    uint32_t end;
    int idx; /* index into result->defs */
} cbm_variant_ref_t;

static int cbm_variant_ref_cmp(const void *pa, const void *pb) {
    const cbm_variant_ref_t *a = (const cbm_variant_ref_t *)pa;
    const cbm_variant_ref_t *b = (const cbm_variant_ref_t *)pb;
    if (a->key != b->key) {
        return a->key < b->key ? -1 : 1;
    }
    if (a->start != b->start) {
        return a->start < b->start ? -1 : 1;
    }
    if (a->end != b->end) {
        return a->end < b->end ? -1 : 1;
    }
    return (a->idx > b->idx) - (a->idx < b->idx);
}

/* FNV-1a over the QN, a separator and the label. */
static uint64_t cbm_variant_key(const char *qn, const char *label) {
    uint64_t h = 1469598103934665603ULL;
    for (const char *p = qn; *p; p++) {
        h = (h ^ (unsigned char)*p) * 1099511628211ULL;
    }
    h = (h ^ 0xffU) * 1099511628211ULL;
    for (const char *p = label; *p; p++) {
        h = (h ^ (unsigned char)*p) * 1099511628211ULL;
    }
    return h;
}

/* refs[0..n) is one (QN, label) group in span order: give every member the
 * list of the group's distinct spans. */
static void cbm_variant_assign(CBMFileResult *result, const cbm_variant_ref_t *refs, int n) {
    enum { VARIANT_ENTRY_MAX = 40 }; /* ,{"start":4294967295,"end":4294967295} */
    int distinct = 0;
    for (int i = 0; i < n; i++) {
        if (i == 0 || refs[i].start != refs[i - 1].start || refs[i].end != refs[i - 1].end) {
            distinct++;
        }
    }
    if (distinct < 2) {
        return;
    }
    size_t cap = (size_t)distinct * VARIANT_ENTRY_MAX + 3;
    char *json = (char *)cbm_arena_alloc(&result->arena, cap);
    if (!json) {
        return;
    }
    size_t pos = 0;
    json[pos++] = '[';
    for (int i = 0; i < n; i++) {
        if (i > 0 && refs[i].start == refs[i - 1].start && refs[i].end == refs[i - 1].end) {
            continue;
        }
        int w = snprintf(json + pos, cap - pos, "%s{\"start\":%u,\"end\":%u}", pos > 1 ? "," : "",
                         refs[i].start, refs[i].end);
        if (w <= 0 || (size_t)w >= cap - pos) {
            return; /* cannot happen: cap covers the longest entry */
        }
        pos += (size_t)w;
    }
    json[pos++] = ']';
    json[pos] = '\0';
    /* Only the definition the graph keeps for this file carries the list: the
     * one with the largest start line (cbm_gbuf_upsert_node's same-file rule;
     * every member starting on that line, since arrival order breaks that
     * tie). Giving it to all n members would serialize an n-entry list n
     * times -- quadratic on a file that defines one name very often. */
    uint32_t last_start = refs[n - 1].start;
    for (int i = n - 1; i >= 0 && refs[i].start == last_start; i--) {
        result->defs.items[refs[i].idx].variants = json;
    }
}

static void cbm_mark_def_variants(CBMFileResult *result) {
    enum { VARIANT_STACK_REFS = 128 };
    int n = result->defs.count;
    if (n < 2) {
        return;
    }
    cbm_variant_ref_t stack[VARIANT_STACK_REFS];
    cbm_variant_ref_t *refs = stack;
    if (n > VARIANT_STACK_REFS) {
        refs = (cbm_variant_ref_t *)malloc((size_t)n * sizeof(*refs));
        if (!refs) {
            return;
        }
    }
    const CBMDefinition *defs = result->defs.items;
    int m = 0;
    for (int i = 0; i < n; i++) {
        if (defs[i].qualified_name && defs[i].label) {
            refs[m].key = cbm_variant_key(defs[i].qualified_name, defs[i].label);
            refs[m].start = defs[i].start_line;
            refs[m].end = defs[i].end_line;
            refs[m].idx = i;
            m++;
        }
    }
    qsort(refs, (size_t)m, sizeof(*refs), cbm_variant_ref_cmp);
    for (int i = 0; i < m;) {
        int j = i + 1;
        while (j < m && refs[j].key == refs[i].key) {
            j++;
        }
        /* [i, j) shares one key. That is one (QN, label) group unless two
         * keys collided, so split it by real equality, keeping span order. */
        int lo = i;
        while (j - i >= 2 && lo < j) {
            const CBMDefinition *lead = &defs[refs[lo].idx];
            int hi = lo + 1;
            for (int k = lo + 1; k < j; k++) {
                const CBMDefinition *d = &defs[refs[k].idx];
                if (strcmp(lead->qualified_name, d->qualified_name) == 0 &&
                    strcmp(lead->label, d->label) == 0) {
                    cbm_variant_ref_t moved = refs[k];
                    memmove(&refs[hi + 1], &refs[hi], (size_t)(k - hi) * sizeof(*refs));
                    refs[hi++] = moved;
                }
            }
            if (hi - lo >= 2) {
                cbm_variant_assign(result, &refs[lo], hi - lo);
            }
            lo = hi;
        }
        i = j;
    }
    if (refs != stack) {
        free(refs);
    }
}

/* ── First-branch projection rescue (C/C++/CUDA) ───────────────────────────
 *
 * The raw parse sees every #if branch at once. When branches split a brace
 * (`#ifndef X (a)) { #else (b)) { #endif`) or a directive sits inside an
 * expression, the braces stop balancing and an ERROR region swallows whole
 * functions: they get no node at all (curl ossl_connect_step2). The #961
 * rescue re-parses the preprocessed source, but with no build defines a
 * whole-file guard (`#ifdef USE_OPENSSL`) leaves nothing to parse. The
 * projection below needs no defines: every conditional group keeps exactly one
 * branch (the first; for `#if 0` the #else), so the kept text is one
 * consistent configuration the author wrote. Directive lines and dropped
 * branches become spaces with newlines kept, so every byte keeps its line and
 * column and a def found there needs no remapping. */

enum { CBM_PROJ_MAX_DEPTH = 64 };

typedef struct {
    uint8_t branch; /* index of the branch being scanned (0 = the #if part) */
    uint8_t keep;   /* branch that survives: 0, or 1 for `#if 0` */
} cbm_proj_frame_t;

/* Directive name after '#' and optional blanks, as [*name, *name + return). */
static int cbm_proj_directive(const char *p, const char *e, const char **name) {
    while (p < e && (*p == ' ' || *p == '\t')) {
        p++;
    }
    if (p >= e || *p != '#') {
        return 0;
    }
    p++;
    while (p < e && (*p == ' ' || *p == '\t')) {
        p++;
    }
    const char *n = p;
    while (p < e && isalpha((unsigned char)*p)) {
        p++;
    }
    *name = n;
    return (int)(p - n);
}

static bool cbm_proj_word_is(const char *n, int len, const char *w) {
    return (size_t)len == strlen(w) && strncmp(n, w, (size_t)len) == 0;
}

/* `#if 0` (the dead-code idiom): the condition is the single token 0. */
static bool cbm_proj_if_zero(const char *after, const char *e) {
    while (after < e && (*after == ' ' || *after == '\t')) {
        after++;
    }
    if (after >= e || *after != '0') {
        return false;
    }
    after++;
    while (after < e && (*after == ' ' || *after == '\t' || *after == '\r')) {
        after++;
    }
    return after >= e || (after + 1 < e && after[0] == '/' && (after[1] == '/' || after[1] == '*'));
}

/* Track block-comment state across one line, skipping string and char
 * literals, so a `#if` inside a block comment is not taken for a directive. */
static bool cbm_proj_scan_comments(const char *p, const char *e, bool in_comment) {
    while (p < e) {
        if (in_comment) {
            if (p + 1 < e && p[0] == '*' && p[1] == '/') {
                in_comment = false;
                p += 2;
                continue;
            }
            p++;
            continue;
        }
        if (*p == '"' || *p == '\'') {
            char q = *p++;
            while (p < e && *p != q) {
                p += (*p == '\\' && p + 1 < e) ? 2 : 1;
            }
            p++;
            continue;
        }
        if (p + 1 < e && p[0] == '/' && p[1] == '/') {
            return false;
        }
        if (p + 1 < e && p[0] == '/' && p[1] == '*') {
            in_comment = true;
            p += 2;
            continue;
        }
        p++;
    }
    return in_comment;
}

static void cbm_proj_blank(char *p, const char *e) {
    for (; p < e; p++) {
        if (*p != '\n') {
            *p = ' ';
        }
    }
}

/* Heap copy of `src` with the first-branch projection applied, or NULL when
 * the source has no conditional group (nothing to project), nests deeper than
 * CBM_PROJ_MAX_DEPTH, or allocation fails. Caller frees with free(). */
static char *cbm_first_branch_projection(const char *src, int len) {
    char *out = (char *)malloc((size_t)len + 1);
    if (!out) {
        return NULL;
    }
    memcpy(out, src, (size_t)len);
    out[len] = '\0';
    cbm_proj_frame_t frames[CBM_PROJ_MAX_DEPTH];
    int depth = 0;
    bool any_group = false;
    bool in_comment = false;
    bool continuation = false; /* previous conditional-directive line ended in '\' */
    const char *end = out + len;
    for (char *line = out; line < end;) {
        char *nl = (char *)memchr(line, '\n', (size_t)(end - line));
        char *eol = nl ? nl : (char *)end;
        bool active = true;
        for (int i = 0; i < depth && active; i++) {
            active = frames[i].branch == frames[i].keep;
        }
        bool blank = !active || continuation;
        bool was_continuation = continuation;
        continuation = false;
        const char *name = NULL;
        int nlen = (!in_comment && !was_continuation) ? cbm_proj_directive(line, eol, &name) : 0;
        bool conditional = false;
        if (nlen > 0) {
            if (cbm_proj_word_is(name, nlen, "if") || cbm_proj_word_is(name, nlen, "ifdef") ||
                cbm_proj_word_is(name, nlen, "ifndef")) {
                if (depth >= CBM_PROJ_MAX_DEPTH) {
                    free(out);
                    return NULL;
                }
                bool zero =
                    cbm_proj_word_is(name, nlen, "if") && cbm_proj_if_zero(name + nlen, eol);
                frames[depth].branch = 0;
                frames[depth].keep = zero ? 1 : 0;
                depth++;
                conditional = any_group = true;
            } else if (cbm_proj_word_is(name, nlen, "elif") ||
                       cbm_proj_word_is(name, nlen, "elifdef") ||
                       cbm_proj_word_is(name, nlen, "elifndef") ||
                       cbm_proj_word_is(name, nlen, "else")) {
                if (depth > 0 && frames[depth - 1].branch < UINT8_MAX) {
                    frames[depth - 1].branch++;
                }
                conditional = true;
            } else if (cbm_proj_word_is(name, nlen, "endif")) {
                if (depth > 0) {
                    depth--;
                }
                conditional = true;
            }
        }
        if (conditional) {
            blank = true;
            char *last = eol;
            while (last > line && (last[-1] == '\r' || last[-1] == ' ' || last[-1] == '\t')) {
                last--;
            }
            continuation = last > line && last[-1] == '\\';
        } else if (was_continuation) {
            char *last = eol;
            while (last > line && (last[-1] == '\r' || last[-1] == ' ' || last[-1] == '\t')) {
                last--;
            }
            continuation = last > line && last[-1] == '\\';
        }
        in_comment = cbm_proj_scan_comments(line, eol, in_comment);
        if (blank) {
            cbm_proj_blank(line, eol);
        }
        line = nl ? nl + 1 : (char *)end;
    }
    if (!any_group) {
        free(out);
        return NULL;
    }
    return out;
}

/* Only a parse that lost structure wholesale is worth a second parse: the raw
 * root is itself an ERROR, or one top-most error region spans this many lines.
 * Small local errors (a macro the grammar cannot read) are the common case —
 * about half the kernel's C files have one — and the projection cannot fix
 * them; the gate keeps the extra parse to ~1% of kernel C bytes (sampled). */
enum { CBM_PROJ_MIN_ERROR_LINES = 20 };

/* What the projection rescue adopts: a Function/Method def that overlaps a
 * raw ERROR region, whose QN no def already holds, whose name is on its first
 * raw line, whose span has definition syntax (the #961 gates), and that is no
 * artifact the rescue above corrected (#3335). */
typedef struct {
    CBMHashTable *held;      /* QNs already defined (raw pass + adopted so far) */
    const CBMDefArray *defs; /* the file's definitions, */
    int def_count;           /* those from before the projected walk */
    const cbm_error_regions_t *regs;
    const char *raw_source;
    int raw_len;
} cbm_rescue_gate_t;

/* True when the projected callable `d` is a raw artifact already corrected,
 * minted again because the projection keeps the export macro: the misread head
 * of a type that is there, or a def that is there on the same line with more of
 * its scope. A constructor on its class's own line is a member of that type,
 * not a misread head. */
static bool cbm_projected_def_is_corrected(const cbm_rescue_gate_t *g, const CBMDefinition *d) {
    for (int k = 0; k < g->def_count; k++) {
        const CBMDefinition *h = &g->defs->items[k];
        if (!h->qualified_name || !h->name || h->start_line == 0) {
            continue;
        }
        if (cbm_callable_misreads_type(d, h) &&
            !(d->parent_class && strcmp(d->parent_class, h->qualified_name) == 0)) {
            return true;
        }
        if (h->start_line == d->start_line && cbm_def_label_is_callable(h->label) &&
            strcmp(h->name, d->name) == 0 && !d->parent_class && h->parent_class) {
            return true;
        }
    }
    return false;
}

static bool cbm_rescue_adopts(const cbm_rescue_gate_t *g, const CBMDefinition *d) {
    if (!d->name || !d->qualified_name || !cbm_def_label_is_callable(d->label) ||
        cbm_ht_has(g->held, d->qualified_name)) {
        return false;
    }
    bool overlaps = false;
    for (int r = 0; r < g->regs->count && !overlaps; r++) {
        overlaps = d->start_line <= g->regs->ends[r] && d->end_line >= g->regs->starts[r];
    }
    return overlaps && cbm_def_head_contains(g->raw_source, g->raw_len, d) &&
           cbm_span_contains_callable_def(g->raw_source, g->raw_len, d->start_line, d->end_line,
                                          d->name) &&
           !cbm_projected_def_is_corrected(g, d);
}

/* The projected walk's function filter: a def the rescue would discard is not
 * worth its docstring, complexity and fingerprint. `held` only grows after
 * the walk, so a def passed here is checked again below. */
static bool cbm_rescue_keep_func_def(void *arg, const CBMDefinition *d) {
    return cbm_rescue_adopts((const cbm_rescue_gate_t *)arg, d);
}

/* Adopt from the projection only what the raw pass lost (cbm_rescue_adopts).
 * Everything else the projected walk produced is discarded. */
static void cbm_rescue_defs_from_projection(CBMExtractCtx *raw_ctx, const TSLanguage *ts_lang) {
    CBMFileResult *result = raw_ctx->result;
    if (!ts_node_has_error(raw_ctx->root)) {
        return;
    }
    cbm_error_regions_t regs = {};
    bool broken = strcmp(ts_node_type(raw_ctx->root), "ERROR") == 0;
    if (broken) {
        /* The whole file failed: every line is error territory. */
        regs.starts[0] = 1;
        regs.ends[0] = ts_node_end_point(raw_ctx->root).row + 1;
        regs.count = 1;
    } else {
        cbm_collect_error_regions(raw_ctx->root, &regs, raw_ctx->source, raw_ctx->source_len);
        for (int r = 0; r < regs.count && !broken; r++) {
            broken = regs.ends[r] >= regs.starts[r] + CBM_PROJ_MIN_ERROR_LINES;
        }
    }
    if (!broken) {
        return;
    }
    char *projected = cbm_first_branch_projection(raw_ctx->source, raw_ctx->source_len);
    if (!projected) {
        return;
    }
    TSParser *parser = get_thread_parser(ts_lang, raw_ctx->language);
    TSTree *tree = NULL;
    if (parser) {
        ts_parser_reset(parser);
        TSParseOptions opts = {};
        /* The projection keeps the raw source's length and line structure,
         * so it is parsed under the same terminated-last-line rule (#2078).
         * FORK: and with the same statement-bearing macro invocations blanked
         * as the raw parse (cbm_blank_statement_macros), so the two fixes
         * compose; offsets are unchanged either way. */
        const char *parse_src = projected;
        char *blanked = cbm_blank_statement_macros(raw_ctx->arena, projected, raw_ctx->source_len);
        if (blanked) {
            parse_src = blanked;
        }
        tree = cbm_parse_source(parser, parse_src, (uint32_t)raw_ctx->source_len, opts);
    }
    CBMHashTable *held = tree ? cbm_ht_create(CBM_SZ_256) : NULL;
    if (held) {
        for (int i = 0; i < result->defs.count; i++) {
            if (result->defs.items[i].qualified_name) {
                cbm_ht_set(held, result->defs.items[i].qualified_name, &result->defs.items[i]);
            }
        }
        CBMExtractCtx pctx = {
            .arena = raw_ctx->arena,
            .scratch = raw_ctx->scratch,
            .result = result,
            .source = projected,
            .source_len = raw_ctx->source_len,
            .language = raw_ctx->language,
            .project = raw_ctx->project,
            .rel_path = raw_ctx->rel_path,
            .module_qn = result->module_qn,
            .root = ts_tree_root_node(tree),
            .cpp_namespace_names =
                raw_ctx->language == CBM_LANG_C ? NULL : cbm_cpp_namespace_names(raw_ctx),
        };
        cbm_rescue_gate_t gate = {held,  &result->defs,   result->defs.count,
                                  &regs, raw_ctx->source, raw_ctx->source_len};
        pctx.keep_func_def = cbm_rescue_keep_func_def;
        pctx.keep_func_def_arg = &gate;
        int before = result->defs.count;
        cbm_extract_definitions_without_module(&pctx);
        int w = before;
        for (int i = before; i < result->defs.count; i++) {
            CBMDefinition *d = &result->defs.items[i];
            if (cbm_rescue_adopts(&gate, d)) {
                result->defs.items[w++] = *d;
                cbm_ht_set(held, result->defs.items[w - 1].qualified_name,
                           &result->defs.items[w - 1]);
            }
        }
        result->defs.count = w;
        cbm_ht_free(held);
    }
    if (tree) {
        ts_tree_delete(tree);
    }
    free(projected);
}

CBMFileResult *cbm_extract_file(const char *source, int source_len, CBMLanguage language,
                                const char *project, const char *rel_path, int64_t timeout_micros,
                                const char **extra_defines, const char **include_paths) {
    return cbm_extract_file_with_options(source, source_len, language, project, rel_path,
                                         timeout_micros, extra_defines, include_paths, nullptr);
}

CBMFileResult *cbm_extract_file_with_options(const char *source, int source_len,
                                             CBMLanguage language, const char *project,
                                             const char *rel_path, int64_t timeout_micros,
                                             const char **extra_defines, const char **include_paths,
                                             const CBMExtractOptions *options) {
    CBMFileResult *r = cbm_extract_file_impl(source, source_len, language, project, rel_path,
                                             timeout_micros, extra_defines, include_paths, options);
    cbm_index_mark_done(rel_path);
    return r;
}

/* ── Per-file LSP scratch arena ──────────────────────────────────── */

/* The per-file LSP resolvers build a whole type registry for the file — the
 * single largest thing in a full index's memory (etcd 891 MB of 1127, django
 * 1584 of 2531, rocksdb 762 of 2143, measured with CBM_MEM_PROFILE=1). All of
 * it used to land in result->arena, which the pipeline holds until the end of
 * the resolve phase, even though the only things the resolvers leave behind
 * are entries appended to result->resolved_calls, result->calls (Python and
 * Rust synthetic calls) and result->defs (the Python and Kotlin builtin
 * injections). Give them a scratch arena instead, copy those entries onto the
 * durable arena, and throw the registry away with the file.
 *
 * The copy is driven by pointer ownership rather than by knowing which
 * resolver wrote what: anything that points inside the scratch arena is
 * duplicated, anything else (durable-arena strings, source slices, string
 * literals) is left exactly as it is. */

static bool arena_owns(const CBMArena *a, const void *p) {
    return cbm_arena_contains(a, p) != 0;
}

/* Never returns the scratch pointer and never returns NULL for a non-NULL
 * input: on allocation failure it degrades to the empty string, which loses a
 * property rather than leaving a dangling read behind. */
static const char *reloc_str(CBMArena *dst, const CBMArena *scratch, const char *s) {
    if (!s || !arena_owns(scratch, s)) {
        return s;
    }
    const char *copy = cbm_arena_strdup(dst, s);
    return copy ? copy : "";
}

/* NULL-terminated arrays of strings (CBMDefinition::decorators and friends).
 * Both the array block and its elements can live in the scratch. */
static const char **reloc_str_array(CBMArena *dst, const CBMArena *scratch, const char **arr) {
    if (!arr) {
        return NULL;
    }
    int n = 0;
    while (arr[n]) {
        n++;
    }
    const char **out = arr;
    if (arena_owns(scratch, arr)) {
        out = (const char **)cbm_arena_alloc(dst, (size_t)(n + 1) * sizeof(*out));
        if (!out) {
            return NULL;
        }
        out[n] = NULL;
    }
    for (int i = 0; i < n; i++) {
        out[i] = reloc_str(dst, scratch, arr[i]);
    }
    return out;
}

static void reloc_definition(CBMArena *dst, const CBMArena *scratch, CBMDefinition *d) {
    d->name = reloc_str(dst, scratch, d->name);
    d->qualified_name = reloc_str(dst, scratch, d->qualified_name);
    d->label = reloc_str(dst, scratch, d->label);
    d->file_path = reloc_str(dst, scratch, d->file_path);
    d->signature = reloc_str(dst, scratch, d->signature);
    d->return_type = reloc_str(dst, scratch, d->return_type);
    d->receiver = reloc_str(dst, scratch, d->receiver);
    d->docstring = reloc_str(dst, scratch, d->docstring);
    d->parent_class = reloc_str(dst, scratch, d->parent_class);
    d->route_path = reloc_str(dst, scratch, d->route_path);
    d->route_method = reloc_str(dst, scratch, d->route_method);
    d->structural_profile = reloc_str(dst, scratch, d->structural_profile);
    d->body_tokens = reloc_str(dst, scratch, d->body_tokens);
    d->variants = reloc_str(dst, scratch, d->variants);
    d->generated = reloc_str(dst, scratch, d->generated);
    d->client_route_path = reloc_str(dst, scratch, d->client_route_path);
    d->value_type = reloc_str(dst, scratch, d->value_type);
    d->go_embedded = reloc_str(dst, scratch, d->go_embedded);
    d->go_type_params = reloc_str(dst, scratch, d->go_type_params);
    d->grpc_service = reloc_str(dst, scratch, d->grpc_service);
    d->uncertain = reloc_str(dst, scratch, d->uncertain);
    d->decorators = reloc_str_array(dst, scratch, d->decorators);
    d->base_classes = reloc_str_array(dst, scratch, d->base_classes);
    d->param_names = reloc_str_array(dst, scratch, d->param_names);
    d->param_types = reloc_str_array(dst, scratch, d->param_types);
    d->return_types = reloc_str_array(dst, scratch, d->return_types);
    if (d->fingerprint && d->fingerprint_k > 0 && arena_owns(scratch, d->fingerprint)) {
        size_t bytes = (size_t)d->fingerprint_k * sizeof(*d->fingerprint);
        uint32_t *copy = (uint32_t *)cbm_arena_alloc(dst, bytes);
        if (copy) {
            memcpy(copy, d->fingerprint, bytes);
            d->fingerprint = copy;
        } else {
            d->fingerprint = NULL;
            d->fingerprint_k = 0;
        }
    }
}

static void reloc_call(CBMArena *dst, const CBMArena *scratch, CBMCall *c) {
    c->callee_name = reloc_str(dst, scratch, c->callee_name);
    c->enclosing_func_qn = reloc_str(dst, scratch, c->enclosing_func_qn);
    c->first_string_arg = reloc_str(dst, scratch, c->first_string_arg);
    c->second_arg_name = reloc_str(dst, scratch, c->second_arg_name);
    if (c->args && c->arg_count > 0 && arena_owns(scratch, c->args)) {
        size_t bytes = (size_t)c->arg_count * sizeof(*c->args);
        auto *copy = (CBMCallArg *)cbm_arena_alloc(dst, bytes);
        if (copy) {
            memcpy(copy, c->args, bytes);
        } else {
            c->arg_count = 0;
        }
        c->args = copy;
    }
    for (int i = 0; i < c->arg_count; i++) {
        c->args[i].expr = reloc_str(dst, scratch, c->args[i].expr);
        c->args[i].value = reloc_str(dst, scratch, c->args[i].value);
        c->args[i].keyword = reloc_str(dst, scratch, c->args[i].keyword);
    }
}

#ifdef CBM_ENABLE_TEST_SEAMS
void cbm_test_relocate_call(CBMArena *dst, const CBMArena *scratch, CBMCall *call) {
    reloc_call(dst, scratch, call);
}
#endif

static void reloc_resolved_call(CBMArena *dst, const CBMArena *scratch, CBMResolvedCall *rc) {
    rc->caller_qn = reloc_str(dst, scratch, rc->caller_qn);
    rc->callee_qn = reloc_str(dst, scratch, rc->callee_qn);
    rc->strategy = reloc_str(dst, scratch, rc->strategy);
    rc->reason = reloc_str(dst, scratch, rc->reason);
}

/* A push that overflows the array reallocates the whole block from whichever
 * arena it was handed, so an array the LSP grew now lives in the scratch —
 * including the entries that were already there. Move the block first, then
 * fix up the entries the LSP added. */
#define RELOC_ARRAY_BLOCK(arr, dst, scratch)                                                  \
    do {                                                                                      \
        if ((arr)->items && (arr)->cap > 0 && arena_owns((scratch), (arr)->items)) {          \
            void *moved = cbm_arena_alloc((dst), (size_t)(arr)->cap * sizeof(*(arr)->items)); \
            if (moved) {                                                                      \
                memcpy(moved, (arr)->items, (size_t)(arr)->count * sizeof(*(arr)->items));    \
                (arr)->items = (__typeof__((arr)->items))moved;                               \
            } else {                                                                          \
                (arr)->count = 0; /* never leave the array pointing into the scratch */       \
                (arr)->cap = 0;                                                               \
                (arr)->items = NULL;                                                          \
            }                                                                                 \
        }                                                                                     \
    } while (0)

/* Move everything the per-file LSP left in `result` off `scratch` and onto
 * `dst`, so `scratch` can be destroyed. The *_before counts mark where each
 * array stood when the LSP started: entries below them were built by the
 * extractors on `dst` and need no field fix-up. */
static void lsp_scratch_reclaim(CBMFileResult *result, CBMArena *dst, const CBMArena *scratch,
                                int defs_before, int calls_before, int resolved_before) {
    RELOC_ARRAY_BLOCK(&result->defs, dst, scratch);
    RELOC_ARRAY_BLOCK(&result->calls, dst, scratch);
    RELOC_ARRAY_BLOCK(&result->resolved_calls, dst, scratch);
    RELOC_ARRAY_BLOCK(&result->field_refs, dst, scratch);

    for (int i = defs_before; i < result->defs.count; i++) {
        reloc_definition(dst, scratch, &result->defs.items[i]);
    }
    for (int i = calls_before; i < result->calls.count; i++) {
        reloc_call(dst, scratch, &result->calls.items[i]);
    }
    for (int i = resolved_before; i < result->resolved_calls.count; i++) {
        reloc_resolved_call(dst, scratch, &result->resolved_calls.items[i]);
    }
    /* Field-owner rows (C LSP): reloc_str leaves a string that is not in
     * the scratch alone, so rows from an earlier pass are untouched. */
    for (int i = 0; i < result->field_refs.count; i++) {
        reloc_resolved_call(dst, scratch, &result->field_refs.items[i]);
    }
}

/* Initial block for the per-file traversal scratch arena. Upstream measured
 * arena_grow on a 14k-file TypeScript tree: it fires on one file in 12,000 at
 * both this size and at 1 MB, and on most files at 256 KB, where the two
 * channel walks alone are exactly 262144 bytes. 512 KB is also exactly
 * mimalloc's MI_LARGE_MAX_OBJ_SIZE, so the block is still bin-allocated. */
enum { CBM_EXTRACT_SCRATCH_BLOCK = CBM_SZ_512 * CBM_SZ_1K };

/* The #1735 value-row exclusion is always on. Test builds can turn it off for
 * one file (CBM_TEST_SQL_FULL_PARSE_ON=<rel_path substring>) so a test can
 * compare the excluded parse against the full one on the same source. */
static bool cbm_sql_values_exclusion_on(const char *rel_path) {
#ifdef CBM_ENABLE_TEST_SEAMS
    const char *full_on = getenv("CBM_TEST_SQL_FULL_PARSE_ON");
    if (full_on && full_on[0] && rel_path && strstr(rel_path, full_on)) {
        return false;
    }
#else
    (void)rel_path;
#endif
    return true;
}

/* ── Innermost enclosing Function/Method per call (#1527) ──────────────
 * The call-context metrics attribute each call to the Function/Method def with
 * the SMALLEST line span containing the call's line, ties to the lowest def
 * index. Scanning every def for every call made that O(calls x defs) per file
 * -- quadratic in file size, the largest single cost on a module with
 * thousands of methods. The sweep below gives the identical answer in
 * O((calls + defs) log defs): calls in line order, candidates entering a
 * min-heap keyed (span, index) once their start line is reached and leaving it
 * lazily once their end line has passed -- lines only grow, so a def that has
 * ended never contains a later call. The heap top is then the smallest
 * (span, index) among the defs that contain the line. */
static bool enclosing_is_callable(const CBMDefinition *d) {
    return d->name && d->label &&
           (strcmp(d->label, "Function") == 0 || strcmp(d->label, "Method") == 0);
}

/* The reference answer for one line (and the path when the sweep's arrays
 * cannot be allocated). */
static int cbm_enclosing_callable_scan(const CBMFileResult *result, int line) {
    int best = -1;
    int best_span = -1;
    for (int di = 0; di < result->defs.count; di++) {
        const CBMDefinition *d = &result->defs.items[di];
        CBM_LSP_WORK(1);
        if (!enclosing_is_callable(d)) {
            continue;
        }
        if ((int)d->start_line <= line && line <= (int)d->end_line) {
            int span = (int)d->end_line - (int)d->start_line;
            if (best < 0 || span < best_span) {
                best_span = span;
                best = di;
            }
        }
    }
    return best;
}

/* Heap order: smaller span first, then smaller def index. */
static bool enclosing_heap_less(const CBMFileResult *r, int a, int b) {
    const CBMDefinition *da = &r->defs.items[a];
    const CBMDefinition *db = &r->defs.items[b];
    int sa = (int)da->end_line - (int)da->start_line;
    int sb = (int)db->end_line - (int)db->start_line;
    return sa != sb ? sa < sb : a < b;
}

static void enclosing_heap_push(const CBMFileResult *r, int *heap, int *n, int di) {
    int i = (*n)++;
    heap[i] = di;
    while (i > 0) {
        int parent = (i - 1) / 2;
        CBM_LSP_WORK(1);
        if (!enclosing_heap_less(r, heap[i], heap[parent])) {
            break;
        }
        std::swap(heap[i], heap[parent]);
        i = parent;
    }
}

static void enclosing_heap_pop(const CBMFileResult *r, int *heap, int *n) {
    heap[0] = heap[--(*n)];
    int i = 0;
    for (;;) {
        int l = (2 * i) + 1;
        int m = i;
        CBM_LSP_WORK(1);
        if (l < *n && enclosing_heap_less(r, heap[l], heap[m])) {
            m = l;
        }
        if (l + 1 < *n && enclosing_heap_less(r, heap[l + 1], heap[m])) {
            m = l + 1;
        }
        if (m == i) {
            break;
        }
        std::swap(heap[i], heap[m]);
        i = m;
    }
}

/* enclosing[ci] = innermost Function/Method def index for call ci, or -1.
 * Returns NULL when the working arrays cannot be allocated; the caller then
 * asks cbm_enclosing_callable_scan per call (same answer, old cost). Plain
 * malloc and std::sort over raw arrays: never throws. */
static int *cbm_enclosing_callables(const CBMFileResult *result, int call_count) {
    int def_count = result->defs.count;
    if (call_count <= 0) {
        return NULL;
    }
    size_t call_bytes = (size_t)call_count * sizeof(int);
    size_t def_bytes = (size_t)(def_count > 0 ? def_count : 1) * sizeof(int);
    int *enclosing = static_cast<int *>(malloc(call_bytes));
    int *call_order = static_cast<int *>(malloc(call_bytes));
    int *cands = static_cast<int *>(malloc(def_bytes));
    int *heap = static_cast<int *>(malloc(def_bytes));
    if (!enclosing || !call_order || !cands || !heap) {
        free(enclosing);
        free(call_order);
        free(cands);
        free(heap);
        return NULL;
    }
    int ncand = 0;
    for (int di = 0; di < def_count; di++) {
        if (enclosing_is_callable(&result->defs.items[di])) {
            cands[ncand++] = di;
        }
    }
    for (int ci = 0; ci < call_count; ci++) {
        call_order[ci] = ci;
        enclosing[ci] = -1;
    }
    const CBMDefinition *defs = result->defs.items;
    const CBMCall *calls = result->calls.items;
    std::sort(cands, cands + ncand, [defs](int a, int b) {
        uint32_t la = defs[a].start_line;
        uint32_t lb = defs[b].start_line;
        return la != lb ? la < lb : a < b;
    });
    std::sort(call_order, call_order + call_count, [calls](int a, int b) {
        int la = calls[a].start_line;
        int lb = calls[b].start_line;
        return la != lb ? la < lb : a < b;
    });

    int heap_n = 0;
    int next = 0;
    for (int k = 0; k < call_count; k++) {
        int ci = call_order[k];
        int line = calls[ci].start_line;
        while (next < ncand && (int)defs[cands[next]].start_line <= line) {
            enclosing_heap_push(result, heap, &heap_n, cands[next++]);
        }
        while (heap_n > 0 && (int)defs[heap[0]].end_line < line) {
            enclosing_heap_pop(result, heap, &heap_n);
        }
        enclosing[ci] = heap_n > 0 ? heap[0] : -1;
    }
    free(call_order);
    free(cands);
    free(heap);
    return enclosing;
}

#ifdef CBM_ENABLE_TEST_SEAMS
int cbm_test_enclosing_sweep_mismatches(const CBMFileResult *result) {
    int *enclosing = cbm_enclosing_callables(result, result->calls.count);
    if (!enclosing) {
        return result->calls.count > 0 ? -1 : 0;
    }
    int mismatches = 0;
    for (int ci = 0; ci < result->calls.count; ci++) {
        int line = result->calls.items[ci].start_line;
        if (line > 0 && enclosing[ci] != cbm_enclosing_callable_scan(result, line)) {
            mismatches++;
        }
    }
    free(enclosing);
    return mismatches;
}
#endif

/* ── #include lookup of the preprocessed pass (upstream 0fe36012, #2993) ──
 * Quoted #include names of the C-family second pass resolve against the
 * indexed repository root: preprocessor.cpp hands over a normalised,
 * root-relative name, and the header is read only when it is part of the tree
 * the way discovery sees the tree -- every component below the root a
 * directory or a regular file, none a symlink or junction (discovery skips
 * those), within the per-file size cap. Paths are UTF-8, opened through
 * cbm_fopen. Nothing here depends on the process working directory. */
typedef struct {
    const char *root;
} cbm_include_tree_t;

/* True when every component of `path` after its first `root_len` bytes is a
 * directory, the last one a regular file; *size receives that file's size. */
static bool include_path_in_tree(char *path, size_t root_len, int64_t *size) {
    char *component = path + root_len;
    for (;;) {
        char *slash = strchr(component, '/');
        if (slash) {
            *slash = '\0';
        }
        bool ok = !cbm_is_link(path) && (slash ? cbm_is_dir(path) : cbm_is_regular_file(path));
        cbm_stat_t st;
        if (ok && !slash) {
            ok = cbm_stat(path, &st) == 0;
        }
        if (slash) {
            *slash = '/';
        }
        if (!ok) {
            return false;
        }
        if (!slash) {
            *size = (int64_t)st.st_size;
            return true;
        }
        component = slash + 1;
    }
}

static char *include_tree_read(const void *userdata, const char *rel_path, size_t *out_len) {
    const cbm_include_tree_t *tree = (const cbm_include_tree_t *)userdata;
    size_t root_len = strlen(tree->root);
    bool sep = root_len > 0 && tree->root[root_len - 1] != '/' && tree->root[root_len - 1] != '\\';
    char path[CBM_SZ_4K];
    int written = snprintf(path, sizeof(path), "%s%s%s", tree->root, sep ? "/" : "", rel_path);
    if (!rel_path[0] || written < 0 || (size_t)written >= sizeof(path)) {
        return NULL;
    }
    int64_t size = 0;
    if (!include_path_in_tree(path, root_len + (sep ? 1 : 0), &size) || size < 0 ||
        size > (int64_t)cbm_max_file_bytes()) {
        return NULL;
    }
    FILE *f = cbm_fopen(path, "rb");
    if (!f) {
        return NULL;
    }
    char *data = (char *)malloc((size_t)size + 1);
    size_t got = data && size > 0 ? fread(data, 1, (size_t)size, f) : 0;
    (void)fclose(f);
    if (data) {
        data[got] = '\0';
        *out_len = got;
    }
    return data;
}

static void include_tree_release(const void *userdata, char *data) {
    (void)userdata;
    free(data);
}

/* FORK: compile_commands.json -I/-isystem directories (pass_compile_commands,
 * absolute) become root-relative include directories for the lookup when they
 * lie inside `root`; a relative one is read as root-relative. Directories
 * outside the root resolve nothing, like every other name outside the tree.
 * NULL-terminated, in `a`; NULL when none remain. */
static const char **include_dirs_in_tree(CBMArena *a, const char *root,
                                         const char **include_paths) {
    if (!root || !root[0] || !include_paths || !include_paths[0]) {
        return NULL;
    }
    size_t root_len = strlen(root);
    while (root_len > 1 && (root[root_len - 1] == '/' || root[root_len - 1] == '\\')) {
        root_len--;
    }
    int n = 0;
    while (include_paths[n]) {
        n++;
    }
    const char **dirs = (const char **)cbm_arena_alloc(a, (size_t)(n + 1) * sizeof(*dirs));
    if (!dirs) {
        return NULL;
    }
    int kept = 0;
    for (int i = 0; i < n; i++) {
        const char *p = include_paths[i];
        if (!p || !p[0]) {
            continue;
        }
        if (p[0] != '/' && !(p[0] && p[1] == ':')) {
            dirs[kept++] = p; /* relative: root-relative */
        } else if (strncmp(p, root, root_len) == 0 && (p[root_len] == '\0' || p[root_len] == '/')) {
            dirs[kept++] = p[root_len] ? p + root_len + 1 : "";
        }
    }
    dirs[kept] = NULL;
    return kept ? dirs : NULL;
}

/* The grammars built on tree-sitter-c: C, C++, CUDA, Objective-C, GLSL, HLSL,
 * ISPC and Slang (C# has no backslash line splices). */
static bool c_splice_lang(CBMLanguage language) {
    return language == CBM_LANG_C || language == CBM_LANG_CPP || language == CBM_LANG_CUDA ||
           language == CBM_LANG_OBJC || language == CBM_LANG_GLSL || language == CBM_LANG_HLSL ||
           language == CBM_LANG_ISPC || language == CBM_LANG_SLANG;
}

/* #1546: these grammars read a backslash line splice inside a string literal
 * as an escape_sequence, `\` plus one character. With CRLF line endings that
 * character is the CR, the LF then ends the literal, and the rest of the
 * function, often the rest of the file, becomes one ERROR region.
 * Each `\` CR LF becomes space `\` LF: the same length, the line break in the
 * same place, so offsets and line numbers still refer to the file on disk and
 * the next line is byte-identical. Copied only when a splice is found. The
 * cross-file C/C++ LSP pass reads the file again and applies it too. */
const char *cbm_c_mask_crlf_splices(CBMArena *a, const char *source, int source_len) {
    if (!a || !source) {
        return source;
    }
    char *out = NULL;
    for (int i = 0; i + PAIR_LEN < source_len; i++) {
        if (source[i] != '\\' || source[i + SKIP_ONE] != '\r' || source[i + PAIR_LEN] != '\n') {
            continue;
        }
        if (!out) {
            out = (char *)cbm_arena_alloc(a, (size_t)source_len + SKIP_ONE);
            if (!out) {
                return source;
            }
            memcpy(out, source, (size_t)source_len);
            out[source_len] = '\0';
        }
        out[i] = ' ';
        out[i + SKIP_ONE] = '\\';
        i += PAIR_LEN;
    }
    return out ? out : source;
}

/* The raw view's GoogleTest definitions (recorded by the def walk), sorted, the
 * preprocessor's line map, and the index of the preprocessed view's top-level
 * definitions that map onto them, for that view of the same file. NULL when
 * the raw view named no test or the map is missing. */
static const CBMTestSpanMap *pp_test_span_map(CBMTestSpanMap *map, CBMExtractCtx *raw,
                                              const CBMPreprocessedSource *pp, TSNode pp_root,
                                              const char (*export_cands)[CBM_EXPORT_MACRO_NAME_MAX],
                                              int export_cand_count) {
    if (export_cand_count > 0) {
        /* #1989: a raw definition named after an export macro (`MOD_API`) is a
         * misparse the rescue below replaces by the expanded definition at the
         * same span; that span must not name the expanded body. (The rescue's
         * other replacements -- a type for a raw callable, a flat copy for a
         * mis-nested twin -- either own no top-level expanded function or move
         * the calls through its requalify rules.) */
        int kept = 0;
        for (int i = 0; i < raw->test_span_count; i++) {
            const CBMTestSpan *span = &raw->test_spans[i];
            const char *dot = span->qualified_name ? strrchr(span->qualified_name, '.') : NULL;
            const char *leaf = dot ? dot + 1 : span->qualified_name;
            bool candidate = false;
            for (int c = 0; !span->test && leaf && c < export_cand_count && !candidate; c++) {
                candidate = strcmp(leaf, export_cands[c]) == 0;
            }
            if (!candidate) {
                raw->test_spans[kept++] = *span;
            }
        }
        raw->test_span_count = kept;
    }
    if (raw->test_span_count <= 0 || !pp->original_line_by_expanded_line ||
        !pp->belongs_to_main_file) {
        return NULL;
    }
    cbm_test_spans_sort(raw->test_spans, raw->test_span_count);
#ifdef CBM_ENABLE_TEST_SEAMS
    cbm_test_span_test_count((uint64_t)raw->test_span_count);
#endif
    *map = CBMTestSpanMap{raw->test_spans,
                          raw->test_span_count,
                          pp->original_line_by_expanded_line,
                          pp->belongs_to_main_file,
                          pp->expanded_line_count,
                          NULL,
                          0};
    cbm_test_span_index_view(map, raw->scratch ? raw->scratch : raw->arena, pp_root);
    return map;
}

/* The lines a tree reads as errors, as the parse-coverage report counts them:
 * a root that is itself ERROR is the whole file, and a region past the cap
 * counts one. */
static uint64_t groovy_error_lines(TSTree *tree, const char *source, int source_len) {
    TSNode root = ts_tree_root_node(tree);
    if (strcmp(ts_node_type(root), "ERROR") == 0) {
        return cbm_newline_line_count(source, source_len);
    }
    cbm_error_regions_t regions = {};
    cbm_collect_error_regions(root, &regions, source, source_len);
    uint64_t lines = (uint64_t)regions.dropped;
    for (int i = 0; i < regions.count; i++) {
        lines += (uint64_t)(regions.ends[i] - regions.starts[i]) + 1;
    }
    return lines;
}

/* Groovy: tree-sitter-groovy reads a doc comment (one opened by a slash and
 * two stars) as a groovy_doc node, which its grammar admits only in some
 * places. Before a class member it is a syntax error that can cost the class
 * and every member after it, when the comment text does not end in a period
 * (`{@inheritDoc}`). As a plain block comment it parses. The view replaces the
 * second star of each such opener with a space: same length, so every byte
 * offset and point is the source's own, and node text, read from the real
 * source, keeps the doc opener (docstrings stay doc comments). An opener
 * followed at once by a slash is the empty comment and is left alone. Returns
 * `source` when nothing changes. */
static const char *groovy_mask_doc_comments(CBMArena *a, const char *source, int source_len) {
    char *view = NULL;
    for (int i = 0; i + 2 < source_len; i++) {
        if (source[i] != '/' || source[i + 1] != '*' || source[i + 2] != '*' ||
            (i + 3 < source_len && source[i + 3] == '/')) {
            continue;
        }
        if (!view) {
            view = (char *)cbm_arena_alloc(a, (size_t)source_len + 1);
            if (!view) {
                return source;
            }
            memcpy(view, source, (size_t)source_len);
            view[source_len] = '\0';
        }
        view[i + 2] = ' ';
    }
    return view ? view : source;
}

/* Re-parse a Groovy file that has errors through that view, and keep the
 * re-parse only when it reads fewer error lines. It shares the first parse's
 * budget (`opts`), so a file near its budget keeps the first tree. */
static TSTree *groovy_retry_doc_parse(CBMArena *a, TSParser *parser, TSTree *tree,
                                      CBMLanguage language, const char *source, int source_len,
                                      TSParseOptions opts) {
    if (!tree || language != CBM_LANG_GROOVY || !ts_node_has_error(ts_tree_root_node(tree))) {
        return tree;
    }
    const char *view = groovy_mask_doc_comments(a, source, source_len);
    if (view == source) {
        return tree;
    }
    ts_parser_reset(parser);
    TSTree *retry = cbm_parse_source(parser, view, (uint32_t)source_len, opts);
    if (retry && groovy_error_lines(retry, view, source_len) <
                     groovy_error_lines(tree, source, source_len)) {
        ts_tree_delete(tree);
        return retry;
    }
    if (retry) {
        ts_tree_delete(retry);
    }
    return tree;
}

/* Mark the C++ definitions a parse error may have distorted (cbm.h
 * CBMDefinition.uncertain): each whose lines overlap an ERROR or MISSING region
 * of the raw parse, and everything inside a type marked so, by line or by
 * qualified name. With more regions than are recorded, all of them. */
static void cbm_mark_uncertain_defs(CBMFileResult *result, TSNode root, const char *source,
                                    int source_len) {
    if (result->defs.count <= 0 || !ts_node_has_error(root)) {
        return;
    }
    static const char parse[] = "parse";
    cbm_error_regions_t regs = {};
    if (strcmp(ts_node_type(root), "ERROR") == 0) {
        cbm_error_regions_push(&regs, root);
    } else {
        cbm_collect_error_regions(root, &regs, source, source_len);
    }
    std::vector<const CBMDefinition *> types;
    std::unordered_set<std::string_view> type_names;
    for (int i = 0; i < result->defs.count; i++) {
        CBMDefinition *d = &result->defs.items[i];
        bool hit = regs.dropped > 0;
        for (int r = 0; r < regs.count && !hit; r++) {
            hit = d->start_line <= regs.ends[r] && d->end_line >= regs.starts[r];
        }
        if (!hit) {
            continue;
        }
        d->uncertain = parse;
        if (d->qualified_name && cbm_label_is_type_like(d->label)) {
            types.push_back(d);
            type_names.insert(d->qualified_name);
        }
    }
    if (types.empty()) {
        return;
    }
    /* Disjoint line ranges of the marked types, for one lookup a definition. */
    std::ranges::sort(types, {}, &CBMDefinition::start_line);
    std::vector<std::pair<uint32_t, uint32_t>> spans;
    for (const CBMDefinition *t : types) {
        if (!spans.empty() && t->start_line <= spans.back().second) {
            spans.back().second = std::max(spans.back().second, (uint32_t)t->end_line);
        } else {
            spans.emplace_back(t->start_line, t->end_line);
        }
    }
    for (int i = 0; i < result->defs.count; i++) {
        CBMDefinition *d = &result->defs.items[i];
        if (d->uncertain) {
            continue;
        }
        auto after = std::ranges::upper_bound(spans, (uint32_t)d->start_line, {},
                                              &std::pair<uint32_t, uint32_t>::first);
        bool inside = after != spans.begin() && std::prev(after)->second >= d->start_line;
        std::string_view qn = d->qualified_name ? d->qualified_name : "";
        for (size_t dot = qn.rfind('.'); !inside && dot != std::string_view::npos && dot > 0;
             dot = qn.rfind('.', dot - 1)) {
            inside = type_names.count(qn.substr(0, dot)) != 0;
        }
        if (inside) {
            d->uncertain = parse;
        }
    }
}

static CBMFileResult *extract_file_impl_body(const char *source, int source_len,
                                             CBMLanguage language, const char *project,
                                             const char *rel_path, int64_t timeout_micros,
                                             const char **extra_defines, const char **include_paths,
                                             const CBMExtractOptions *options, CBMArena *scratch) {
    // Allocate result on heap (arena inside for all string data)
    enum { SINGLE = 1 };
    CBMFileResult *result = (CBMFileResult *)calloc(SINGLE, sizeof(CBMFileResult));
    if (!result) {
        return NULL;
    }

    /* Working arena for the whole of this file's extraction. It is this
     * thread's parked arena when there is one (rewound: the pages stay
     * mapped), and cbm_result_compact hands it back at the end. */
    cbm_work_arena_take(&result->arena);
    CBMArena *a = &result->arena;

    /* Crash-quarantine hard guard (Stage 3c): a file the supervisor pinned as a
     * crasher must NEVER be parsed again. Return a clean empty result BEFORE the
     * marker write and fault injector so no pass (including sequential re-extract
     * passes that miss the result cache) can crash on it. The pipeline extract
     * loops separately record it as a phase="crash" skip. Checked before the
     * marker so quarantined files never overwrite it — the marker keeps pointing
     * at the real (non-quarantined) file being processed when a crash hits. */
    if (cbm_index_is_quarantined(rel_path)) {
        return result;
    }

    cbm_index_mark_start(rel_path);
    cbm_test_fault_inject(rel_path);

    // Get language spec
    const CBMLangSpec *spec = cbm_lang_spec(language);
    if (!spec) {
        result->has_error = true;
        result->error_msg = cbm_arena_strdup(a, "unsupported language");
        return result;
    }

    // Get tree-sitter language
    const TSLanguage *ts_lang = cbm_ts_language(language);
    if (!ts_lang) {
        result->has_error = true;
        result->error_msg = cbm_arena_strdup(a, "no tree-sitter grammar");
        return result;
    }

    /* #1546: a C-family `\` CR LF line splice is read as LF reads it. Every
     * consumer below (the parse, node text, the preprocessed second view, the
     * per-file LSP) sees these bytes; length and line breaks are unchanged. */
    if (c_splice_lang(language)) {
        source = cbm_c_mask_crlf_splices(a, source, source_len);
    }

    // Get thread-local parser (reused across files on same thread)
    TSParser *parser = get_thread_parser(ts_lang, language);
    if (!parser) {
        result->has_error = true;
        result->error_msg = cbm_arena_strdup(a, "parser alloc failed");
        return result;
    }

    // Reset parser state from any previous parse (cancellation flags etc.)
    ts_parser_reset(parser);

    uint64_t t0 = now_ns();
    uint64_t cpu_start_ns = cbm_thread_cpu_time_ns();

    // C/C++: parse a copy with statement-bearing macro invocations blanked
    // (same byte offsets), so one unparseable macro does not swallow every
    // declaration after it. See cbm_blank_statement_macros.
    const char *parse_source = source;
    if (language == CBM_LANG_C || language == CBM_LANG_CPP || language == CBM_LANG_CUDA) {
        char *blanked = cbm_blank_statement_macros(a, source, source_len);
        if (blanked) {
            parse_source = blanked;
        }
    }

    /* #1735: a SQL data dump's literal-only INSERT rows carry no graph content
     * but dominate its parse (a full tree per row until the budget gives up and
     * the whole file, tables included, is skipped as "parse timeout"). Parse a
     * copy with those rows blanked; offsets and positions of everything kept
     * are unchanged. Freed right after the parse: nothing reads the copy. */
    char *sql_blanked = nullptr;
    // cppcheck-suppress knownConditionTrueFalse ; false only in CBM_ENABLE_TEST_SEAMS builds
    if (language == CBM_LANG_SQL && cbm_sql_values_exclusion_on(rel_path) && source_len > 0) {
        sql_blanked = cbm_sql_blank_literal_rows(source, (uint32_t)source_len);
        if (sql_blanked) {
            parse_source = sql_blanked;
        }
    }

    // Timeout options for parse_with_options

    TSParseOptions opts = {0};
    CBMParseBudget budget = {0, 0, 0}; // cppcheck-suppress unreadVariable
    uint64_t budget_ns = 0;
    if (timeout_micros > 0) {
        budget_ns = (uint64_t)timeout_micros * USEC_TO_NSEC;
        // Descheduling burns wall time but not CPU: gate on this thread's CPU
        // time so a starved-but-parseable file is not abandoned, with a generous
        // wall ceiling as a backstop against a genuinely spinning/stuck parse.
        budget.cpu_deadline_ns = cbm_thread_cpu_time_ns() + budget_ns;
        /* now_ns() >= t0, so CPU spent since the deadline was set is at most
         * wall elapsed since t0: the CPU deadline cannot pass before this. */
        budget.cpu_idle_until_ns = t0 + budget_ns;
        budget.wall_ceiling_ns = t0 + budget_ns * (uint64_t)CBM_PARSE_WALL_CEILING_FACTOR;
        opts.payload = &budget;
        opts.progress_callback = cbm_timeout_cb;
#ifdef CBM_ENABLE_TEST_SEAMS
        tl_parse_wall_seam_offset_ns = 0;
        const char *stall_on = getenv("CBM_TEST_WALL_STALL_ON");
        if (stall_on && stall_on[0] && rel_path && strstr(rel_path, stall_on)) {
            // Push the wall reading past the 1x budget (a wall-only budget
            // trips) but well under the ceiling (the CPU budget survives).
            tl_parse_wall_seam_offset_ns = budget_ns + (uint64_t)NSEC_PER_SEC;
        }
#endif
    }

    TSTree *tree = cbm_parse_source(parser, parse_source, (uint32_t)source_len, opts);
    tree = groovy_retry_doc_parse(scratch ? scratch : a, parser, tree, language, source, source_len,
                                  opts);
    free(sql_blanked);
    uint64_t t1 = now_ns();

    if (!tree) {
        result->has_error = true;
        result->error_msg =
            cbm_arena_strdup(a, timeout_micros > 0 ? "parse timeout" : "parse failed");
        return result;
    }

    TSNode root = ts_tree_root_node(tree);

    /* Parse-budget share. A file whose parse alone consumed more than
     * 1/CBM_LSP_BUDGET_SHARE_DIV of its budget is too large for the per-file
     * LSP walk that follows: the walk is superlinear in expression size and
     * has no budget of its own (C#, a 23 MB single-expression JIT test: 354 s
     * in the walk, then a crash in the cross-file resolve on the same tree --
     * the parse used to time out at 5 s and hide both). The unified
     * extractor's defs stay; the LSP refinement here and the cross-file
     * resolve (cbm_pxc_dispatch_file) skip the file, logged. The budget is
     * the same for every parser, so the rule is too. */
    /* Thread CPU time, not wall: the parse budget itself is CPU-based (a
     * descheduled worker under 18-way parallel load burns wall but not CPU),
     * and a wall-based share would skip LSP for a normal file whenever the
     * host is busy -- a run-to-run graph difference with no cause in the
     * source. */
    uint64_t parse_cpu_ns = cbm_thread_cpu_time_ns() - cpu_start_ns;
    bool lsp_skipped =
        timeout_micros > 0 && parse_cpu_ns * (uint64_t)CBM_LSP_BUDGET_SHARE_DIV > budget_ns;
#ifdef CBM_ENABLE_TEST_SEAMS
    {
        const char *skip_on = getenv("CBM_TEST_LSP_SKIP_ON");
        if (skip_on && skip_on[0] && rel_path && strstr(rel_path, skip_on)) {
            lsp_skipped = true; /* the test names the file; no real timing involved */
            result->lsp_skip_reason = CBM_LSP_SKIP_TEST_SEAM;
        }
    }
#endif
    if (lsp_skipped) {
        if (result->lsp_skip_reason == CBM_LSP_SKIP_NONE) {
            result->lsp_skip_reason = CBM_LSP_SKIP_PARSE_BUDGET;
        }
        char parse_ms[CBM_SZ_32];
        snprintf(parse_ms, sizeof(parse_ms), "%llu",
                 (unsigned long long)(parse_cpu_ns / CBM_NSEC_PER_MSEC));
        cbm_log_warn("extract.lsp.skipped", "reason",
                     cbm_lsp_skip_reason_name(result->lsp_skip_reason), "parse_cpu_ms", parse_ms,
                     "path", rel_path ? rel_path : "");
        result->lsp_skipped = true;
    }

    // Compute module QN. Java/Go derive the module from the CONTAINING
    // DIRECTORY (package semantics) rather than baking the filename stem in,
    // so def QNs, the LSP caller_qn, and the textual calls-enclosing QN all
    // agree (e.g. Outer.java -> module "proj", not "proj.Outer"). Other
    // languages are unchanged.
    result->module_qn = cbm_fqn_module_source_lang(a, project, rel_path, language);
    result->is_test_file = cbm_is_test_file(rel_path, language);

    // Build extraction context
    CBMExtractCtx ctx = {
        .arena = a,
        .scratch = scratch,
        .result = result,
        .source = source,
        .source_len = source_len,
        .language = language,
        .project = project,
        .rel_path = rel_path,
        .module_qn = result->module_qn,
        .root = root,
        .defer_cpp_operators = options && options->defer_cpp_operators,
        .deduplicate_usages = options && options->deduplicate_usages,
        /* One absolute deadline for every unified walk this file runs -- the
         * raw walk below and the C/C++/CUDA preprocessed second pass share it,
         * so the budget covers the whole file rather than one walk each. */
        .walk_deadline_cpu_ns =
            timeout_micros > 0
                ? cbm_thread_cpu_time_ns() + budget_ns * (uint64_t)CBM_WALK_BUDGET_FACTOR
                : 0,
        /* The preprocessed second view names a function body (a GoogleTest
         * one, or one whose name a macro rewrites) by the raw definition's
         * line span (cbm_test_span_owner_qn). */
        .record_test_spans = language == CBM_LANG_C || cbm_cpp_test_macro_names_on(language),
    };

    // Run extractors: defs + imports use separate walks (unique recursion patterns),
    // then a single unified cursor walk handles the remaining 7 extractors.
    cbm_extract_definitions(&ctx);
    cbm_extract_imports(&ctx);
    uint64_t arena_mark = a->total_alloc;
    atomic_fetch_add(&arena_bytes_parse, arena_mark);
    CPPPendingOperators raw_operators(result, ctx.defer_cpp_operators);
    cbm_extract_unified(&ctx);
    raw_operators.prepare();
    /* How far the walk got, against the whole tree: the coverage report names
     * a truncated or LSP-skipped file with these, so a file the walk abandoned
     * is not reported as fully indexed (upstream 8c1a9d61). */
    result->tree_nodes = ts_node_descendant_count(root);
    result->walk_nodes_visited = ctx.walk_nodes_visited;
    if (ctx.walk_budget_exhausted) {
        result->walk_truncated = true;
        result->lsp_skipped = true;
        result->lsp_skip_reason = CBM_LSP_SKIP_WALK_BUDGET;
        cbm_log_warn("extract.walk.truncated", "reason", "cpu_budget", "path",
                     rel_path ? rel_path : "");
    }
    /* Too deep for the recursive resolvers: see CBM_LSP_MAX_TREE_DEPTH. Checked
     * before the clock rule below, and whether or not a budget is configured,
     * because this one protects the stack rather than the schedule. */
    if (!result->lsp_skipped && ctx.walk_max_depth > (uint32_t)CBM_LSP_MAX_TREE_DEPTH) {
        cbm_lsp_skip_for_depth(result, ctx.walk_max_depth, rel_path);
    }
    /* A file that spent the budget on parse plus walk is too heavy for the
     * unbudgeted LSP walks as well (the C# JIT test files: 65-73 s each in
     * the per-file walk after a parse under the share rule). */
    if (!result->lsp_skipped && timeout_micros > 0 &&
        cbm_thread_cpu_time_ns() - cpu_start_ns > budget_ns) {
        result->lsp_skipped = true;
        result->lsp_skip_reason = CBM_LSP_SKIP_FILE_BUDGET;
        cbm_log_warn("extract.lsp.skipped", "reason", "file_budget", "path",
                     rel_path ? rel_path : "");
    }

    // Channel detection (Socket.IO / EventEmitter) — JS/TS only.
    cbm_extract_channels(&ctx);

    // K8s / Kustomize semantic pass (additional structured extraction for YAML-based infra files).
    if (ctx.language == CBM_LANG_KUSTOMIZE || ctx.language == CBM_LANG_K8S) {
        cbm_extract_k8s(&ctx);
    }

    // dbt lineage pass: a dbt model's dependencies live in Jinja ({{ ref(...) }}),
    // which the SQL grammar cannot read. Self-gated — SQL files only, and only
    // those carrying a real dbt builtin call.
    if (ctx.language == CBM_LANG_SQL) {
        cbm_extract_dbt(&ctx);
    }

    // LSP type-aware call/usage resolution (per-file). Runs in every mode;
    // refines the tree-sitter + textual-resolution graph with type info.
    atomic_fetch_add(&arena_bytes_extract, a->total_alloc - arena_mark);
    arena_mark = a->total_alloc;
    uint64_t lsp_start = now_ns();
    /* Scratch for the resolvers' type registries — see lsp_scratch_reclaim. */
    CBMArena lsp_scratch;
    cbm_arena_init(&lsp_scratch);
    CBMArena *la = &lsp_scratch;
    const int lsp_defs_before = result->defs.count;
    const int lsp_calls_before = result->calls.count;
    const int lsp_resolved_before = result->resolved_calls.count;
    /* One gate for every language: a file whose parse or unified walk already
     * spent the per-file budget takes no per-file LSP walk (and no cross-file
     * resolve -- cbm_pxc_dispatch_file makes the same check). */
    if (!result->lsp_skipped) {
        if (language == CBM_LANG_GO) {
            cbm_run_go_lsp(la, result, source, source_len, root, rel_path);
        }
        if (language == CBM_LANG_C || language == CBM_LANG_CPP || language == CBM_LANG_CUDA) {
            cbm_run_c_lsp(la, result, source, source_len, root, language != CBM_LANG_C, nullptr);
        }
        if (language == CBM_LANG_PHP) {
            cbm_run_php_lsp(la, result, source, source_len, root);
        }
        if (language == CBM_LANG_PYTHON) {
            cbm_run_py_lsp(la, result, source, source_len, root, rel_path);
        }
        if (language == CBM_LANG_JAVASCRIPT || language == CBM_LANG_TYPESCRIPT ||
            language == CBM_LANG_TSX) {
            bool js_mode = (language == CBM_LANG_JAVASCRIPT);
            // jsx_mode: TSX always; .jsx in the JS bucket also enables it.
            bool jsx_mode = (language == CBM_LANG_TSX);
            if (language == CBM_LANG_JAVASCRIPT && rel_path) {
                size_t rl = strlen(rel_path);
                if (rl >= 4 && strcmp(rel_path + rl - 4, ".jsx") == 0)
                    jsx_mode = true;
            }
            // dts_mode: ".d.ts" suffix (TypeScript only).
            bool dts_mode = false;
            if (language == CBM_LANG_TYPESCRIPT && rel_path) {
                size_t rl = strlen(rel_path);
                if (rl >= 5 && strcmp(rel_path + rl - 5, ".d.ts") == 0)
                    dts_mode = true;
            }
            cbm_run_ts_lsp(la, result, source, source_len, root, js_mode, jsx_mode, dts_mode);
        }
        if (language == CBM_LANG_CSHARP) {
            cbm_run_cs_lsp(la, result, source, source_len, root);
        }
        if (language == CBM_LANG_JAVA) {
            cbm_run_java_lsp(la, result, source, source_len, root);
        }
        if (language == CBM_LANG_KOTLIN) {
            cbm_run_kotlin_lsp(la, result, source, source_len, root);
        }
        if (language == CBM_LANG_RUST) {
            cbm_run_rust_lsp(la, result, source, source_len, root);
        }
    }
    lsp_scratch_reclaim(result, a, &lsp_scratch, lsp_defs_before, lsp_calls_before,
                        lsp_resolved_before);
    raw_operators.finish();
    atomic_fetch_add(&arena_bytes_lsp, lsp_scratch.total_alloc);
    cbm_arena_destroy(&lsp_scratch);
    atomic_fetch_add(&total_lsp_ns, now_ns() - lsp_start);
    /* Only what survived the reclaim counts against the durable arena. */
    atomic_fetch_add(&arena_bytes_lsp_kept, a->total_alloc - arena_mark);
    arena_mark = a->total_alloc;

    // Calls extracted so far all carry ORIGINAL-source line numbers; the C/C++
    // preprocessor second pass below appends calls with EXPANDED-source lines,
    // which must not be used for the def line-range attribution of the bottleneck
    // metrics. Remember the boundary.
    int orig_calls_count = result->calls.count;
    int orig_resolved_count = result->resolved_calls.count;

    /* Preprocessed-parse line map (#963), built by the second pass below and
     * read by the parse-coverage block at the end. Stays NULL for every
     * language without a second pass, leaving their coverage signal as it was. */
    uint8_t *pp_line_map = nullptr;
    uint32_t pp_line_map_lines = 0;

    // Second pass: preprocess C/C++/CUDA and extract additional macro-hidden calls.
    // Defs keep original-source line numbers; only CALLS are extracted from expanded source.
    if (language == CBM_LANG_C || language == CBM_LANG_CPP || language == CBM_LANG_CUDA) {
        uint64_t pp_start = now_ns();
        /* #1989: build-system export-macro candidates from the raw source.
         * They are predefined empty in the expanded buffer (see
         * preprocessor.cpp) so `class MOD_API Foo` parses with its real name,
         * and the rescue below can adopt the corrected type defs. Bounded: at
         * most CBM_EXPORT_MACRO_MAX names per file. */
        char export_cands[CBM_EXPORT_MACRO_MAX][CBM_EXPORT_MACRO_NAME_MAX];
        int export_cand_count =
            cbm_export_macro_candidates(source, source_len, export_cands, CBM_EXPORT_MACRO_MAX);
        const char *repo_root = options ? options->repo_root : NULL;
        cbm_include_tree_t include_tree = {repo_root};
        CBMIncludeReader include_reader = {include_tree_read, include_tree_release, &include_tree};
        CBMPreprocessedSource *preprocessed = cbm_preprocess_with_map(
            source, source_len, rel_path, extra_defines,
            include_dirs_in_tree(scratch ? scratch : a, repo_root, include_paths),
            language != CBM_LANG_C, repo_root && repo_root[0] ? &include_reader : NULL);
        if (preprocessed && preprocessed->source) {
            char *expanded = preprocessed->source;
            int expanded_len = (int)strlen(expanded);
            // Record calls count before second pass
            int calls_before = result->calls.count;

            // Parse expanded source with fresh tree
            TSParser *pp_parser = get_thread_parser(ts_lang, language);
            if (pp_parser) {
                ts_parser_reset(pp_parser);
                CBMStringInput pp_input = {expanded, (uint32_t)expanded_len, false, false};
                TSInput pp_ts_input = {
                    &pp_input,
                    cbm_string_read,
                    TSInputEncodingUTF8,
                    NULL,
                };
                TSParseOptions pp_opts = {0};
                TSTree *pp_tree =
                    ts_parser_parse_with_options(pp_parser, NULL, pp_ts_input, pp_opts);
                if (pp_tree) {
                    TSNode pp_root = ts_tree_root_node(pp_tree);

                    /* The raw view's GoogleTest definitions, so that this
                     * view names their bodies the same way however the
                     * expanded head reads (cbm_test_span_owner_qn). */
                    CBMTestSpanMap pp_map;
                    const CBMTestSpanMap *pp_spans = pp_test_span_map(
                        &pp_map, &ctx, preprocessed, pp_root, export_cands, export_cand_count);

                    const char *cpp_namespaces =
                        language == CBM_LANG_C ? NULL : cbm_cpp_namespace_names(&ctx);
                    // Build context for expanded source — extract only calls via unified extractor
                    CBMExtractCtx pp_ctx = {
                        .arena = a,
                        .scratch = scratch,
                        .result = result,
                        .source = expanded,
                        .source_len = expanded_len,
                        .language = language,
                        .project = project,
                        .rel_path = rel_path,
                        .module_qn = result->module_qn,
                        .root = pp_root,
                        .defer_cpp_operators = options && options->defer_cpp_operators,
                        .deduplicate_usages = options && options->deduplicate_usages,
                        /* Same absolute deadline as the raw walk: the budget
                         * is per FILE, and the expanded translation unit is
                         * the larger of the two trees. */
                        .walk_deadline_cpu_ns = ctx.walk_deadline_cpu_ns,
                        .pp_test_spans = pp_spans,
                        .cpp_namespace_names = cpp_namespaces,
                    };
                    // Re-run unified extraction on expanded source.
                    // This adds macro-expanded calls. Their locations are remapped
                    // below before original/expanded call evidence is combined.
                    CPPPendingOperators pp_operators(result, pp_ctx.defer_cpp_operators);
                    cbm_extract_unified(&pp_ctx);
                    pp_operators.prepare();
                    if (pp_ctx.walk_budget_exhausted && !result->walk_truncated) {
                        result->walk_truncated = true;
                        result->lsp_skipped = true;
                        result->lsp_skip_reason = CBM_LSP_SKIP_WALK_BUDGET;
                        /* The expanded unit is the walk that stopped, so its
                         * tree is the one "how far" is measured against. */
                        result->tree_nodes = ts_node_descendant_count(pp_root);
                        result->walk_nodes_visited = pp_ctx.walk_nodes_visited;
                        cbm_log_warn("extract.walk.truncated", "reason", "cpu_budget", "path",
                                     rel_path ? rel_path : "");
                    }
                    /* Macro expansion can deepen the tree past what the raw
                     * walk saw; the LSP pass below walks this one. */
                    if (!result->lsp_skipped &&
                        pp_ctx.walk_max_depth > (uint32_t)CBM_LSP_MAX_TREE_DEPTH) {
                        /* The coverage entry's "N nodes" must describe the
                         * tree that was too deep — the expanded one. */
                        result->tree_nodes = ts_node_descendant_count(pp_root);
                        cbm_lsp_skip_for_depth(result, pp_ctx.walk_max_depth, rel_path);
                    }

                    // Also run LSP on expanded source for additional type-resolved
                    // calls (language is already C/C++/CUDA — checked in enclosing
                    // block). Runs in every mode.
                    if (!result->lsp_skipped) {
                        /* Same deal as the raw-source resolvers: the registry
                         * this builds over a fully expanded translation unit
                         * is the largest of the lot, and none of it outlives
                         * the file. */
                        CBMArena pp_lsp_scratch;
                        cbm_arena_init(&pp_lsp_scratch);
                        const int pp_defs_before = result->defs.count;
                        const int pp_calls_before = result->calls.count;
                        const int pp_resolved_before = result->resolved_calls.count;
                        uint64_t pp_kept_before = a->total_alloc;
                        cbm_run_c_lsp(&pp_lsp_scratch, result, expanded, expanded_len, pp_root,
                                      language != CBM_LANG_C, pp_spans);
                        lsp_scratch_reclaim(result, a, &pp_lsp_scratch, pp_defs_before,
                                            pp_calls_before, pp_resolved_before);
                        atomic_fetch_add(&arena_bytes_lsp, pp_lsp_scratch.total_alloc);
                        uint64_t pp_kept = a->total_alloc - pp_kept_before;
                        atomic_fetch_add(&arena_bytes_lsp_kept, pp_kept);
                        /* Charged to the LSP, so keep it out of the
                         * preprocessed-extraction total measured below. */
                        arena_mark += pp_kept;
                        cbm_arena_destroy(&pp_lsp_scratch);
                    }

                    /* #961: a def whose body braces are split across
                     * #ifdef/#else branches parses as an ERROR region on the
                     * RAW source (both branches present at once -> unbalanced
                     * braces), so the raw defs walk silently dropped it. The
                     * expanded tree parses clean (simplecpp picked one
                     * branch), so recover defs from it — adopting ONLY those
                     * that remap onto main-file original lines, intersect a
                     * raw ERROR region, have their name visible on the raw
                     * source line, carry real callable-definition syntax
                     * there, and whose QN the raw pass did not already
                     * extract.
                     *
                     * #1989: build-system export macros (<MOD>_API,
                     * <lib>_EXPORT, ...) are empty on the real compile line but
                     * opaque to tree-sitter, so `class MOD_API Foo` misparses
                     * with the macro as the type name — often with NO raw ERROR
                     * region at all (the class_specifier "succeeds" with the
                     * wrong name; enums and free functions do error out). When
                     * export-macro candidates were collected for this file, also
                     * adopt expanded defs that replace a raw def literally named
                     * as a candidate, or that correct a raw misparse label (the
                     * raw pass extracted the same name as a non-type from the
                     * broken shape; the expanded tree yields a proper type def),
                     * and defs nested inside an adopted one. Superseded raw defs
                     * are dropped so the correction is not shadowed by the QN
                     * dedup. For C++ and CUDA, superseding and the nested
                     * rescue also run without candidates, so that a class an
                     * `#if` inside a method broke gets its members back (#3498).
                     * A C file without candidates keeps the #961 behavior. */
                    if (ts_node_has_error(root) || export_cand_count > 0) {
                        cbm_error_regions_t raw_regs = {};
                        cbm_collect_error_regions(root, &raw_regs, source, source_len);
                        if (raw_regs.count > 0 || export_cand_count > 0) {
                            const bool class_rescue =
                                export_cand_count > 0 || language != CBM_LANG_C;
                            int defs_before = result->defs.count;
                            // Recover into a separate definition set. Overload preservation
                            // compares byte offsets; expanded-source offsets must never rename
                            // existing raw definitions whose calls already use their identities.
                            CBMFileResult recovered = {};
                            recovered.module_qn = result->module_qn;
                            recovered.is_test_file = result->is_test_file;
                            CBMExtractCtx recovery_ctx = pp_ctx;
                            recovery_ctx.result = &recovered;
                            cbm_extract_definitions(&recovery_ctx);
                            /* Raw defs a rescued def replaces. NULL (a C file
                             * without candidates, or OOM) disables superseding and
                             * leaves the #961 behavior. */
                            char *superseded = nullptr;
                            if (class_rescue && defs_before > 0) {
                                superseded = (char *)calloc((size_t)defs_before, 1);
                            }
                            /* Remap every expanded def up front and find the
                             * mis-nested raw twins that flat expanded copies
                             * replace (cbm_misnested_raw_twin). A twin is
                             * dropped only once its replacement is adopted. */
                            int pp_count = recovered.defs.count;
                            uint32_t *true_end = pp_count > 0 ? (uint32_t *)calloc((size_t)pp_count,
                                                                                   sizeof(uint32_t))
                                                              : NULL;
                            char *runaway =
                                cbm_find_runaway_types(&pp_ctx, &recovered.defs, true_end);
                            if (runaway && true_end) {
                                cbm_end_runaway_types(a, result, &recovered.defs, runaway,
                                                      true_end);
                            }
                            free(true_end);
                            int *pp_state =
                                pp_count > 0 ? (int *)calloc((size_t)pp_count, sizeof(int)) : NULL;
                            int twin_count = pp_state
                                                 ? cbm_prepare_preprocessed_defs(
                                                       result->defs.items, defs_before,
                                                       recovered.defs.items, pp_count, preprocessed,
                                                       &raw_regs, source, source_len, pp_state)
                                                 : 0;
                            char *misnested = twin_count > 0 && defs_before > 0
                                                  ? (char *)calloc((size_t)defs_before, 1)
                                                  : NULL;
                            /* Losing copy -> winner, one per expanded def at
                             * most (cbm_requalify_push allocates on use). */
                            cbm_requalify_rule_t *requalify = NULL;
                            int requalify_count = 0;
                            cbm_body_move_t *body_moves = NULL;
                            int body_move_count = 0;
                            const int move_cap = defs_before + pp_count;
                            /* Spans of adopted defs. A def nested inside one
                             * (an inline method of a rescued class) was dropped
                             * by the raw pass, which parsed the misparsed class
                             * as a function body and never walked it, or was
                             * misread as a free function. One span per adopted
                             * def: gtest.h alone adopts more than 64, and a class
                             * past a fixed cap lost its methods (#3335). */
                            struct rescued_span_t {
                                uint32_t start;
                                uint32_t end;
                                bool is_type;
                                const char *qn;
                            };
                            rescued_span_t *rescued_spans =
                                pp_count > 0 ? (rescued_span_t *)calloc((size_t)pp_count,
                                                                        sizeof(rescued_span_t))
                                             : NULL;
                            int rescued_count = 0;
                            int rescued_overloads = 0;
                            for (int i = 0; i < recovered.defs.count; i++) {
                                CBMDefinition *d = &recovered.defs.items[i];
                                bool adopt = false;
                                int supersede_j = -1;
                                int pp_twin = pp_state ? pp_state[i] : CBM_PP_DEF_NO_TWIN;
                                bool mapped = pp_state
                                                  ? pp_twin != CBM_PP_DEF_UNMAPPED
                                                  : cbm_remap_preprocessed_def(d, preprocessed);
                                if (mapped) {
                                    for (int rj = 0; rj < raw_regs.count && !adopt; rj++) {
                                        if (d->start_line <= raw_regs.ends[rj] &&
                                            d->end_line >= raw_regs.starts[rj]) {
                                            adopt = true;
                                        }
                                    }
                                    if (!adopt && export_cand_count > 0 && d->name) {
                                        for (int ci = 0; ci < export_cand_count && !adopt; ci++) {
                                            for (int j = 0; j < defs_before && !adopt; j++) {
                                                const CBMDefinition &raw = result->defs.items[j];
                                                if (raw.name &&
                                                    strcmp(raw.name, export_cands[ci]) == 0 &&
                                                    raw.start_line <= d->end_line &&
                                                    d->start_line <= raw.end_line &&
                                                    cbm_span_contains_type_def(
                                                        source, source_len, d->start_line,
                                                        d->end_line, d->name)) {
                                                    adopt = true;
                                                    supersede_j = j;
                                                }
                                            }
                                        }
                                        /* The misparse also mints non-type raw
                                         * defs for types (`class X_API FEmpty
                                         * {}` -> Variable FEmpty): same name,
                                         * overlapping span, raw label not a type
                                         * => the raw def is the artifact. */
                                        if (!adopt && cbm_def_label_is_type(d->label)) {
                                            for (int j = 0; j < defs_before && !adopt; j++) {
                                                const CBMDefinition &raw = result->defs.items[j];
                                                if (raw.name && raw.label &&
                                                    strcmp(raw.name, d->name) == 0 &&
                                                    !cbm_def_label_is_type(raw.label) &&
                                                    raw.start_line <= d->end_line &&
                                                    d->start_line <= raw.end_line) {
                                                    adopt = true;
                                                    supersede_j = j;
                                                }
                                            }
                                        }
                                    }
                                    for (int k = 0; k < rescued_count && !adopt && class_rescue;
                                         k++) {
                                        adopt = d->start_line >= rescued_spans[k].start &&
                                                d->end_line <= rescued_spans[k].end;
                                    }
                                }
                                /* A member a rescued class only declares, or a
                                 * field: it has no definition syntax to show, the
                                 * class around it is the evidence. */
                                bool bodyless = false;
                                for (int k = 0; k < rescued_count && adopt && superseded &&
                                                !bodyless && d->label &&
                                                (strcmp(d->label, "Declaration") == 0 ||
                                                 strcmp(d->label, "Field") == 0);
                                     k++) {
                                    bodyless = rescued_spans[k].is_type &&
                                               d->start_line >= rescued_spans[k].start &&
                                               d->end_line <= rescued_spans[k].end;
                                }
                                if (adopt &&
                                    (!d->name || !cbm_def_head_contains(source, source_len, d) ||
                                     (!bodyless &&
                                      !cbm_span_contains_callable_def(source, source_len,
                                                                      d->start_line, d->end_line,
                                                                      d->name) &&
                                      !cbm_span_contains_type_def(source, source_len, d->start_line,
                                                                  d->end_line, d->name)))) {
                                    adopt = false;
                                }
                                /* The rescued type that holds this method. */
                                const rescued_span_t *owner = nullptr;
                                for (int k = 0;
                                     k < rescued_count && adopt && !owner && superseded &&
                                     d->label && strcmp(d->label, "Method") == 0;
                                     k++) {
                                    if (rescued_spans[k].is_type &&
                                        d->start_line >= rescued_spans[k].start &&
                                        d->end_line <= rescued_spans[k].end) {
                                        owner = &rescued_spans[k];
                                    }
                                }
                                for (int j = 0; j < defs_before && adopt; j++) {
                                    if (j == supersede_j || (superseded && superseded[j])) {
                                        continue; // being replaced by this very def
                                    }
                                    const CBMDefinition &raw = result->defs.items[j];
                                    const char *q = raw.qualified_name;
                                    bool same_qn =
                                        q && d->qualified_name && strcmp(q, d->qualified_name) == 0;
                                    // Real overloads can carry different raw/expanded byte
                                    // suffixes for the same source definition.
                                    bool same_definition =
                                        raw.start_line == d->start_line &&
                                        raw.end_line == d->end_line && raw.declaration_key &&
                                        d->declaration_key &&
                                        strcmp(raw.declaration_key, d->declaration_key) == 0;
                                    if (!same_qn && !same_definition) {
                                        if (bodyless && cbm_raw_def_same_site(&raw, d)) {
                                            superseded[j] = 1; /* without its class */
                                            continue;
                                        }
                                        /* Same site, different QN: one definition
                                         * the two parses scoped differently. The raw
                                         * copy wins, unless it is the mis-nested twin
                                         * this def replaces (cbm_misnested_raw_twin)
                                         * or its QN is already another label's
                                         * (cbm_raw_qn_held_by_other_label); what the
                                         * expanded pass gave this copy's QN moves to
                                         * the raw one. */
                                        if (j != pp_twin && cbm_raw_def_same_site(&raw, d) &&
                                            !cbm_raw_qn_held_by_other_label(result->defs.items,
                                                                            defs_before, j)) {
                                            adopt = false;
                                            cbm_requalify_push(&requalify, &requalify_count,
                                                               pp_count, d->qualified_name,
                                                               raw.qualified_name, true);
                                        }
                                        continue;
                                    }
                                    /* The raw holder of this QN is a misparse
                                     * artifact this def replaces: supersede it (on
                                     * adoption, below) instead of dropping the
                                     * correction. */
                                    if (superseded && cbm_raw_def_is_type_artifact(&raw, d)) {
                                        continue;
                                    }
                                    adopt = false;
                                }
                                if (!adopt) {
                                    continue;
                                }
                                if (superseded && supersede_j >= 0) {
                                    superseded[supersede_j] = 1;
                                }
                                /* The flat copy replaces its mis-nested raw twin;
                                 * what sat under the twin's QN moves to this one
                                 * below. Without room for that move the twin
                                 * stays. */
                                if (pp_twin >= 0 && misnested && !misnested[pp_twin]) {
                                    int moves = requalify_count;
                                    cbm_requalify_push(&requalify, &requalify_count, pp_count,
                                                       result->defs.items[pp_twin].qualified_name,
                                                       d->qualified_name, false);
                                    misnested[pp_twin] = (char)(requalify_count > moves);
                                }
                                /* What the raw parse made of a type's head and
                                 * constructors, all of it (the head may carry the
                                 * name of a base class, #1989), and the free
                                 * Function copy of a rescued method: it ends on the
                                 * method's last line and may start above it, with
                                 * the broken class's `template <...>` line. */
                                for (int j = 0; superseded && j < defs_before; j++) {
                                    const CBMDefinition &raw = result->defs.items[j];
                                    if (cbm_raw_def_is_type_artifact(&raw, d) ||
                                        cbm_callable_misreads_type(&raw, d)) {
                                        superseded[j] = 1;
                                    } else if (owner && raw.label && raw.name &&
                                               strcmp(raw.label, "Function") == 0 &&
                                               strcmp(raw.name, d->name) == 0 &&
                                               raw.start_line >= owner->start &&
                                               raw.start_line <= d->start_line &&
                                               raw.end_line == d->end_line) {
                                        superseded[j] = 1;
                                        cbm_body_move_push(&body_moves, &body_move_count, move_cap,
                                                           raw.qualified_name, d);
                                    }
                                }
                                /* The head read as a function gave the class's own
                                 * QN to the calls in the bodies inside it. */
                                if (owner) {
                                    cbm_body_move_push(&body_moves, &body_move_count, move_cap,
                                                       owner->qn, d);
                                }
                                if (rescued_spans && !(runaway && runaway[i])) {
                                    rescued_spans[rescued_count++] = rescued_span_t{
                                        d->start_line, d->end_line, cbm_def_label_is_type(d->label),
                                        d->qualified_name};
                                }
                                if (cbm_qn_has_overload_suffix(d)) {
                                    rescued_overloads++;
                                }
                                cbm_defs_push(&result->defs, a, *d);
                            }
                            /* An adopted overload needs its family's anchor: the
                             * expanded calls name their scope by the family. It has
                             * no line, so the loop above never takes it. */
                            for (int i = 0; rescued_overloads > 0 && i < pp_count; i++) {
                                const CBMDefinition &set = recovered.defs.items[i];
                                if (!set.label || strcmp(set.label, "OverloadSet") != 0) {
                                    continue;
                                }
                                bool held = false;
                                bool member = false;
                                size_t len = strlen(set.qualified_name);
                                for (int j = 0; j < result->defs.count && !held; j++) {
                                    const char *q = result->defs.items[j].qualified_name;
                                    if ((j < defs_before && superseded && superseded[j]) || !q ||
                                        strncmp(q, set.qualified_name, len) != 0) {
                                        continue;
                                    }
                                    held = q[len] == '\0';
                                    member = member || (j >= defs_before && q[len] == '@');
                                }
                                if (member && !held) {
                                    cbm_defs_push(&result->defs, a, set);
                                }
                            }
                            /* A raw anchor whose overloads were all replaced
                             * names nothing any more. */
                            for (int i = 0; superseded && i < defs_before; i++) {
                                const CBMDefinition &set = result->defs.items[i];
                                if (superseded[i] || !set.label || !set.qualified_name ||
                                    strcmp(set.label, "OverloadSet") != 0) {
                                    continue;
                                }
                                size_t len = strlen(set.qualified_name);
                                bool lost = false;
                                bool kept = false;
                                for (int j = 0; j < result->defs.count && !kept; j++) {
                                    const char *q = result->defs.items[j].qualified_name;
                                    if (!q || strncmp(q, set.qualified_name, len) != 0 ||
                                        q[len] != '@') {
                                        continue;
                                    }
                                    bool gone = j < defs_before && superseded[j];
                                    lost = lost || gone;
                                    kept = !gone;
                                }
                                if (lost && !kept) {
                                    superseded[i] = 1;
                                }
                            }
                            if (superseded || misnested) {
                                int w = 0;
                                for (int j = 0; j < result->defs.count; j++) {
                                    if (j < defs_before && ((superseded && superseded[j]) ||
                                                            (misnested && misnested[j]))) {
                                        continue;
                                    }
                                    result->defs.items[w++] = result->defs.items[j];
                                }
                                result->defs.count = w;
                            }
                            free(superseded);
                            if (requalify_count > 0) {
                                cbm_requalify_result(a, result, requalify, requalify_count);
                            }
                            if (body_move_count > 0) {
                                cbm_requalify_method_bodies(result, body_moves, body_move_count,
                                                            source, source_len, calls_before,
                                                            orig_resolved_count);
                            }
                            free(body_moves);
                            free(rescued_spans);
                            free(runaway);
                            free(misnested);
                            free(requalify);
                            free(pp_state);
                        }
                    }

                    // Capture which original lines the expanded parse vouches for
                    // before the expanded tree goes away (#963).
                    pp_line_map =
                        cbm_build_pp_line_map(a, source, source_len, preprocessed, pp_root,
                                              expanded, expanded_len, &pp_line_map_lines);

                    // Resolve against the expanded view first; publish only mapped
                    // main-file locations after definition recovery has finished.
                    cbm_remap_preprocessed_calls(result, calls_before, orig_resolved_count,
                                                 preprocessed, source, source_len);
                    ts_tree_delete(pp_tree);
                }
            }
            cbm_preprocessed_source_free(preprocessed);
            atomic_fetch_add(&total_files_preprocessed, 1);
            (void)calls_before; // used for future logging
        } else {
            cbm_preprocessed_source_free(preprocessed);
        }
        atomic_fetch_add(&total_preprocess_ns, now_ns() - pp_start);
        atomic_fetch_add(&arena_bytes_pp, a->total_alloc - arena_mark);

        /* Functions both the raw parse and the #961 preprocessed rescue lost
         * (whole-file feature guards, directives inside expressions). Runs
         * only when the raw tree has errors and the file has #if groups. */
        cbm_rescue_defs_from_projection(&ctx, ts_lang);
    }

    // Bottleneck call-context metrics. Each call is attributed to the INNERMOST
    // enclosing Function/Method def by source-line range (defs and calls in one
    // CBMFileResult share the same file). Range matching is used instead of
    // enclosing_func_qn string matching because some grammars (notably C, whose
    // function_definition has no "name" field) attribute the call's scope to the
    // module rather than the function — line ranges are unambiguous and
    // language-agnostic. Bounded per file (defs x calls), not a repo-scale scan.
    int def_count = result->defs.count;
    bool *has_self = def_count > 0 ? (bool *)calloc((size_t)def_count, sizeof(bool)) : NULL;
    bool *has_guarded = def_count > 0 ? (bool *)calloc((size_t)def_count, sizeof(bool)) : NULL;

    // param_count is a standalone structural smell (independent of calls). Prefer
    // the parsed param_names array; fall back to counting from the signature text
    // for languages (e.g. C) that populate only the signature.
    for (int di = 0; di < def_count; di++) {
        CBMDefinition *d = &result->defs.items[di];
        int pc = 0;
        if (d->param_names) {
            while (d->param_names[pc]) {
                pc++;
            }
        }
        if (pc == 0 && d->signature) {
            pc = count_params_from_signature(d->signature);
        }
        d->param_count = pc;
    }

    int *enclosing = cbm_enclosing_callables(result, orig_calls_count);
    for (int ci = 0; ci < orig_calls_count; ci++) {
        const CBMCall *c = &result->calls.items[ci];
        if (!c->callee_name || c->start_line <= 0 || c->requires_typed_resolution) {
            continue;
        }
        // Innermost enclosing Function/Method def by line range (smallest span).
        int best = enclosing ? enclosing[ci] : cbm_enclosing_callable_scan(result, c->start_line);
        if (best < 0) {
            continue;
        }
        CBMDefinition *d = &result->defs.items[best];
        // callee_name may be bare ("recur") or qualified ("self.recur",
        // "super().save", "axios.get"). A short-name match alone is not
        // self-recursion: the callee must also target the same object
        // (is_self_receiver), or super().save() inside save and axios.get
        // inside get are false positives (#599).
        const char *dot = strrchr(c->callee_name, '.');
        const char *callee_short = dot ? dot + 1 : c->callee_name;
        bool in_loop = c->loop_depth > 0;

        if (strcmp(callee_short, d->name) == 0 && is_self_receiver(c->callee_name, d->receiver)) {
            // Direct self-recursion. The call graph omits self-edges (pass_calls
            // skips source==target), so detect it here; seeds "recursive".
            d->is_recursive = true;
            if (has_self) {
                has_self[best] = true;
            }
            if (in_loop) {
                d->recursion_in_loop = true; // recursion compounded by a loop
            }
            if (c->branch_depth > 0 && has_guarded) {
                has_guarded[best] = true; // a self-call guarded by some conditional
            }
        }
        if (in_loop && is_linear_scan_name(callee_short)) {
            d->linear_scan_in_loop++; // hidden O(n^2): linear scan inside a loop
        }
        if (in_loop && is_alloc_name(callee_short)) {
            d->alloc_in_loop++; // repeated allocation/append inside a loop
        }
    }

    // An implicit binary operator is a self-call only when type resolution
    // targets the enclosing method. Textual operator names also describe
    // primitive arithmetic and calls to operators on different receiver types.
    for (int i = 0; i < orig_resolved_count; ++i) {
        const auto &call = result->resolved_calls.items[i];
        if (!call.binary_operator_line || !call.caller_qn || !call.callee_qn ||
            strcmp(call.caller_qn, call.callee_qn) != 0)
            continue;
        for (int di = 0; di < def_count; ++di) {
            auto &def = result->defs.items[di];
            if (def.qualified_name && strcmp(def.qualified_name, call.caller_qn) == 0) {
                def.is_recursive = true;
                if (has_self)
                    has_self[di] = true;
                break;
            }
        }
    }

    // Recursive with no self-call guarded by any conditional → no obvious base
    // case on the recursive path: a stronger "potentially unbounded" signal.
    for (int di = 0; di < def_count; di++) {
        if (has_self && has_self[di] && !(has_guarded && has_guarded[di])) {
            result->defs.items[di].unguarded_recursion = true;
        }
    }
    free(has_self);
    free(enclosing);
    free(has_guarded);

    uint64_t t2 = now_ns();

    /* Best-effort parse-coverage signal (#963): flag files whose tree contains
     * ERROR/MISSING regions. Computed AFTER extraction so definite recovery is
     * subtracted first — a region fully re-extracted as definitions is not a
     * miss, and a fully recovered file is not flagged at all. Detection aid
     * only: the absence of this flag is NOT a completeness guarantee. */
    if (ts_node_has_error(root)) {
        cbm_error_regions_t regs = {};
        if (strcmp(ts_node_type(root), "ERROR") == 0) {
            cbm_error_regions_push(&regs, root); /* whole file unparseable */
        } else {
            cbm_collect_error_regions(root, &regs, source, source_len);
        }
        /* Recovery subtraction runs on the RAW ranges: its evidence is a whole
         * definition that STARTS inside the range, so it must be asked while the
         * range still matches the construct. */
        cbm_subtract_recovered_regions(&regs, &result->defs, source, source_len, language);
        /* Shared by the two macro-invocation rules below. The line count comes
         * from the pp line map when there is one (same definition), and 0 means
         * not counted yet. The offset table is built once, only when a
         * function-like macro can make the checks run: without it every check
         * walks the source from byte 0 — bytes x lines on a whole-file error. A
         * failed allocation leaves the table NULL, and the checks walk instead. */
        CBMArena *cov_arena = scratch ? scratch : a;
        uint32_t newline_lines = pp_line_map ? pp_line_map_lines : 0;
        cbm_macro_names_t macros = {};
        int *line_offsets = nullptr;
        cbm_collect_function_like_macros(cov_arena, &result->defs, &macros);
        if (macros.count > 0 && regs.count > 0) {
            if (newline_lines == 0) {
                newline_lines = cbm_newline_line_count(source, source_len);
            }
            line_offsets = cbm_build_line_offsets(cov_arena, source, source_len, newline_lines);
        }
        /* #963: cut what is left down to the lines the preprocessed parse could
         * not explain. */
        if (pp_line_map) {
            cbm_refine_regions_with_pp_lines(&regs, pp_line_map, pp_line_map_lines, source,
                                             source_len, line_offsets, &result->defs, &macros);
        }
        /* #1071: don't flag a benign function-like-macro call (defined in-file)
         * that tree-sitter can't parse without the preprocessor. Runs AFTER the
         * refinement — its evidence is per-line, so a narrow range points at the
         * call itself. */
        cbm_subtract_macro_invocation_regions(&regs, &result->defs, &macros, source, source_len,
                                              line_offsets, newline_lines);
        /* A file whose kept list is empty but whose cap still bound is NOT clean:
         * the dropped ranges were never judged by the rules above. */
        if (regs.count > 0 || regs.dropped > 0) {
            result->parse_incomplete = true;
            result->error_region_count = regs.count;
            result->error_ranges = cbm_error_ranges_str(a, &regs);
            /* One range over nearly the whole file is noise, not advice. */
            if (regs.count == 1 && regs.dropped == 0) {
                if (newline_lines == 0) {
                    newline_lines = cbm_newline_line_count(source, source_len);
                }
                uint32_t total = cbm_count_lines(source, source_len, newline_lines);
                uint32_t span = regs.ends[0] - regs.starts[0] + 1;
                if (total > 0 && (uint64_t)span * 100 >= (uint64_t)total * CBM_UNUSABLE_PCT) {
                    result->parse_unusable = true;
                }
            }
        }
    }

    /* The def list is final here (raw walk, preprocessed and projection rescues). */
    if (cbm_is_c_preprocessor_lang(language)) {
        cbm_mark_def_variants(result);
    }
    if (language == CBM_LANG_CPP || language == CBM_LANG_CUDA) {
        cbm_mark_uncertain_defs(result, root, source, source_len);
    }

    result->imports_count = result->imports.count;

    // Accumulate profiling counters
    atomic_fetch_add(&total_parse_ns, t1 - t0);
    atomic_fetch_add(&total_extract_ns, t2 - t1);
    atomic_fetch_add(&total_files, 1);

    // Retain tree for cross-file LSP reuse (caller frees via cbm_free_tree)
    result->cached_tree = tree;
    result->cached_lang = language;
    return result;
}

/* Owns the traversal scratch arena for the whole of one file's extraction:
 * created here, handed to the body as ctx->scratch, destroyed on the way out.
 * The body has many early returns, so bracketing it in a wrapper keeps that to
 * one create and one destroy. If the arena cannot be created, the body is
 * handed NULL and the traversal stacks fall back to the result arena, which is
 * what shipped before #1997. Traversal stacks were previously cut from the
 * result arena, which the parallel pass retains for every file until the
 * result cache is freed (#2010). */
static CBMFileResult *cbm_extract_file_impl(const char *source, int source_len,
                                            CBMLanguage language, const char *project,
                                            const char *rel_path, int64_t timeout_micros,
                                            const char **extra_defines, const char **include_paths,
                                            const CBMExtractOptions *options) {
    CBMArena scratch;
    cbm_arena_init_sized(&scratch, CBM_EXTRACT_SCRATCH_BLOCK);
    CBMFileResult *result = extract_file_impl_body(source, source_len, language, project, rel_path,
                                                   timeout_micros, extra_defines, include_paths,
                                                   options, scratch.nblocks > 0 ? &scratch : NULL);
    cbm_arena_destroy(&scratch);
    /* Everything this file will ever extract has been written. Copy what is
     * still REACHABLE into one exact-size arena and give the working arena
     * back: the node-text temporaries and every abandoned array generation go
     * with it. This is the last moment at which nothing outside this call can
     * hold a pointer into the arena — compaction relocates all of it — so it
     * belongs here and not in a pipeline pass, where the parallel and
     * sequential routes would each need their own copy of the hook. */
    cbm_result_compact(result);
    return result;
}

void cbm_free_result(CBMFileResult *result) {
    if (!result) {
        return;
    }
    if (result->cached_tree) {
        ts_tree_delete(result->cached_tree);
        result->cached_tree = NULL;
    }
    cbm_arena_destroy(&result->arena);
    free(result);
}

void cbm_free_tree(CBMFileResult *result) {
    if (result && result->cached_tree) {
        ts_tree_delete(result->cached_tree);
        result->cached_tree = NULL;
    }
}

void cbm_free_tree_ptr(TSTree *tree) {
    if (tree) {
        ts_tree_delete(tree);
    }
}
