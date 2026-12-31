
/*
 * registry.c — Function/Method/Class registry for call resolution.
 *
 * Indexes all callable symbols by qualified name and simple name.
 * Resolution uses a prioritized strategy chain:
 *   1. Import map lookup
 *   2. Same-module match
 *   3. Unique name (single candidate project-wide)
 *   4. Suffix match with import distance scoring
 */
#include "foundation/constants.h"

enum { REG_INIT_CAP = 16, REG_MIN_CANDIDATES = 3, REG_RESOLVED = 1, REG_SUFFIX_ALLOC = 2 };
/* Names with more registered definitions than this are unresolvable by name
 * alone: candidate_count_penalty already floors their confidence to ~3/count
 * (<= 0.006 at 256), so the emitted edge is noise — while the candidate walk
 * (reachability + scoring per candidate, re-done per file) is the dominant
 * resolution cost on identifier-dense repos. On the Linux kernel, 274 names
 * exceed 256 candidates ("list_head" 7188, "flags" 5520, "dev" 4374, ...) and
 * accounted for ~900 s of the 987 s usage-resolution CPU. Bail out early. */
enum { REG_MAX_CANDIDATES = 256 };
#define REG_FULL_CONF 1.0
#define REG_HALF_PENALTY 0.5

#define DEFAULT_CONFIDENCE 0.5
#include "pipeline/pipeline.h"
#include "pipeline/pipeline_internal.h" /* CBM_IMPORT_PROP_STAND_IN */
#include "foundation/compat.h"          /* CBM_TLS */
#include "foundation/hash_table.h"
#include "foundation/dyn_array.h"
#include "foundation/platform.h"
#include "foundation/str_util.h" /* cbm_str_starts_with */

#include "cbm.h"               /* cbm_label_is_relation — the resolve-time relation veto */
#include "discover/discover.h" /* cbm_language_for_filename */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <string>
#include <string_view>
#include <vector>

/* Confidence score → human-readable band label. */
#define CONF_BAND_HIGH 0.7
#define CONF_BAND_MEDIUM 0.45
#define CONF_BAND_SPECULATIVE 0.25

const char *cbm_confidence_band(double score) {
    if (score >= CONF_BAND_HIGH) {
        return "high";
    }
    if (score >= CONF_BAND_MEDIUM) {
        return "medium";
    }
    if (score >= CONF_BAND_SPECULATIVE) {
        return "speculative";
    }
    return "";
}

/* ── Resolution confidence scores ────────────────────────────────── */
/* Strategy 1: import_map — direct import → high confidence */
#define CONF_IMPORT_MAP 0.95
#define CONF_IMPORT_MAP_SUFFIX 0.85
/* Strategy 2: same_module — same file/package → high confidence */
#define CONF_SAME_MODULE 0.90
/* Python lexical scope — a def bound in an enclosing function (LEGB) */
#define CONF_LEXICAL_SCOPE 0.95
/* Strategy 3: unique_name — only one candidate project-wide */
#define CONF_UNIQUE_NAME 0.75
/* Strategy 4: suffix_match — multiple candidates, filtered */
#define CONF_SUFFIX_MATCH 0.55
/* Fuzzy fallback: lower confidence */
#define CONF_FUZZY_SINGLE 0.40
#define CONF_FUZZY_MULTI 0.30
/* Candidate count penalty cap */
#define CANDIDATE_PENALTY_CAP 3.0

/* ── Internal types ──────────────────────────────────────────────── */

/* Array of QN strings for byName index */
typedef CBM_DYN_ARRAY(char *) qn_array_t;

struct cbm_registry {
    /* Interned label strings (<=~30 distinct labels; owned here, freed in
     * _free). The exact map's VALUES point into this pool instead of one
     * strdup per registered definition (~8.5M strdups on the kernel). */
    char *label_pool[64];
    int label_pool_n;
    /* The exact map's VALUES: one block per (label, language) pair actually
     * registered, NULL until used. A block is the language byte followed by
     * the label string, and the map stores block + 1, so the value still
     * reads as the label (cbm_registry_label_of) and registry_entry_lang
     * reads the byte before it -- an entry's language costs no memory per
     * entry. */
    char *label_lang[64][CBM_LANG_COUNT + 1];
    /* exact: qualifiedName → label string (heap-owned copies) */
    CBMHashTable *exact;

    /* byName: simpleName → qn_array_t* (heap-owned) */
    CBMHashTable *by_name;

    /* C# reference-assembly stubs (`.../ref/<Asm>.cs` definitions): a set of
     * QNs borrowed from `exact`'s keys. NULL until the first one registers,
     * so a repository without them pays nothing (candidate_outranks_on_tie). */
    CBMHashTable *csharp_ref_stubs;

    /* The by-name entries the registering caller called test code: a set of
     * QNs borrowed from `exact`'s keys. The verdict is the caller's (the
     * extractor's, its file rule, the test-double path rule), stored rather
     * than derived from the QN. NULL until the first test symbol registers. */
    CBMHashTable *test_qns;
};

/* ── Helpers ─────────────────────────────────────────────────────── */

/* Extract the last path segment from a QN. Returns pointer into s.
 * Recognizes both '.' (most langs) and Rust/C++ '::' separators, so a
 * scoped callee like "lib::square" yields "square" rather than the whole
 * scoped path (which never matches the by-name index). */
static const char *simple_name(const char *qn) {
    const char *dot = strrchr(qn, '.');
    const char *seg = dot ? dot + SKIP_ONE : qn;
    /* A C++ conversion operator keeps its whole name: `operator std::string`
     * is no `string` that a `std::string(x)` call could mean. */
    const char *op = strstr(seg, "operator ");
    if (op && (op == seg || (op - seg >= 2 && op[-1] == ':' && op[-2] == ':'))) {
        return op;
    }
    /* Find the last "::" and, if it sits after the last '.', use the
     * segment following it. */
    const char *colons = NULL;
    for (const char *p = qn; (p = strstr(p, "::")) != NULL; p += 2) {
        colons = p;
    }
    if (colons && colons + 2 > seg) {
        seg = colons + 2;
    }
    return seg;
}

/* Extract everything before the last dot. Returns heap-allocated string. */

/* Count common dot-separated prefix segments. */
static int common_prefix_len(const char *a, const char *b) {
    if (!a || !b) {
        return 0;
    }
    int count = 0;
    while (*a && *b) {
        /* Find next segment in each */
        const char *adot = strchr(a, '.');
        const char *bdot = strchr(b, '.');
        size_t alen = adot ? (size_t)(adot - a) : strlen(a);
        size_t blen = bdot ? (size_t)(bdot - b) : strlen(b);
        if (alen != blen || memcmp(a, b, alen) != 0) {
            break;
        }
        count++;
        a += alen + (adot ? SKIP_ONE : 0);
        b += blen + (bdot ? SKIP_ONE : 0);
        if (!adot || !bdot) {
            break;
        }
    }
    return count;
}

enum { REG_TEST_PENALTY = 1000 };

/* A directory segment that, by name alone, holds test doubles: Go's generated
 * fake clientsets and listers (pkg/client/.../fake), mock packages, and the
 * testing / testutil helper packages. Whole segments only, compared exactly. */
static bool test_double_dir_segment(const char *seg, size_t len) {
    static const char *const dirs[] = {"fake", "mock", "mocks", "testing", "testutil"};
    for (size_t i = 0; i < sizeof(dirs) / sizeof(dirs[0]); i++) {
        if (strlen(dirs[i]) == len && memcmp(seg, dirs[i], len) == 0) {
            return true;
        }
    }
    return false;
}

/* `base` is a Go file named `prefix`*.go. */
static bool go_file_with_prefix(const char *base, const char *prefix) {
    static const char go_ext[] = ".go";
    size_t blen = strlen(base);
    size_t plen = strlen(prefix);
    size_t elen = sizeof(go_ext) - SKIP_ONE;
    return blen >= plen + elen && strncmp(base, prefix, plen) == 0 &&
           strcmp(base + blen - elen, go_ext) == 0;
}

bool cbm_registry_test_double_path(const char *rel_path) {
    if (!rel_path) {
        return false;
    }
    const char *seg = rel_path;
    for (const char *slash = strchr(seg, '/'); slash; slash = strchr(seg, '/')) {
        if (test_double_dir_segment(seg, (size_t)(slash - seg))) {
            return true;
        }
        seg = slash + SKIP_ONE;
    }
    /* `seg` is the file name now. */
    return go_file_with_prefix(seg, "mock_") || go_file_with_prefix(seg, "fake_");
}

/* The verdict the registering caller stored for `qn` (cbm_registry_add*). */
static bool registry_qn_is_test(const cbm_registry_t *r, const char *qn) {
    return r && r->test_qns && cbm_ht_get(r->test_qns, qn) != NULL;
}

/* The language an entry was registered with (CBM_LANG_COUNT: unknown). */
static CBMLanguage registry_entry_lang(const cbm_registry_t *r, const char *qn) {
    const char *label = r ? (const char *)cbm_ht_get(r->exact, qn) : NULL;
    return label ? (CBMLanguage)(unsigned char)label[-1] : CBM_LANG_COUNT;
}

/* A reference from test or test-double code: its test scope QN
 * (cbm_pipeline_caller_test_scope) and its file's language. */
typedef struct {
    const char *scope;
    CBMLanguage lang;
} test_caller_t;

static bool same_language_family(CBMLanguage a, CBMLanguage b, bool c_cpp_is_one_family);

/* Score a candidate for tiebreaking. Higher = better.
 * Layer 1: Non-test code preferred over test code (+1000)
 * Layer 2: Namespace proximity via common prefix length (+plen)
 * The test verdict is the one stored at registration (upstream f4efd0b8): the
 * QN substring scan this replaces read `inspect`, `latest` and `contest` as
 * test code and missed every test helper whose path spells none of its words.
 * `caller_test`: the reference comes from test or test-double code (NULL for
 * production code), given as that code's test scope QN
 * (cbm_pipeline_caller_test_scope): its test package below the test root
 * (`proj.tests.custom_managers`), or its own directory. Tests use their own
 * helpers, so a test candidate inside that scope takes no penalty there and
 * proximity ranks it like real code (upstream 799e8cd5). A test candidate
 * anywhere else keeps the penalty: under upstream's blanket waiver any two
 * modules below `tests/` shared `proj.tests`, and django's
 * `Book.objects.filter` from every test app bound tests/custom_managers'
 * BaseCustomManager.filter instead of QuerySet.filter. */
static bool candidate_in_test_scope(const char *candidate_qn, const char *scope) {
    size_t n = strlen(scope);
    return strncmp(candidate_qn, scope, n) == 0 && candidate_qn[n] == '.';
}

static int candidate_score(const cbm_registry_t *r, const char *candidate_qn, const char *module_qn,
                           const test_caller_t *caller_test) {
    int score = 0;
    if (!registry_qn_is_test(r, candidate_qn) ||
        (caller_test && candidate_in_test_scope(candidate_qn, caller_test->scope))) {
        score += REG_TEST_PENALTY;
    }
    score += common_prefix_len(candidate_qn, module_qn);
    return score;
}

/* How plainly a candidate is something a call can target, lower = better: a
 * function or method; then any other definition (a class for a constructor
 * call, a macro, a type); then a constructor; then a candidate whose label is
 * unknown; last a variable or field, which a call reaches only when it holds a
 * function. */
enum {
    REG_RANK_CALLABLE = 0,
    REG_RANK_OTHER_DEF = 1,
    REG_RANK_CONSTRUCTOR = 2,
    REG_RANK_UNKNOWN = 3,
    REG_RANK_DATA = 4,
};

/* True when the QN's last segment repeats the one before it (`ns.Status.Status`,
 * `java...Logger.Logger`): a constructor named after its type, in line or out
 * of line (`monitoring.statistics.StatisticsImpl.StatisticsImpl` from
 * `StatisticsImpl::StatisticsImpl` in statistics.cc). */
static bool constructor_qn(const char *qn) {
    const char *last = strrchr(qn, '.');
    if (!last || last == qn) {
        return false;
    }
    const char *prev = last;
    while (prev > qn && prev[-1] != '.') {
        prev--;
    }
    size_t prev_len = (size_t)(last - prev);
    return prev_len > 0 && strlen(last + 1) == prev_len && memcmp(prev, last + 1, prev_len) == 0;
}

static int callable_rank(const cbm_registry_t *r, const char *qn) {
    const char *label = r ? (const char *)cbm_ht_get(r->exact, qn) : NULL;
    if (!label) {
        return REG_RANK_UNKNOWN;
    }
    if (strcmp(label, "Variable") == 0 || strcmp(label, "Field") == 0) {
        return REG_RANK_DATA;
    }
    bool callable = strcmp(label, "Function") == 0 || strcmp(label, "Method") == 0;
    /* A constructor shares its type's name, so a bare `Status` (a base class,
     * a declaration, `Status(...)`) ties between the class and `Status.Status`.
     * The name means the type: ranking the constructor as a callable lost
     * rocksdb 145 INHERITS and ~9k class USAGE edges to constructors. It
     * ranks below every other definition, the QN order cannot pick it over
     * its own type either in line or out of line, and a real same-named
     * function (`BytewiseComparator()`) still wins. A constructor is a Method
     * (or its Declaration / OverloadSet): a free Function named after its
     * module (`parse` in parse.c, QN `parse.parse`) is not one. */
    if ((strcmp(label, "Method") == 0 || strcmp(label, "OverloadSet") == 0 ||
         strcmp(label, "Declaration") == 0) &&
        constructor_qn(qn)) {
        return REG_RANK_CONSTRUCTOR;
    }
    return callable ? REG_RANK_CALLABLE : REG_RANK_OTHER_DEF;
}

/* A .NET reference assembly (`src/libraries/<Asm>/ref/<Asm>.cs`) declares an
 * assembly's public surface with `throw null` bodies in one shallow file; a
 * call that could equally mean the implementation means the implementation.
 * C# only (registered through cbm_registry_add_lang): elsewhere a `ref`
 * directory is an ordinary name. */
static bool csharp_reference_stub(const cbm_registry_t *r, const char *qn) {
    return r && r->csharp_ref_stubs && cbm_ht_get(r->csharp_ref_stubs, qn) != NULL;
}

/* The reference-assembly layout itself: src/libraries/<Asm>/ref/<file>.cs,
 * where <Asm> is a dotted assembly name and the file's first segment is one
 * of its segments (`System.Runtime.ref.System.Runtime...`,
 * `System.Linq.Parallel.ref.System.Linq...`). A source folder or namespace
 * that is merely called `ref` (`app.ref.Helpers`) repeats nothing and is not
 * a stub. Only the CSHARP_REF_ASM_SEGMENTS segments before `ref` are asked. */
enum { CSHARP_REF_ASM_SEGMENTS = 4 };

static bool csharp_reference_assembly_qn(const char *qn) {
    static const char marker[] = ".ref.";
    const size_t marker_len = sizeof(marker) - SKIP_ONE;
    for (const char *hit = strstr(qn, marker); hit; hit = strstr(hit + SKIP_ONE, marker)) {
        const char *next = hit + marker_len;
        size_t next_len = strcspn(next, ".");
        const char *end = hit;
        for (int k = 0; k < CSHARP_REF_ASM_SEGMENTS && end > qn; k++) {
            const char *seg = end;
            while (seg > qn && seg[-1] != '.') {
                seg--;
            }
            if ((size_t)(end - seg) == next_len && next_len > 0 &&
                strncmp(seg, next, next_len) == 0) {
                return true;
            }
            end = seg > qn ? seg - SKIP_ONE : qn;
        }
    }
    return false;
}

/* Total order among candidates that tie on candidate_score. Bucket position
 * (registration order) must never decide (upstream's kernel probe:
 * `dev_name` flipping between twenty same-named struct fields, `sg_set_buf`
 * between include/linux and tools/virtio). The rule, a pure function of the
 * candidate set (O9):
 *   1. the more plainly callable candidate (`dev_name` the function over the
 *      struct fields; Kotlin `where(...)` the method over the property); a
 *      constructor ranks after its type (callable_rank);
 *   2. for C#, an implementation over a reference-assembly stub;
 *   3. the lexicographically smaller QN (include/linux over tools/virtio).
 * Nesting depth is deliberately not a criterion (upstream 51364158): "least
 * nested wins" sent django's `Model.objects.filter` to the template
 * `Library.filter`, one segment shallower than `QuerySet.filter`.
 * `best_rank` is callable_rank(r, best), cached by the caller so a tie costs
 * one label lookup. */
static bool candidate_outranks_on_tie(const cbm_registry_t *r, const char *candidate,
                                      int candidate_rank, const char *best, int best_rank) {
    if (candidate_rank != best_rank) {
        return candidate_rank < best_rank;
    }
    bool cs = csharp_reference_stub(r, candidate);
    bool bs = csharp_reference_stub(r, best);
    if (cs != bs) {
        return !cs;
    }
    return strcmp(candidate, best) < 0;
}

/* Pick candidate with highest composite score (test-deprioritization + namespace
 * proximity), ties settled by candidate_outranks_on_tie. `caller_test`: see
 * candidate_score. */
static const char *best_by_import_distance(const cbm_registry_t *r, const char **candidates,
                                           int count, const char *module_qn,
                                           const test_caller_t *caller_test) {
    const char *best = NULL;
    int best_score = CBM_NOT_FOUND;
    int best_rank = REG_RANK_UNKNOWN;
    bool best_rank_known = false;
    /* A test caller does not rank candidates of another language when one of
     * its own is present: they would only be vetoed after resolution
     * (cbm_suppress_cross_language_suffix_match), and as test-penalty-free
     * production code they outranked the test helpers the call means (redis:
     * a Tcl test's `r` / `s` / `fail` lost tests/test_helper.tcl to C struct
     * Fields named r and s). */
    bool skip_foreign = false;
    if (caller_test && caller_test->lang < CBM_LANG_COUNT) {
        for (int i = 0; i < count && !skip_foreign; i++) {
            CBMLanguage cl = registry_entry_lang(r, candidates[i]);
            skip_foreign =
                cl == CBM_LANG_COUNT || same_language_family(caller_test->lang, cl, true);
        }
    }
    for (int i = 0; i < count; i++) {
        if (skip_foreign) {
            CBMLanguage cl = registry_entry_lang(r, candidates[i]);
            if (cl != CBM_LANG_COUNT && !same_language_family(caller_test->lang, cl, true)) {
                continue;
            }
        }
        int score = candidate_score(r, candidates[i], module_qn, caller_test);
        /* Score ties break on the candidates themselves (kind, C# stub, then
         * lexicographic QN), not array position — the candidate array order
         * reflects registry insertion order, and an order-sensitive pick let
         * equally-scored ambiguous names (e.g. two Makefiles both defining an
         * `echo` target) resolve differently between identical runs. The
         * kind is looked up only on a tie, and the best's only once. */
        if (score > best_score) {
            best_score = score;
            best = candidates[i];
            best_rank_known = false;
            continue;
        }
        if (score != best_score || !best) {
            continue;
        }
        if (!best_rank_known) {
            best_rank = callable_rank(r, best);
            best_rank_known = true;
        }
        int rank = callable_rank(r, candidates[i]);
        if (candidate_outranks_on_tie(r, candidates[i], rank, best, best_rank)) {
            best = candidates[i];
            best_rank = rank;
        }
    }
    return best;
}

/* ── Per-file is_import_reachable memoization cache ───────────────
 *
 * The hot path on kubernetes spends ~50% of resolve_calls CPU in
 * is_import_reachable's O(candidates × imports × strstr) scan. The
 * SAME candidate_qn is re-evaluated dozens of times per file because
 * the same callee_name appears in multiple call sites and each lookup
 * re-checks all candidates for that name.
 *
 * Cache life-cycle is per-FILE (because import_vals changes between
 * files). resolve_file_calls calls _begin at file entry and _end at
 * file exit. Thread-local so each worker has its own cache without
 * contention. */
static CBM_TLS CBMHashTable *_reach_cache = NULL;

/* Sentinels stored as values in the cache. NULL means "not cached".
 * We need two distinct non-NULL pointers to encode true/false. */
#define REACH_CACHE_TRUE ((void *)(uintptr_t)1)
#define REACH_CACHE_FALSE ((void *)(uintptr_t)2)

static void reach_cache_free_key(const char *key, void *val, void *ud) {
    (void)val;
    (void)ud;
    free((char *)key);
}

void cbm_registry_reach_cache_begin(int estimated_capacity) {
    if (_reach_cache) {
        /* Defensive: caller forgot to call _end. Clear and reuse. */
        cbm_ht_foreach(_reach_cache, reach_cache_free_key, NULL);
        cbm_ht_clear(_reach_cache);
        return;
    }
    if (estimated_capacity < 16)
        estimated_capacity = 16;
    _reach_cache = cbm_ht_create((uint32_t)estimated_capacity);
}

void cbm_registry_reach_cache_end(void) {
    if (!_reach_cache)
        return;
    cbm_ht_foreach(_reach_cache, reach_cache_free_key, NULL);
    cbm_ht_free(_reach_cache);
    _reach_cache = NULL;
}

/* ── Per-file import-map prefix → module-QN hash ──────────────────
 *
 * resolve_import_map does a linear strcmp scan over the per-file
 * import list for every call (and every usage, throw, rw, def). On
 * kubernetes typical files have 20-30 imports and ~200 calls. That's
 * 4000-6000 strcmps per file × 20K files = ~80M strcmps.
 *
 * Build a hash from prefix → module_qn ONCE per file at file entry.
 * Each lookup becomes O(1). Keys and values are BORROWED from the
 * caller's import_map — they outlive the cache scope. */
static CBM_TLS CBMHashTable *_import_map_cache = NULL;

void cbm_registry_import_map_cache_begin(const char **keys, const char **vals, int count) {
    if (_import_map_cache) {
        cbm_ht_free(_import_map_cache);
        _import_map_cache = NULL;
    }
    if (!keys || !vals || count <= 0)
        return;
    _import_map_cache = cbm_ht_create((uint32_t)count * 2u + 8u);
    if (!_import_map_cache)
        return;
    for (int i = 0; i < count; i++) {
        if (keys[i] && vals[i]) {
            cbm_ht_set(_import_map_cache, keys[i], (void *)(uintptr_t)vals[i]);
        }
    }
}

void cbm_registry_import_map_cache_end(void) {
    if (!_import_map_cache)
        return;
    /* Keys/values borrowed from caller — no free callback needed. */
    cbm_ht_free(_import_map_cache);
    _import_map_cache = NULL;
}

/* Which same-name candidates a name guess may choose from. The Python flags
 * are set together with NAME_RULE_PY_BARE (resolve_python_bare). */
typedef enum : uint8_t {
    NAME_RULE_ANY = 0,
    NAME_RULE_C_CALL = 1,      /* bare C call: no Field, no Method */
    NAME_RULE_PY_BARE = 2,     /* bare Python name: no Method */
    NAME_RULE_PY_OWN = 4,      /* ... except one of a class of this file (class body) */
    NAME_RULE_PY_WRITE = 8,    /* ... and nothing else: an assignment */
    NAME_RULE_PY_DOTTED = 16,  /* dotted Python name: no Method on a module receiver */
    NAME_RULE_CPP_SCOPED = 32, /* C++: a namespace of the calling file may hold the name */
} name_rule_t;

/* ── Per-file full-result cache for cbm_registry_resolve ──────────
 *
 * THE big one: 98.7% of resolve_calls CPU on kubernetes lives inside
 * cbm_registry_resolve's strategy chain (suffix_match iterating
 * hundreds of candidates per common name like "Get"/"Add"/"New"
 * × 1M LSP-miss calls = ~800s of work).
 *
 * Since module_qn is CONSTANT per file, the resolution for a given
 * callee_name within a file is also constant — same name resolves
 * to the same QN every time. Cache the full cbm_resolution_t result
 * keyed by callee_name; first lookup does the full chain, repeats
 * are O(1). On K8s a typical file has ~200 calls but only ~50
 * unique callee_names → ~75% hit rate → ~75% of the resolve cost
 * eliminated. */
typedef struct {
    cbm_resolution_t res;
    size_t scope_len;  /* raw and Python-scoped requests may share one file cache */
    uint8_t name_rule; /* name_rule_t: a call and a reference to the same name share the key */
    bool calls_path;   /* a call and a reference to the same name share it too */
    bool cs_keywords;  /* a C# call and a C# reference to the same name share it too */
    bool caller_test;  /* a test and a production function of one file share it too */
} resolve_cache_entry_t;

static CBM_TLS CBMHashTable *_resolve_cache = NULL;
/* Entries are malloc'd; keys are strdup'd. Both freed in _end. */

static void resolve_cache_free_entry(const char *key, void *val, void *ud) {
    (void)ud;
    free((char *)key);
    free(val);
}

void cbm_registry_resolve_cache_begin(int estimated_capacity) {
    if (_resolve_cache) {
        cbm_ht_foreach(_resolve_cache, resolve_cache_free_entry, NULL);
        cbm_ht_free(_resolve_cache);
        _resolve_cache = NULL;
    }
    if (estimated_capacity < 32)
        estimated_capacity = 32;
    _resolve_cache = cbm_ht_create((uint32_t)estimated_capacity);
}

void cbm_registry_resolve_cache_end(void) {
    if (!_resolve_cache)
        return;
    cbm_ht_foreach(_resolve_cache, resolve_cache_free_entry, NULL);
    cbm_ht_free(_resolve_cache);
    _resolve_cache = NULL;
}

/* The file being resolved (cbm_registry_index_file_begin). */
static CBM_TLS const cbm_gbuf_t *_index_gbuf = NULL;
static CBM_TLS const char *_index_rel = NULL;

/* Rust: a module import of `net/mod.rs` ("p.src.net.mod") reaches the modules
 * below net/ too ("p.src.net.tcp"): the file is the root of that subtree. Other
 * languages give a file named mod no such meaning. */
static bool rust_mod_reaches(const char *cand_mod, const char *import_val) {
    static const char leaf[] = ".mod";
    const size_t rel_len = _index_rel ? strlen(_index_rel) : 0;
    const size_t len = strlen(import_val);
    return rel_len > 3 && strcmp(_index_rel + rel_len - 3, ".rs") == 0 && len >= sizeof(leaf) &&
           strcmp(import_val + len - (sizeof(leaf) - SKIP_ONE), leaf) == 0 &&
           strncmp(cand_mod, import_val, len - 3) == 0;
}

/* No segment of `qn` between `from` and `to` ends the name of a registered
 * symbol: what is there are namespaces. */
static bool cpp_only_namespaces(const cbm_registry_t *r, const char *qn, size_t from, size_t to) {
    char prefix[CBM_SZ_1K];
    if (to >= sizeof(prefix)) {
        return false;
    }
    for (size_t i = from; i <= to; i++) {
        if (i > from && (i == to || qn[i] == '.')) {
            memcpy(prefix, qn, i);
            prefix[i] = '\0';
            if (cbm_ht_get(r->exact, prefix)) {
                return false;
            }
        }
    }
    return true;
}

/* Only namespaces stand between the C++ `candidate_qn` and the module of the
 * included file `import_val` names (`<stem>.h.__file__`; the module is the stem). */
static bool cpp_include_holds(const cbm_registry_t *r, const char *candidate_qn,
                              const char *import_val) {
    static const char file_mark[] = ".__file__";
    size_t len = strlen(import_val);
    if (len < sizeof(file_mark) ||
        strcmp(import_val + len - (sizeof(file_mark) - SKIP_ONE), file_mark) != 0) {
        return false;
    }
    len -= sizeof(file_mark) - SKIP_ONE;
    while (len > 0 && import_val[len - SKIP_ONE] != '.') { /* the extension */
        len--;
    }
    const char *leaf = strrchr(candidate_qn, '.');
    return len > SKIP_ONE && leaf && strncmp(candidate_qn, import_val, len) == 0 &&
           (size_t)(leaf - candidate_qn) > len &&
           cpp_only_namespaces(r, candidate_qn, len, (size_t)(leaf - candidate_qn));
}

/* ... and the candidate is a symbol at namespace level, no member. */
static bool cpp_include_defines(const cbm_registry_t *r, const char *candidate_qn,
                                const char *import_val) {
    /* `Status DB::Put(...)` in a .cc: its class is registered under the header. */
    const char *label = cbm_registry_label_of(r, candidate_qn);
    if (label && (strcmp(label, "Method") == 0 || strcmp(label, "Field") == 0)) {
        return false;
    }
    return cpp_include_holds(r, candidate_qn, import_val);
}

/* Check if candidate's module prefix appears in import map values.
 * Uses stack buffer to avoid malloc/free per call in hot resolution loop.
 * Per-file memoization via TLS cache: repeated lookups of the same
 * candidate_qn (same name appears in many call sites) become O(1)
 * after the first computation. */
static bool is_import_reachable(const cbm_registry_t *r, const char *candidate_qn,
                                const char **import_vals, int import_count) {
    if (_reach_cache) {
        void *cached = (void *)cbm_ht_get(_reach_cache, candidate_qn);
        if (cached == REACH_CACHE_TRUE)
            return true;
        if (cached == REACH_CACHE_FALSE)
            return false;
    }

    char cand_mod[CBM_SZ_512];
    const char *last = strrchr(candidate_qn, '.');
    if (last) {
        size_t len = (size_t)(last - candidate_qn);
        if (len >= sizeof(cand_mod)) {
            len = sizeof(cand_mod) - SKIP_ONE;
        }
        memcpy(cand_mod, candidate_qn, len);
        cand_mod[len] = '\0';
    } else {
        snprintf(cand_mod, sizeof(cand_mod), "%s", candidate_qn);
    }
    bool reachable = false;
    for (int i = 0; i < import_count; i++) {
        if (strstr(cand_mod, import_vals[i]) || strstr(import_vals[i], cand_mod) ||
            rust_mod_reaches(cand_mod, import_vals[i])) {
            reachable = true;
            break;
        }
    }
    if (!reachable && last && import_count > 0) {
        CBMLanguage lang = registry_entry_lang(r, candidate_qn);
        for (int i = 0; (lang == CBM_LANG_CPP || lang == CBM_LANG_CUDA) && i < import_count; i++) {
            if (cpp_include_defines(r, candidate_qn, import_vals[i])) {
                reachable = true;
                break;
            }
        }
    }

    if (_reach_cache) {
        char *kdup = strdup(candidate_qn);
        if (kdup) {
            cbm_ht_set(_reach_cache, kdup, reachable ? REACH_CACHE_TRUE : REACH_CACHE_FALSE);
        }
    }
    return reachable;
}

/* Scale confidence inversely with candidate count. */
static double candidate_count_penalty(double base, int count) {
    if (count <= REG_MIN_CANDIDATES) {
        return base;
    }
    return base * fmin(REG_FULL_CONF, CANDIDATE_PENALTY_CAP / (double)count);
}

static cbm_resolution_t empty_result(void) {
    cbm_resolution_t r = {0};
    return r;
}

/* ── Perl builtin guard (#459 follow-up: call-graph noise) ──────────
 * Curated subset of perlfunc core builtins. When a Perl CALL resolves
 * only by the generic short-name matcher (no LSP, no import, after the
 * same-module/name-lookup chain), a builtin name like `push`/`shift`/
 * `keys` must NOT be wired to a project sub that merely shares the name
 * — that is virtually always a false positive. A genuine intra-project
 * call is resolved by earlier (LSP/textual) stages before this guard.
 * MUST stay sorted ASCII-ascending for bsearch. */
static const char *const PERL_BUILTINS[] = {
    "abs",       "atan2",   "binmode", "bless",     "caller",   "chdir",    "chmod",   "chomp",
    "chop",      "chown",   "chr",     "chroot",    "close",    "closedir", "cos",     "defined",
    "delete",    "die",     "do",      "each",      "eof",      "eval",     "exec",    "exists",
    "exit",      "fork",    "gmtime",  "goto",      "grep",     "hex",      "index",   "int",
    "join",      "keys",    "last",    "lc",        "lcfirst",  "length",   "local",   "localtime",
    "log",       "lstat",   "map",     "mkdir",     "my",       "next",     "oct",     "open",
    "opendir",   "ord",     "our",     "pop",       "pos",      "print",    "printf",  "push",
    "quotemeta", "rand",    "read",    "readdir",   "readline", "redo",     "ref",     "rename",
    "require",   "return",  "reverse", "rindex",    "rmdir",    "say",      "scalar",  "seek",
    "shift",     "sin",     "sleep",   "sort",      "splice",   "split",    "sprintf", "sqrt",
    "srand",     "stat",    "substr",  "system",    "time",     "uc",       "ucfirst", "undef",
    "unlink",    "unshift", "values",  "wantarray", "warn",     "write",
};

static int perl_builtin_cmp(const void *key, const void *elem) {
    return strcmp((const char *)key, *(const char *const *)elem);
}

/* True if `name` is one of the curated Perl core builtins. Used to suppress
 * generic-resolver CALLS edges from Perl builtin invocations to project subs
 * that happen to share the builtin's name. Perl-scoped: callers gate on the
 * file language so no other language's resolution is affected. */
bool cbm_perl_is_builtin(const char *name) {
    if (!name || !name[0]) {
        return false;
    }
    return bsearch(name, PERL_BUILTINS, sizeof(PERL_BUILTINS) / sizeof(PERL_BUILTINS[0]),
                   sizeof(PERL_BUILTINS[0]), perl_builtin_cmp) != NULL;
}

/* Decide whether a *resolved* Perl call edge is generic-resolver noise that
 * should be suppressed (#476). Returns true only for Perl, only for a builtin
 * invocation or a method call, and only when the registry landed the match via
 * a WEAK short-name strategy. High-confidence import/same-module strategies
 * (same_module, import_map, import_map_suffix) are KEPT so a genuine same-file
 * or imported call to a builtin-named sub still resolves — only the weak
 * short-name guesses (suffix_match, unique_name) are dropped. `strategy` is the
 * cbm_resolution_t.strategy of a non-empty match;
 * NULL/empty (no match) returns false. Pure + side-effect-free so the
 * suppression contract is unit-testable without a full pipeline. */
bool cbm_perl_suppress_generic_match(bool is_perl, bool is_method, const char *callee_name,
                                     const char *strategy) {
    if (!is_perl) {
        return false;
    }
    if (!(is_method || cbm_perl_is_builtin(callee_name))) {
        return false;
    }
    if (!strategy || !strategy[0]) {
        return false;
    }
    if (strcmp(strategy, "same_module") == 0 || strcmp(strategy, "import_map") == 0 ||
        strcmp(strategy, "import_map_suffix") == 0) {
        return false; /* high-confidence import/same-module match — keep the genuine edge */
    }
    return true; /* weak short-name match (suffix_match / unique_name / …) → drop */
}

/* The weak short-name strategies that actually reach the call-resolution
 * guards: the registry's suffix_match / unique_name and the parallel
 * field_type_hint. "fuzzy" is listed as defensive insurance only —
 * cbm_registry_fuzzy_resolve is not wired into the sequential/parallel resolvers
 * today, so it never reaches these helpers, but naming it keeps a future wiring
 * from silently reintroducing the noise. Everything else — same_module /
 * import_map / import_map_suffix / qualified_suffix / callee_suffix /
 * service_pattern / lsp_* — is a receiver- or import-aware match and is KEPT.
 *
 * Shared by BOTH weak-call guards below so the drop-list exists exactly once: a
 * list that drifted between the member guard and the local-binding guard would
 * make the two disagree about what "weak" means. */
bool cbm_weak_short_name_strategy(const char *strategy) {
    if (!strategy || !strategy[0]) {
        return false;
    }
    return strcmp(strategy, "suffix_match") == 0 || strcmp(strategy, "unique_name") == 0 ||
           strcmp(strategy, "field_type_hint") == 0 || strcmp(strategy, "fuzzy") == 0;
}

bool cbm_go_suppress_textual_field_call(bool is_go, const char *target_label,
                                        const char *strategy) {
    /* Companion of the #1942 reference guard, for CALLS. Once Go struct fields
     * are graph nodes (#1935) the short-name registry offers them as call
     * targets, so `ctx.Err()` bound a project struct's `Err` field and
     * `strings.Count()` a `Count` field by unique_name / suffix_match /
     * field_type_hint. A Go call can reach a field only through a selector on
     * a func-typed field, and the type-aware Go LSP resolves that shape; every
     * textual (non-lsp_*) strategy is a bare-name guess here. Go only: other
     * languages keep their existing member-call guards. */
    if (!is_go || !target_label || strcmp(target_label, "Field") != 0) {
        return false;
    }
    return !strategy || strncmp(strategy, "lsp_", 4) != 0;
}

bool cbm_suppress_bare_field_ref(CBMLanguage lang, bool is_member_access,
                                 const char *target_label) {
    /* #1942/#1962: a bare Go identifier can never denote a struct field --
     * field access is always a selector expression (x.f). The extractor
     * strips the receiver before the resolver runs (resolve_lhs_write_name
     * records the trailing field name; is_reference_node records the inner
     * field_identifier), so the reference TEXT cannot carry the distinction --
     * the recorded is_member_access shape can. Only a reference that was never
     * the member half of a selector is refused a Field bind.
     *
     * #2666: C has the same rule. A struct member is named only as the member
     * half of `a.b`, `a->b` or a designator `.b`, all recorded as
     * field_identifier; a bare C identifier (a macro argument such as
     * RUN_SELECTED_SUITE(mcp), a stray name in an unexpanded macro body) is
     * never one. The call path already drops a bare C call onto a Field
     * (cbm_call_onto_field_policy).
     *
     * Go- and C-gated: a C#/Java/C++/Python method body legitimately
     * references its own members bare, so a global veto would break those
     * languages. A `.h` is parsed as C++ and keeps that behavior. */
    if ((lang != CBM_LANG_GO && lang != CBM_LANG_C) || is_member_access || !target_label) {
        return false;
    }
    return strcmp(target_label, "Field") == 0;
}

/* Dynamic-language analogue of the Perl guard above (#592/#606/#1276
 * direction; precedent #477). A member call `x.foo()` reaches the weak textual
 * cascade ONLY when the language's LSP could not resolve the receiver type —
 * type-resolved calls win via lsp_* strategies before the registry runs.
 * Binding such a call to a project symbol by a weak short-name strategy
 * fabricates a CALLS edge (`re.test()` -> SalesforceRestClient.test,
 * `accelerator.print()` -> MockAccelerator.print). Drop ONLY the weak
 * strategies; keep import/same-module/qualified-tail matches and every lsp_*
 * strategy. Uses an EXPLICIT drop-list (not keep-list + default-drop) because
 * the parallel resolver runs lsp_* strategies through the same guard variable —
 * a default-drop would silently kill lsp_ts_method. Pure + side-effect-free so
 * the contract is unit-testable without a full pipeline.
 *
 * `enabled` is the per-language gate; cbm_suppress_weak_call below owns the
 * language set, so both resolvers read it from one place. */
bool cbm_suppress_weak_member_match(bool enabled, bool is_method, const char *strategy) {
    if (!enabled || !is_method) {
        return false;
    }
    return cbm_weak_short_name_strategy(strategy);
}

/* Go analog of the member guard above, same failure class (upstream #1906): a
 * selector call whose receiver the Go LSP could not type reaches the registry,
 * and a bare short-name strategy binds it to an arbitrary same-named project
 * symbol (`f.Close()` on an os.File -> a project `Close`, suffix_match over 15
 * candidates). Built on the shared drop-list so "weak" means one thing for
 * every guard; Go narrows it in one place only (unique_name below).
 * field_type_hint stays weak: it is a receiver-NAME match, not a declared-type
 * lookup (the parallel resolver no longer produces it for Go; a typed field
 * call such as `s.repo.Find()` resolves through the Go LSP). */
bool cbm_go_suppress_weak_method_match(bool is_go, bool is_method, const char *strategy,
                                       double confidence) {
    if (!is_go || !is_method || !cbm_weak_short_name_strategy(strategy)) {
        return false;
    }
    if (strcmp(strategy, "unique_name") != 0) {
        return true; /* suffix_match, field_type_hint, fuzzy */
    }
    /* unique_name is dropped only when PENALIZED: resolve_name_lookup scales
     * CONF_UNIQUE_NAME by DEFAULT_CONFIDENCE exactly when the lone candidate is
     * not reachable through the caller's imports, the stdlib/vendor hijack
     * shape (`io.Copy` -> a project `Copy`). An unpenalized unique_name target
     * sits inside the caller's import closure (or the file has no imports, e.g.
     * a same-package call) and is kept. */
    return confidence < CONF_UNIQUE_NAME;
}

bool cbm_go_suppress_bare_init_bind(bool is_go, bool is_member, const char *name,
                                    const char *strategy, const char *target_label) {
    /* Upstream 4a78fe6a. The Go spec gives `init` no binding in the package
     * block: init functions "cannot be referred to from anywhere in a
     * program", and a method or field named init is reached only through a
     * selector (`x.init()`, `e.init`), which arrives here as is_member and is
     * left alone. So a BARE `init` is always a local name: a closure
     * (`init := func(ctx) {...}; init(ctx)`), a parameter, or the `package
     * init` clause of a directory named init. None of them is a project node.
     *
     * Every Go Function named init is a package init, so that target is
     * refused for every registry strategy (with per-file init QNs the old
     * same_module bind misses, and the name fallback would pick an unrelated
     * init). A Method or Field namesake is refused when only the name found
     * it (the shared weak drop-list). lsp_* answers are untouched: the
     * sequential resolver emits them before its registry guards run, so
     * refusing one here would split the two resolvers. Go-gated: elsewhere
     * `init` is an ordinary name. */
    if (!is_go || is_member || !name || strcmp(name, "init") != 0 || !target_label) {
        return false;
    }
    if (strategy && strncmp(strategy, "lsp_", strlen("lsp_")) == 0) {
        return false;
    }
    if (strcmp(target_label, "Function") == 0) {
        return true;
    }
    if (strcmp(target_label, "Method") == 0 || strcmp(target_label, "Field") == 0) {
        return cbm_weak_short_name_strategy(strategy);
    }
    return false;
}

static bool go_is_test_file_path(const char *path) {
    const size_t suffix_len = strlen("_test.go");
    size_t len = path ? strlen(path) : 0;
    return len >= suffix_len && strcmp(path + len - suffix_len, "_test.go") == 0;
}

bool cbm_go_suppress_non_test_to_test(CBMLanguage lang, const char *caller_file,
                                      const char *target_file, const char *strategy) {
    if (lang != CBM_LANG_GO || !caller_file || !caller_file[0]) {
        return false;
    }
    if (strategy && strncmp(strategy, "lsp_", strlen("lsp_")) == 0) {
        return false;
    }
    return go_is_test_file_path(target_file) && !go_is_test_file_path(caller_file);
}

/* Bare-call counterpart of the member guard above. A Python call `foo()` whose
 * callee identifier is bound as a parameter of an enclosing scope cannot be the
 * module-level `foo`: the parameter shadows it for the whole body. Binding such
 * a call to a project Function/Method by a weak short-name strategy fabricates
 * the edge by construction (`def _run_with_heavy_slot(run): run()` ->
 * SatoriLive.run).
 *
 * This is deliberately NOT keyed on the callee's spelling. A list of
 * "generic-looking" names (get / run / execute) asserts that certain spellings
 * are usually noise, which is a claim about corpus fashion rather than about
 * what the resolver knew — and it ages invisibly. A parameter binding is a fact
 * about THIS file's scope, decidable outright.
 *
 * `enabled` is the per-language gate, set by cbm_suppress_weak_call below.
 * Pure; unit-tested in test_registry.cpp. */
bool cbm_suppress_weak_local_binding_call(bool enabled, bool callee_is_locally_bound,
                                          const char *strategy) {
    if (!enabled || !callee_is_locally_bound) {
        return false;
    }
    return cbm_weak_short_name_strategy(strategy);
}

/* Import-binding counterpart of the parameter guard above (#2127). An import
 * binds the identifier for the whole module; when that import is external it
 * never materializes, and the chain falls through to project-wide short-name
 * strategies (`from unittest.mock import patch; patch()` -> a REST view's
 * `PkgConfigView.patch`). The caller decides whether the binding contradicts
 * the target (cbm_python_import_binding_contradicts: a SCOPE FACT about this
 * file, not a spelling list); only weak strategies are dropped, so import_map /
 * same_module / lsp_* edges are untouched. Pure; unit-tested in test_registry.c. */
bool cbm_suppress_weak_import_bound_call(bool enabled, bool import_binding_contradicts,
                                         const char *strategy) {
    if (!enabled || !import_binding_contradicts) {
        return false;
    }
    return cbm_weak_short_name_strategy(strategy);
}

/* ── External-import shadow guard (#1355) ───────────────────────────────── */

/* A module specifier that names a path inside the indexed tree ("./x", "../x",
 * "/abs/x", and on Windows "C:\x", "C:/x", "\\server\share\x") rather than an
 * external package. Package specifiers are everything else — "drizzle-orm",
 * "rxjs/operators", "@scope/pkg". FORK: Rust's `crate::`, `self::` and
 * `super::` paths are the same kind of in-tree spelling and count too. */
static bool specifier_is_relative(const char *module_path) {
    if (!module_path || !module_path[0]) {
        return false;
    }
    if (module_path[0] == '.' || module_path[0] == '/') {
        return true;
    }
    /* UNC share: \\server\share\... */
    if (module_path[0] == '\\' && module_path[1] == '\\') {
        return true;
    }
    /* Drive-letter absolute path: C:\repo\... or C:/repo/... */
    if (((module_path[0] >= 'A' && module_path[0] <= 'Z') ||
         (module_path[0] >= 'a' && module_path[0] <= 'z')) &&
        module_path[1] == ':' && (module_path[2] == '\\' || module_path[2] == '/')) {
        return true;
    }
    return cbm_str_starts_with(module_path, "crate::") ||
           cbm_str_starts_with(module_path, "self::") ||
           cbm_str_starts_with(module_path, "super::");
}

/* True when the specifier names a package that the indexed tree DECLARES — a
 * workspace sibling, not a third-party dependency. `indexed_packages` is the
 * pipeline's package map, keyed by the `name` of every manifest found in the
 * tree (package.json, go.mod, Cargo.toml, ...). A subpath specifier is walked
 * back one slash at a time ("drizzle-orm/pg-core" -> "drizzle-orm"); scoped
 * names keep their leading segment ("@scope/pkg/sub" -> "@scope/pkg").
 *
 * Deliberately a NAME test, not a resolution test: a workspace package usually
 * points `main` at a build artifact ("./index.cjs") that is not checked in, so
 * asking whether the entry file exists answers "no" for exactly the monorepos
 * this has to protect (upstream measured 1377 in-tree edges lost on
 * drizzle-orm without it). */
static bool specifier_names_indexed_package(const CBMHashTable *indexed_packages,
                                            const char *module_path) {
    if (!indexed_packages || !module_path || !module_path[0]) {
        return false;
    }
    if (cbm_ht_has(indexed_packages, module_path)) {
        return true;
    }
    char buf[CBM_SZ_512];
    if (strlen(module_path) >= sizeof(buf)) {
        return false;
    }
    snprintf(buf, sizeof(buf), "%s", module_path);
    for (char *slash = strrchr(buf, '/'); slash != NULL; slash = strrchr(buf, '/')) {
        *slash = '\0';
        if (cbm_ht_has(indexed_packages, buf)) {
            return true;
        }
    }
    return false;
}

/* True when the specifier is a package PATH the indexed tree itself DECLARES.
 * `declared_packages` is the pipeline's namespace map, keyed by the
 * dot-normalized `package` / `namespace` / `use` declaration of every indexed
 * file (cbm_pipeline_namespace_map_build): the JVM/CLR/PHP counterpart of the
 * manifest-name test above, since those languages have no specifier shape that
 * separates in-tree from third-party and their manifests name artifacts.
 *
 * The trailing member segment is walked off one at a time, like the
 * namespace-map lookup in cbm_pipeline_resolve_import_node:
 * `org.example.tests.shared.assertEquals` -> `org.example.tests.shared`.
 * `java.net.URL` walks to `java.net` then `java`, which no project file
 * declares, so it stays external. The walk has no floor, on purpose: a
 * third-party package under a declared prefix reads as in-tree and keeps the
 * edge it had before the guard — a suppressor must fail on that side. */
static bool specifier_names_declared_package(const CBMHashTable *declared_packages,
                                             const char *module_path) {
    if (!declared_packages || !module_path || !module_path[0]) {
        return false;
    }
    char buf[CBM_SZ_512];
    if (strlen(module_path) >= sizeof(buf)) {
        return false;
    }
    snprintf(buf, sizeof(buf), "%s", module_path);
    char *brace = strchr(buf, '{');
    if (brace) {
        *brace = '\0'; /* grouped import — the prefix is the package */
    }
    char *alias = strstr(buf, " as ");
    if (alias) {
        *alias = '\0';
    }
    /* Separator normalization mirrors the map builder's: PHP writes `\`, some
     * grammars `::` or `/`. */
    for (char *p = buf; *p; p++) {
        if (*p == '\\' || *p == ':' || *p == '/') {
            *p = '.';
        }
    }
    /* Collapse the empty segments "::" just produced, then strip glob and
     * separator noise off the tail. */
    for (char *dd = strstr(buf, ".."); dd != NULL; dd = strstr(buf, "..")) {
        memmove(dd, dd + SKIP_ONE, strlen(dd + SKIP_ONE) + SKIP_ONE);
    }
    size_t len = strlen(buf);
    while (len > 0 && (buf[len - SKIP_ONE] == '*' || buf[len - SKIP_ONE] == '.' ||
                       buf[len - SKIP_ONE] == ' ')) {
        buf[--len] = '\0';
    }
    if (buf[0] == '\0') {
        return false;
    }
    if (cbm_ht_has(declared_packages, buf)) {
        return true;
    }
    for (char *dot = strrchr(buf, '.'); dot != NULL; dot = strrchr(buf, '.')) {
        *dot = '\0';
        if (cbm_ht_has(declared_packages, buf)) {
            return true;
        }
    }
    return false;
}

static bool import_map_binds(const char **import_map_keys, int import_map_count,
                             const char *local_name) {
    if (!import_map_keys || import_map_count <= 0) {
        return false;
    }
    for (int i = 0; i < import_map_count; i++) {
        if (import_map_keys[i] && strcmp(import_map_keys[i], local_name) == 0) {
            return true;
        }
    }
    return false;
}

/* See pipeline.h. `import { eq } from "drizzle-orm"` binds `eq` in this file's
 * scope. When the package is not part of the indexed tree it materializes no
 * IMPORTS edge, so the import map has no entry, strategies 1-2 miss, and the
 * project-wide guesses attach `eq(users.id, id)` to whatever project symbol
 * shares the simple name. The import statement is positive evidence, from the
 * caller's own source, that the identifier does NOT denote that symbol.
 *
 * Fires only when ALL of: the callee is a BARE identifier; the strategy is a
 * project-wide guess (cbm_weak_short_name_strategy); the file imports that
 * exact local name from a specifier that is neither relative, nor a package
 * the tree's manifests name, nor a package path the tree's files declare; and
 * no import-map key binds the name. A name imported both from an in-tree and
 * from an external specifier keeps its edge whatever the import order. */
bool cbm_suppress_external_import_shadow(const char *callee_name, const char *strategy,
                                         const CBMImportArray *file_imports,
                                         const char **import_map_keys, int import_map_count,
                                         const CBMHashTable *indexed_packages,
                                         const CBMHashTable *declared_packages) {
    if (!callee_name || !callee_name[0] || !cbm_weak_short_name_strategy(strategy)) {
        return false;
    }
    if (strchr(callee_name, '.') != NULL || strstr(callee_name, "::") != NULL) {
        return false;
    }
    if (!file_imports || file_imports->count <= 0 || !file_imports->items) {
        return false;
    }
    if (import_map_binds(import_map_keys, import_map_count, callee_name)) {
        return false;
    }
    bool external_binding = false;
    for (int i = 0; i < file_imports->count; i++) {
        const CBMImport *imp = &file_imports->items[i];
        if (!imp->local_name || !imp->module_path || strcmp(imp->local_name, callee_name) != 0) {
            continue;
        }
        if (specifier_is_relative(imp->module_path) ||
            specifier_names_indexed_package(indexed_packages, imp->module_path) ||
            specifier_names_declared_package(declared_packages, imp->module_path)) {
            if (imp->local_name_synthesized) {
                continue; /* `import './x'` binds no name, so `x` can still be external */
            }
            return false; /* an in-tree binding for this name — never suppress */
        }
        external_binding = true;
    }
    return external_binding;
}

const char *cbm_go_external_import_path(const char *package, const CBMImportArray *file_imports,
                                        const char **import_map_keys, int import_map_count,
                                        const CBMHashTable *indexed_packages) {
    if (!package || !package[0] || !indexed_packages) {
        return NULL;
    }
    const char *path = package;
    for (int i = 0; file_imports && i < file_imports->count; i++) {
        const CBMImport *imp = &file_imports->items[i];
        if (!imp->local_name || !imp->module_path ||
            (strcmp(imp->local_name, package) != 0 && strcmp(imp->module_path, package) != 0)) {
            continue;
        }
        if (import_map_binds(import_map_keys, import_map_count, imp->local_name)) {
            return NULL;
        }
        path = imp->module_path;
        break;
    }
    return specifier_names_indexed_package(indexed_packages, path) ? NULL : path;
}

/* ── Python builtin-type members ─────────────────────────────────────────
 * Methods of Python's builtin types (str, bytes, list, dict, set, file objects)
 * plus the builtin functions that appear as attribute calls. Like PERL_BUILTINS
 * this is a fact about the LANGUAGE, not about corpus fashion: a member call
 * whose name is a builtin's own method — `parts.extend(...)`, `line.strip()`,
 * `d.items()` — is that builtin's method whenever the receiver is untyped, so a
 * project symbol that merely shares the spelling must not bind. MUST stay
 * sorted ASCII-ascending for bsearch. */
static const char *const PYTHON_BUILTIN_MEMBERS[] = {
    "add",        "append",       "capitalize",
    "casefold",   "center",       "clear",
    "close",      "copy",         "count",
    "decode",     "difference",   "discard",
    "encode",     "endswith",     "expandtabs",
    "extend",     "fileno",       "find",
    "flush",      "format",       "get",
    "index",      "insert",       "intersection",
    "isalnum",    "isalpha",      "isdecimal",
    "isdigit",    "isidentifier", "islower",
    "isnumeric",  "isprintable",  "isspace",
    "issubset",   "issuperset",   "istitle",
    "isupper",    "items",        "join",
    "keys",       "ljust",        "lower",
    "lstrip",     "partition",    "pop",
    "popitem",    "print",        "read",
    "readable",   "readline",     "readlines",
    "remove",     "replace",      "reverse",
    "rfind",      "rindex",       "rjust",
    "rpartition", "rsplit",       "rstrip",
    "seek",       "setdefault",   "sort",
    "split",      "splitlines",   "startswith",
    "strip",      "swapcase",     "symmetric_difference",
    "tell",       "title",        "truncate",
    "union",      "update",       "upper",
    "values",     "writable",     "write",
    "writelines", "zfill",
};

static int python_builtin_member_cmp(const void *key, const void *elem) {
    return strcmp((const char *)key, *(const char *const *)elem);
}

bool cbm_python_is_builtin_member(const char *name) {
    if (!name || !name[0]) {
        return false;
    }
    return bsearch(name, PYTHON_BUILTIN_MEMBERS,
                   sizeof(PYTHON_BUILTIN_MEMBERS) / sizeof(PYTHON_BUILTIN_MEMBERS[0]),
                   sizeof(PYTHON_BUILTIN_MEMBERS[0]), python_builtin_member_cmp) != NULL;
}

/* The member guard's one exemption. A Python member call whose receiver could
 * not be typed still carries real evidence when three facts line up: the callee
 * name has exactly ONE definition in the whole project (strategy unique_name),
 * the receiver is an attribute chain rooted at self/cls — an object the class
 * owns, not a parameter handed in — and the name is not a builtin type's own
 * method. `self.compiler.apply_converters()` names the only apply_converters in
 * django and nothing else it could mean exists (upstream measured 800 such
 * self-rooted edges dropped on django, every sampled one a real call). A bare
 * parameter receiver (`accelerator.backward()`, #1276's own case) carries no
 * ownership evidence and stays suppressed, as does every builtin-member name
 * (`self.parts.extend()`). Python only. */
bool cbm_weak_member_unique_name_exempt(bool is_python, bool receiver_is_self_attribute,
                                        const char *callee_name, const char *strategy) {
    if (!is_python || !receiver_is_self_attribute) {
        return false;
    }
    if (!strategy || strcmp(strategy, "unique_name") != 0) {
        return false;
    }
    if (!callee_name || !callee_name[0]) {
        return false;
    }
    return !cbm_python_is_builtin_member(simple_name(callee_name));
}

/* ── Same-module bound-receiver guard (#1128) ─────────────────────────────
 * Strategy 2 (same_module) looks a callee up in its own module twice: first the
 * whole callee (`Api.get` -> <module>.Api.get), then the name after the first
 * separator (`axios.get` -> <module>.get). The second lookup drops the
 * receiver, so a member call binds a module-level definition only because this
 * file happens to define one with the member's name: `axios.get(url)` in a file
 * with its own `function get()` became a 0.90 CALLS edge to that function. The
 * weak-member guard above deliberately keeps same_module, so this class needs a
 * guard of its own.
 *
 * Refusing every non-self receiver is wrong for this family: methods of an
 * object literal (`const context = { push() {} }`) and functions assigned onto
 * an object (`Translator.create = function create() {}`) are stored as plain
 * module-level functions, so `context.push()` reaching the module's `push`
 * through this lookup is usually right (2026-10-19 measurement on vuejs/core
 * and NodeBB). So the binding is refused only when the caller's own source
 * says the receiver is something else:
 *   - an import of this file: an ES `import` (default, namespace or named) or a
 *     CommonJS `const x = require(...)`, read from the file's import list;
 *   - an AMD dependency: a parameter of the factory passed to
 *     `define([...], function (dep) {...})` or `require([...], ...)`. AMD
 *     dependencies are not imports (they mint no IMPORTS edges), so the
 *     extractor's walk decides it per call (CBMCall.receiver_is_amd_dependency);
 *   - a builtin global of the JS runtime (`console.log`, `Math.max`,
 *     `JSON.parse`, `Object.keys`, `process.exit`, ...).
 * Only the receiver-dropping lookup is refused. When the whole callee matched
 * (`search.init()` -> <scope>.search.init: in NodeBB's chats.js that is the
 * AMD dependency's own module) the receiver is part of what matched. A local
 * name an import statement only synthesizes from its path (side-effect import,
 * re-export, `require('x').y`) binds nothing and does not count.
 * Self receivers (`this`/`super`) never reach it: the extractor leaves those
 * calls unflagged (is_method false). CommonJS `exports.get()` and
 * `module.exports.get()` name this module and are in neither list.
 *
 * It is a call-site suppressor, not a change to the strategy chain: the chain
 * also resolves type references, field types, reads/writes, SQL lineage and
 * the cross-LSP pass, for every language at once. Like the guards above it only
 * marks the plain-CALLS fall-through for dropping, so service and route edges
 * are unchanged. The language list lives here and both call sites read it
 * through this helper, so pass_calls.cpp and pass_parallel.cpp cannot drift: the
 * JS/TS family plus the hosts whose <script> bodies are JS/TS (the weak-member
 * guard's set without Python). Go must never join: its receiver methods carry
 * flat QNs that only this lookup reaches. */
static bool same_module_receiver_guard_lang(CBMLanguage lang) {
    return lang == CBM_LANG_JAVASCRIPT || lang == CBM_LANG_TYPESCRIPT || lang == CBM_LANG_TSX ||
           lang == CBM_LANG_HTML || lang == CBM_LANG_VUE || lang == CBM_LANG_SVELTE ||
           lang == CBM_LANG_ASTRO;
}

/* Builtin globals of the JS runtime (ECMAScript, browser, Node/CommonJS). Like
 * PERL_BUILTINS a fact about the language, not about corpus fashion. MUST stay
 * sorted ASCII-ascending for bsearch. */
static const char *const JS_BUILTIN_GLOBALS[] = {
    "Array",    "ArrayBuffer",    "Atomics",     "BigInt",
    "Boolean",  "Buffer",         "DataView",    "Date",
    "Error",    "Intl",           "JSON",        "Map",
    "Math",     "Number",         "Object",      "Promise",
    "Proxy",    "Reflect",        "RegExp",      "Set",
    "String",   "Symbol",         "URL",         "WeakMap",
    "WeakSet",  "WebAssembly",    "console",     "document",
    "global",   "globalThis",     "history",     "localStorage",
    "location", "navigator",      "performance", "process",
    "require",  "sessionStorage", "window",
};

/* Identifier bytes: ASCII letters, digits, `_`, `$`, and every byte of a
 * multi-byte UTF-8 sequence (a non-ASCII identifier is still one name). */
enum { JS_FIRST_NON_ASCII_BYTE = 0x80 };

static bool js_identifier_byte(unsigned char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' ||
           c == '$' || c >= JS_FIRST_NON_ASCII_BYTE;
}

/* Length of the identifier that roots `callee` when a member access (`.` or
 * `?.`) follows it, else 0: `axios.get` -> 5, `a.b.c` -> 1, `_store().get` ->
 * 0 (a call result is not a binding). The registry splits the callee at this
 * same first separator. */
static size_t js_receiver_root_len(const char *callee) {
    size_t n = 0;
    while (js_identifier_byte((unsigned char)callee[n])) {
        n++;
    }
    if (n == 0 || (callee[0] >= '0' && callee[0] <= '9')) {
        return 0;
    }
    if (callee[n] == '.' || (callee[n] == '?' && callee[n + SKIP_ONE] == '.')) {
        return n;
    }
    return 0;
}

static bool js_builtin_global(const char *root, size_t len) {
    char key[CBM_SZ_32];
    if (len >= sizeof(key)) {
        return false; /* longer than every table entry */
    }
    memcpy(key, root, len);
    key[len] = '\0';
    return bsearch(key, JS_BUILTIN_GLOBALS,
                   sizeof(JS_BUILTIN_GLOBALS) / sizeof(JS_BUILTIN_GLOBALS[0]),
                   sizeof(JS_BUILTIN_GLOBALS[0]), python_builtin_member_cmp) != NULL;
}

/* Per-file scan: imports.count is a file-local number, never the corpus, so
 * this stays O(file) per call (the Python receiver check does the same). A
 * synthesized local (side-effect import, re-export, `require('x').y`) is the
 * path's last segment, not a name the file binds: `require('node:stream')`
 * must not make every `stream` parameter read as the stream module. */
static bool receiver_bound_by_import(const CBMImportArray *imports, const char *root, size_t len) {
    if (!imports) {
        return false;
    }
    for (int i = 0; i < imports->count; i++) {
        const CBMImport *imp = &imports->items[i];
        if (imp->local_name && !imp->local_name_synthesized &&
            strncmp(imp->local_name, root, len) == 0 && imp->local_name[len] == '\0') {
            return true;
        }
    }
    return false;
}

/* True when the same_module hit kept the receiver: the whole-callee lookup
 * matched `<scope>.search.init` for `search.init()`, so the receiver is part of
 * what matched, not dropped. That lookup is never this guard's business. */
static bool same_module_hit_kept_receiver(const char *callee_name, const char *resolved_qn) {
    size_t clen = strlen(callee_name);
    size_t qlen = strlen(resolved_qn);
    return qlen > clen && resolved_qn[qlen - clen - SKIP_ONE] == '.' &&
           strcmp(resolved_qn + (qlen - clen), callee_name) == 0;
}

bool cbm_suppress_same_module_bound_receiver(CBMLanguage lang, bool is_method,
                                             const char *callee_name, const char *resolved_qn,
                                             const char *strategy,
                                             const CBMImportArray *file_imports,
                                             bool receiver_is_amd_dependency) {
    if (!same_module_receiver_guard_lang(lang) || !is_method) {
        return false;
    }
    if (!strategy || strcmp(strategy, "same_module") != 0) {
        return false;
    }
    if (!callee_name || !resolved_qn || same_module_hit_kept_receiver(callee_name, resolved_qn)) {
        return false;
    }
    size_t len = js_receiver_root_len(callee_name);
    if (len == 0) {
        return false; /* no identifier receiver: `_store().get`, a bare call */
    }
    return receiver_is_amd_dependency || js_builtin_global(callee_name, len) ||
           receiver_bound_by_import(file_imports, callee_name, len);
}

/* The weak-call guards above, with their language set in ONE place. Both the
 * sequential (pass_calls.cpp) and parallel (pass_parallel.cpp) resolvers call
 * this, so a language added here reaches both and they cannot diverge. The
 * member guard and the bare-call local-binding guard cover Python and the JS/TS
 * family, whose extraction sets callee_is_locally_bound. */
bool cbm_suppress_weak_call(CBMLanguage lang, const CBMCall *call, const char *strategy) {
    bool member_lang = lang == CBM_LANG_PYTHON || lang == CBM_LANG_JAVASCRIPT ||
                       lang == CBM_LANG_TYPESCRIPT || lang == CBM_LANG_TSX ||
                       /* Files whose calls are embedded JS/TS (<script> bodies):
                        * the calls carry the JS receiver flag but the FILE
                        * language gated them out, so generated Dokka pages
                        * bound localStorage.getItem to a docs bundle (upstream
                        * probe: 4,207 junk edges on JetBrains/Exposed). */
                       lang == CBM_LANG_HTML || lang == CBM_LANG_VUE || lang == CBM_LANG_SVELTE ||
                       lang == CBM_LANG_ASTRO;
    bool js_family =
        lang == CBM_LANG_JAVASCRIPT || lang == CBM_LANG_TYPESCRIPT || lang == CBM_LANG_TSX;
    bool local_binding_lang = lang == CBM_LANG_PYTHON || js_family;
    /* `function Row({ icon: Badge }) { return <Badge/>; }` under `import { Badge }`: the
     * local hides the import too. (A flagged JS/TS name is never the import itself:
     * `require()` and AMD parameters are not flagged.) */
    if (js_family && call->callee_is_locally_bound && strategy &&
        (strcmp(strategy, "import_map") == 0 || strcmp(strategy, "import_map_suffix") == 0)) {
        return true;
    }
    bool weak_member = cbm_suppress_weak_member_match(member_lang, call->is_method, strategy) &&
                       !cbm_weak_member_unique_name_exempt(lang == CBM_LANG_PYTHON,
                                                           call->receiver_is_self_attribute,
                                                           call->callee_name, strategy);
    return weak_member || cbm_suppress_weak_local_binding_call(
                              local_binding_lang, call->callee_is_locally_bound, strategy);
}

bool cbm_java_suppress_call_to_data_member(bool is_java, const char *target_label) {
    /* A Java call expression never names data (upstream f4c89711). `p.x()` is a
     * method invocation whatever `x` spells elsewhere in the tree, so a CALLS
     * edge into a Variable or a Field is a spelling collision and not a call.
     *
     * The bind is reached when the type-aware resolver finds no method to
     * return: a record's accessors are implicit, so `record Point(double x,
     * double y, double z)` declares no `x()`, and every `p.x()` fell through to
     * the short-name registry -- which matches the first `x` anywhere in the
     * project, typically an unrelated class's private field (upstream measured
     * 278 of 2444 CALLS edges on a 600-file Java tree). A static import of a
     * field (`import static Owner.activeCount; activeCount()`) reaches the
     * same bind through the LSP path.
     *
     * Java-gated, like the Go guard above, because the veto is only sound
     * where no callable name can be anything but a method: Kotlin properties
     * hold function values (`val f: () -> Unit; f()`) and C has function
     * pointers, so both legitimately call through data. */
    if (!is_java || !target_label) {
        return false;
    }
    return strcmp(target_label, "Variable") == 0 || strcmp(target_label, "Field") == 0;
}

/* ── Lifecycle ──────────────────────────────────────────────────── */

cbm_registry_t *cbm_registry_new(void) {
    cbm_registry_t *r = (cbm_registry_t *)calloc(CBM_ALLOC_ONE, sizeof(cbm_registry_t));
    if (!r) {
        return NULL;
    }
    r->exact = cbm_ht_create(CBM_SZ_1K);
    r->by_name = cbm_ht_create(CBM_SZ_512);
    return r;
}

static void free_label(const char *key, void *value, void *ud) {
    (void)ud;
    (void)value; /* interned in the registry's label_pool */
    free((void *)key);
}

static void free_qn_array(const char *key, void *value, void *ud) {
    (void)ud;
    qn_array_t *arr = (qn_array_t *)value;
    if (arr) {
        /* items borrow the exact map's keys — freed there, not here */
        cbm_da_free(arr);
        free(arr);
    }
    free((void *)key);
}

void cbm_registry_free(cbm_registry_t *r) {
    if (!r) {
        return;
    }
    /* by_name first: its items borrow exact's keys. */
    cbm_ht_foreach(r->by_name, free_qn_array, NULL);
    cbm_ht_free(r->by_name);
    if (r->csharp_ref_stubs) {
        cbm_ht_free(r->csharp_ref_stubs); /* keys borrowed from exact */
    }
    if (r->test_qns) {
        cbm_ht_free(r->test_qns); /* keys borrowed from exact */
    }
    cbm_ht_foreach(r->exact, free_label, NULL);
    cbm_ht_free(r->exact);
    for (int i = 0; i < r->label_pool_n; i++) {
        free(r->label_pool[i]);
        for (int j = 0; j <= (int)CBM_LANG_COUNT; j++) {
            free(r->label_lang[i][j]);
        }
    }
    free(r);
}

/* ── Registration ────────────────────────────────────────────────── */

static bool registry_label_is_callable(const char *label) {
    return label && (strcmp(label, "Function") == 0 || strcmp(label, "Method") == 0);
}

/* Whether `qualified_name` sits inside a def of its OWN file: only prefixes
 * strictly longer than `module_prefix_len` (cbm_pipeline_fqn_symbol_prefix_len
 * of the defining file) count. A package's __init__.py can define a function
 * whose QN equals a submodule's (poetry: layouts/__init__.py `def layout` vs
 * layouts/layout.py), so an unbounded walk read the submodule's classes as
 * that function's locals -- and the answer depended on which file registered
 * first (upstream 9b5139d7). */
bool cbm_registry_qn_is_function_local(const cbm_registry_t *r, const char *qualified_name,
                                       size_t module_prefix_len) {
    char scope[CBM_SZ_512];
    size_t len = qualified_name ? strlen(qualified_name) : 0;
    size_t floor = module_prefix_len;
    if (!r || floor == 0 || len <= floor || len >= sizeof(scope) || qualified_name[floor] != '.') {
        return false;
    }
    memcpy(scope, qualified_name, len + SKIP_ONE);
    for (char *dot = strrchr(scope, '.'); dot && (size_t)(dot - scope) > floor;
         dot = strrchr(scope, '.')) {
        *dot = '\0';
        if (registry_label_is_callable((const char *)cbm_ht_get(r->exact, scope))) {
            return true;
        }
    }
    return false;
}

void cbm_registry_add(cbm_registry_t *r, const char *name, const char *qualified_name,
                      const char *label, bool is_test) {
    cbm_registry_add_lang_in_module(r, name, qualified_name, label, CBM_LANG_COUNT, 0, is_test);
}

/* Store `qualified_name` in the exact map (QN -> interned label) and return the
 * registry's owned copy of the QN, or NULL when it is already present, the
 * label pool is exhausted, or the copy cannot be allocated. The by-name index
 * is the caller's business (cbm_registry_add_lang_in_module adds it; the
 * qualified-name-only registration and a Python function-local do not). */
static const char *registry_add_exact(cbm_registry_t *r, const char *qualified_name,
                                      const char *label, CBMLanguage lang) {
    /* Check for duplicate */
    if (cbm_ht_get(r->exact, qualified_name)) {
        return NULL;
    }

    /* Intern the label (bounded set; linear scan is fine at this size), then
     * its (label, language) block. */
    int li = -1;
    for (int i = 0; i < r->label_pool_n; i++) {
        if (strcmp(r->label_pool[i], label) == 0) {
            li = i;
            break;
        }
    }
    if (li < 0 && r->label_pool_n < (int)(sizeof(r->label_pool) / sizeof(r->label_pool[0]))) {
        r->label_pool[r->label_pool_n] = strdup(label);
        if (r->label_pool[r->label_pool_n]) {
            li = r->label_pool_n++;
        }
    }
    if (li < 0) {
        return NULL; /* pool exhausted (cannot happen with sane label sets) */
    }
    int lj = lang >= 0 && lang < CBM_LANG_COUNT ? (int)lang : (int)CBM_LANG_COUNT;
    if (!r->label_lang[li][lj]) {
        size_t n = strlen(label);
        char *block = (char *)malloc(n + 2);
        if (!block) {
            return NULL;
        }
        block[0] = (char)(unsigned char)lj;
        memcpy(block + 1, label, n + 1);
        r->label_lang[li][lj] = block;
    }
    const char *interned = r->label_lang[li][lj] + 1;

    /* Store in exact map: QN → interned label. The key is the registry's ONE
     * owned copy of the QN; by_name borrows it (same lifetime) instead of a
     * second strdup — this pair of copies was ~280 MB on the kernel. */
    char *key = strdup(qualified_name);
    if (!key) {
        return NULL;
    }
    cbm_ht_set(r->exact, key, (void *)interned);
    return cbm_ht_get_key(r->exact, qualified_name);
}

void cbm_registry_add_lang(cbm_registry_t *r, const char *name, const char *qualified_name,
                           const char *label, CBMLanguage lang) {
    cbm_registry_add_lang_in_module(r, name, qualified_name, label, lang, 0, false);
}

/* Python nests defs: a def or class declared in a function body -- a closure,
 * an app factory's route handler, a local class and its methods -- is a local
 * of that function, and its QN extends the function's
 * (proj.mod.create_app.index). No code outside the function can name it, so it
 * stays out of the short-name index: the weak name strategies (unique_name,
 * suffix_match) must not offer django's per-test `class MyModelAdmin` or a
 * decorator's `def wrapper` to a caller in another function or file. The exact
 * map still holds it, for LSP targets and cbm_registry_resolve_lexical. One
 * file's defs register parent first, so the enclosing function is already in
 * the exact map when its locals arrive; the walk never leaves the symbol's own
 * file (`module_prefix_len`; 0 = no local detection). Gated to Python: probing
 * every prefix of every symbol would cost a kernel index seconds for nothing
 * (upstream #1548). */
void cbm_registry_add_lang_in_module(cbm_registry_t *r, const char *name,
                                     const char *qualified_name, const char *label,
                                     CBMLanguage lang, size_t module_prefix_len, bool is_test) {
    (void)name;
    if (!r || !qualified_name || !label) {
        return;
    }
    // Name-only resolution can identify a family, not an individual overload.
    // Type-aware resolution uses its separate registry and retains these QNs.
    if (strstr(qualified_name, "@overload_"))
        return;

    bool exact_only = lang == CBM_LANG_PYTHON &&
                      cbm_registry_qn_is_function_local(r, qualified_name, module_prefix_len);
    const char *owned_qn = registry_add_exact(r, qualified_name, label, lang);
    if (!owned_qn || exact_only) {
        return; /* duplicate / no memory, or a Python function-local: exact only */
    }

    /* Index by simple name.
     * No array dedup needed: exact-map check above guarantees uniqueness. */
    const char *simple = simple_name(qualified_name);
    qn_array_t *arr = (qn_array_t *)cbm_ht_get(r->by_name, simple);
    if (!arr) {
        arr = (__typeof__(arr))calloc(CBM_ALLOC_ONE, sizeof(qn_array_t));
        cbm_ht_set(r->by_name, strdup(simple), arr);
    }
    cbm_da_push(arr, (char *)owned_qn);

    /* The caller's test verdict, stored beside the by-name entry: it can no
     * longer be recomputed from the QN. A failed insert leaves the entry
     * ranked as real code (a NULL set reads as "no test symbols"); the
     * registry has no way to drop the entry it just indexed, and the set
     * failing is the same OOM every other registry table degrades on. */
    if (is_test) {
        if (!r->test_qns) {
            r->test_qns = cbm_ht_create(REG_INIT_CAP);
        }
        if (r->test_qns) {
            cbm_ht_set(r->test_qns, owned_qn, (void *)owned_qn);
        }
    }

    if (lang == CBM_LANG_CSHARP && csharp_reference_assembly_qn(owned_qn)) {
        if (!r->csharp_ref_stubs) {
            r->csharp_ref_stubs = cbm_ht_create(REG_INIT_CAP);
        }
        if (r->csharp_ref_stubs) {
            cbm_ht_set(r->csharp_ref_stubs, owned_qn, (void *)owned_qn);
        }
    }
}

/* A generated member (a Java record's implicit accessor) is a definition the
 * source never spells: no call names it except through its owner's type. The
 * exact map holds it for the LSP targets and the import/same-module lookups;
 * the by-name index does not, so no unique_name / suffix_match /
 * field_type_hint / fuzzy guess can land on it (upstream 729ce339). */
void cbm_registry_add_qn_only(cbm_registry_t *r, const char *qualified_name, const char *label) {
    if (!r || !qualified_name || !label) {
        return;
    }
    (void)registry_add_exact(r, qualified_name, label, CBM_LANG_COUNT);
}

bool cbm_def_generated(const CBMDefinition *def) {
    return def && def->generated && def->generated[0];
}

bool cbm_node_props_generated(const char *properties_json) {
    /* The key as the definition passes write it: "generated":"<value>". */
    return properties_json && strstr(properties_json, "\"" CBM_PROP_GENERATED "\":\"") != NULL;
}

/* ── Lookup ──────────────────────────────────────────────────────── */

bool cbm_registry_exists(const cbm_registry_t *r, const char *qn) {
    if (!r || !qn) {
        return false;
    }
    return cbm_ht_get(r->exact, qn) != NULL;
}

const char *cbm_registry_label_of(const cbm_registry_t *r, const char *qn) {
    if (!r || !qn) {
        return NULL;
    }
    return (const char *)cbm_ht_get(r->exact, qn);
}

/* Python evaluates a class statement's bases in the namespace of the body
 * that encloses it. For a class nested in a class, a bare base naming a class
 * defined EARLIER in that same class body is that sibling
 * (`class IntegrityError(DatabaseError)` in sqlalchemy's asyncpg adapter),
 * whatever same-named classes the project has elsewhere. A sibling defined
 * later is not bound yet when the base is evaluated. Exact lookups only. */
const char *cbm_registry_resolve_python_class_body_base(const cbm_registry_t *r,
                                                        const cbm_gbuf_t *gb, const char *class_qn,
                                                        const char *base, CBMLanguage lang) {
    if (lang != CBM_LANG_PYTHON || !r || !gb || !class_qn || !base || !base[0] ||
        strchr(base, '.')) {
        return NULL;
    }
    const char *dot = strrchr(class_qn, '.');
    if (!dot || dot == class_qn) {
        return NULL;
    }
    char sibling[CBM_SZ_1K];
    int enclosing_len = (int)(dot - class_qn);
    int n = snprintf(sibling, sizeof(sibling), "%.*s", enclosing_len, class_qn);
    if (n < 0 || (size_t)n >= sizeof(sibling) ||
        !cbm_label_is_type_like(cbm_registry_label_of(r, sibling))) {
        return NULL; /* not nested in a class body (module level, or a def) */
    }
    n = snprintf(sibling, sizeof(sibling), "%.*s.%s", enclosing_len, class_qn, base);
    if (n < 0 || (size_t)n >= sizeof(sibling) || strcmp(sibling, class_qn) == 0) {
        return NULL;
    }
    const char *owned = cbm_ht_get_key(r->exact, sibling);
    if (!owned || !cbm_label_is_type_like(cbm_registry_label_of(r, owned))) {
        return NULL;
    }
    const cbm_gbuf_node_t *cls = cbm_gbuf_find_by_qn(gb, class_qn);
    const cbm_gbuf_node_t *sib = cbm_gbuf_find_by_qn(gb, owned);
    if (!cls || !sib || !cls->file_path || !sib->file_path ||
        strcmp(cls->file_path, sib->file_path) != 0 || sib->start_line >= cls->start_line) {
        return NULL;
    }
    return owned;
}

int cbm_registry_find_by_name(const cbm_registry_t *r, const char *name, const char ***out,
                              int *count) {
    if (!r || !out || !count) {
        return CBM_NOT_FOUND;
    }
    qn_array_t *arr = (qn_array_t *)cbm_ht_get(r->by_name, name);
    if (arr && arr->count > 0) {
        *out = (const char **)arr->items;
        *count = arr->count;
    } else {
        *out = NULL;
        *count = 0;
    }
    return 0;
}

/* A project class-like symbol (cbm_label_is_type_like) is registered under
 * this simple name. Used to tell a receiver class the PHP LSP could not find
 * apart from a project class it merely did not follow (upstream 5fd9e4f3). */
bool cbm_registry_has_type_named(const cbm_registry_t *r, const char *name) {
    if (!r || !name || !name[0]) {
        return false;
    }
    const char **qns = NULL;
    int count = 0;
    cbm_registry_find_by_name(r, name, &qns, &count);
    for (int i = 0; i < count; i++) {
        if (cbm_label_is_type_like(cbm_registry_label_of(r, qns[i]))) {
            return true;
        }
    }
    return false;
}

int cbm_registry_size(const cbm_registry_t *r) {
    return r ? (int)cbm_ht_count(r->exact) : 0;
}

/* ── Resolution ──────────────────────────────────────────────────── */

static bool label_is_method(const char *label) {
    return label && strcmp(label, "Method") == 0;
}

/* The import map's value for the local name `prefix`. Prefers the per-file TLS
 * hash cache (O(1)) over the linear scan when available. NULL when unmapped. */
static const char *import_map_lookup(const char *prefix, const char **keys, const char **vals,
                                     int map_count) {
    if (!keys || !vals || map_count <= 0) {
        return NULL;
    }
    if (_import_map_cache) {
        return (const char *)cbm_ht_get(_import_map_cache, prefix);
    }
    for (int i = 0; i < map_count; i++) {
        if (strcmp(keys[i], prefix) == 0) {
            return vals[i];
        }
    }
    return NULL;
}

/* A Variable `name` is defined below `scope_qn` (`<scope_qn>.....name`). */
static bool variable_below(const cbm_registry_t *r, const char *scope_qn, const char *name) {
    size_t len = strlen(scope_qn);
    const qn_array_t *arr = (const qn_array_t *)cbm_ht_get(r->by_name, name);
    for (int i = 0; arr && i < arr->count; i++) {
        const char *label = cbm_registry_label_of(r, arr->items[i]);
        if (label && strcmp(label, "Variable") == 0 && strncmp(arr->items[i], scope_qn, len) == 0 &&
            arr->items[i][len] == '.') {
            return true;
        }
    }
    return false;
}

/* Python: `name.attr` where the import binds `name` to a module or a package,
 * so `attr` is no method (`click.command()` bound Group.command, a method of a
 * class inside the package; upstream 9832e8b7). The import map holds the QN
 * the import resolved to and not its spelling, so `name` counts as a module
 * when that QN ends in it, is no definition, and holds no variable of that
 * name (`from django.apps import apps`). One module attribute is a method
 * after all: a variable that a bound method is assigned to (`register =
 * registry.register` in django.core.checks), so such an attribute is left
 * alone. */
static bool py_module_attribute(const cbm_registry_t *r, const char *name, const char *attr,
                                const char *resolved) {
    return resolved && attr && attr[0] && !strchr(attr, '.') &&
           strcmp(simple_name(resolved), name) == 0 && !cbm_registry_label_of(r, resolved) &&
           !variable_below(r, resolved, name) && !variable_below(r, resolved, attr);
}

/* A Python call that found the Variable `variable` ("<module>.register") means
 * what is assigned to it: `register = registry.register` in django.core.checks.
 * The function or method of that name inside the variable's own module, the nearest
 * one; the variable itself when there is none or two are equally near. */
static const char *callable_behind_variable(const cbm_registry_t *r, const char *variable) {
    const char *label = cbm_registry_label_of(r, variable);
    const char *dot = strrchr(variable, '.');
    const qn_array_t *named = dot ? (const qn_array_t *)cbm_ht_get(r->by_name, dot + 1) : NULL;
    if (!label || strcmp(label, "Variable") != 0 || !named) {
        return variable;
    }
    size_t scope = (size_t)(dot - variable) + SKIP_ONE; /* with the dot */
    const char *best = NULL;
    int best_depth = 0;
    bool tied = false;
    for (int i = 0; i < named->count; i++) {
        const char *qn = named->items[i];
        const char *l = cbm_registry_label_of(r, qn);
        if (!l || strncmp(qn, variable, scope) != 0 ||
            (strcmp(l, "Method") != 0 && strcmp(l, "Function") != 0)) {
            continue;
        }
        int depth = 0;
        for (const char *c = qn + scope; *c; c++) {
            depth += *c == '.';
        }
        if (!best || depth < best_depth) {
            best = qn;
            best_depth = depth;
            tied = false;
        } else if (depth == best_depth) {
            tied = true;
        }
    }
    return best && !tied ? best : variable;
}

/* Strategy 1: Import map lookup (exact → suffix fallback) */
static cbm_resolution_t resolve_import_map(const cbm_registry_t *r, const char *prefix,
                                           const char *suffix, const char *resolved,
                                           bool on_module) {
    if (!resolved) {
        return empty_result();
    }

    /* Build candidate: resolved.suffix or resolved.prefix.
     * When the callee has a dot ("pkg.Func"), prefix="pkg" is the import key
     * and suffix="Func" is the function name, so the target QN is
     * resolved.Func. When the callee is bare ("requireAdmin"), prefix IS the
     * function name and suffix is NULL, so the target QN must be
     * resolved.requireAdmin — not just resolved, which would point at the
     * module node and miss the function entirely. */
    /* Direct hit ONLY for suffix-less callees (an aliased direct-symbol
     * import called bare: `from m import f as g; g()` — #875/#979). With a
     * suffix present (`imported.method()`), returning the bare base here
     * would swallow the suffix and bind the call to the imported symbol's
     * own node (a Variable/Class/module) instead of base.method — exactly
     * the mis-resolution the comment above warns about. That regressed
     * django-scale graphs by ~11K CALLS/TESTS edges (Signal.send calls
     * degraded to edges onto the signal variables themselves). #1000 */
    if (!suffix || !suffix[0]) {
        const char *direct = cbm_ht_get_key(r->exact, resolved);
        if (direct) {
            return (cbm_resolution_t){direct, "import_map", CONF_IMPORT_MAP, REG_RESOLVED};
        }
    }
    char candidate[CBM_SZ_512];
    if (suffix && suffix[0]) {
        snprintf(candidate, sizeof(candidate), "%s.%s", resolved, suffix);
    } else {
        snprintf(candidate, sizeof(candidate), "%s.%s", resolved, prefix);
    }
    /* Use cbm_ht_get_key to get the persistent heap-owned key string */
    const char *stored_key = cbm_ht_get_key(r->exact, candidate);
    if (stored_key) {
        return (cbm_resolution_t){stored_key, "import_map", CONF_IMPORT_MAP, REG_RESOLVED};
    }

    /* import_map_suffix fallback: find a QN starting with resolved+"." and
     * ending with "."+suffix. Any such QN's last segment equals the last
     * segment of suffix, so probe the by_name index and tail-check the (few)
     * candidates instead of cbm_ht_foreach over the WHOLE exact table — that
     * scan ran per unresolved call and dominated elasticsearch's resolve
     * phase (94% of samples: 700k-entry foreach + strlen per entry). */
    if (suffix && suffix[0]) {
        char resolved_dot[CBM_SZ_512];
        char dot_suffix[CBM_SZ_256];
        snprintf(resolved_dot, sizeof(resolved_dot), "%s.", resolved);
        snprintf(dot_suffix, sizeof(dot_suffix), ".%s", suffix);
        qn_array_t *arr = (qn_array_t *)cbm_ht_get(r->by_name, simple_name(suffix));
        if (arr) {
            size_t rd_len = strlen(resolved_dot);
            size_t ds_len = strlen(dot_suffix);
            /* Of several, take the module the import names inside the package
             * (`from pkg import mod`, mod.f -> pkg.mod.f), else the one nearest
             * the package itself, else the first. The first alone is only the
             * first in file order. */
            const char *best = NULL;
            int best_depth = 0;
            for (int i = 0; i < arr->count; i++) {
                const char *qn = arr->items[i];
                size_t klen = strlen(qn);
                if (klen < rd_len + ds_len || strncmp(qn, resolved_dot, rd_len) != 0 ||
                    strcmp(qn + klen - ds_len, dot_suffix) != 0 ||
                    (on_module && label_is_method(cbm_registry_label_of(r, qn)))) {
                    continue;
                }
                size_t inner = klen - rd_len - ds_len;
                if (inner == strlen(prefix) && strncmp(qn + rd_len, prefix, inner) == 0) {
                    best = qn;
                    break;
                }
                int depth = 0;
                for (size_t c = rd_len; c < rd_len + inner; c++) {
                    depth += qn[c] == '.';
                }
                if (!best || depth < best_depth) {
                    best = qn;
                    best_depth = depth;
                }
            }
            if (best) {
                return (cbm_resolution_t){best, "import_map_suffix", CONF_IMPORT_MAP_SUFFIX,
                                          REG_RESOLVED};
            }
        }
    }
    return empty_result();
}

/* Exact same-module lookup without ever hashing a truncated candidate. The
 * long path uses the canonical short-name bucket, not heuristic name limits. */
static const char *same_module_candidate(const cbm_registry_t *r, const char *module_qn,
                                         size_t scope_len, const char *name) {
    if (!module_qn || !name) {
        return NULL;
    }
    size_t name_len = strlen(name);
    char candidate[CBM_SZ_512];
    if (scope_len < sizeof(candidate) && name_len < sizeof(candidate) - scope_len - SKIP_ONE) {
        memcpy(candidate, module_qn, scope_len);
        candidate[scope_len] = '.';
        memcpy(candidate + scope_len + SKIP_ONE, name, name_len + SKIP_ONE);
        return cbm_ht_get_key(r->exact, candidate);
    }
    const qn_array_t *arr = (const qn_array_t *)cbm_ht_get(r->by_name, simple_name(name));
    if (!arr) {
        return NULL;
    }
    for (int i = 0; i < arr->count; i++) {
        const char *qn = arr->items[i];
        if (!qn) {
            continue;
        }
        size_t qn_len = strlen(qn);
        if (qn_len > scope_len && qn_len - scope_len - SKIP_ONE == name_len &&
            memcmp(qn, module_qn, scope_len) == 0 && qn[scope_len] == '.' &&
            memcmp(qn + scope_len + SKIP_ONE, name, name_len) == 0) {
            return qn;
        }
    }
    return NULL;
}

/* Strategy 2: Same-module match. Python package files (`pkg/__init__.py`)
 * look their symbols up under the package scope (upstream 132ded8c); the
 * scoring strategies elsewhere keep the raw file module QN. */
static cbm_resolution_t resolve_same_module(const cbm_registry_t *r, const char *callee_name,
                                            const char *suffix, const char *module_qn,
                                            size_t scope_len) {
    const char *stored_key = same_module_candidate(r, module_qn, scope_len, callee_name);
    if (!stored_key && suffix && suffix[0]) {
        stored_key = same_module_candidate(r, module_qn, scope_len, suffix);
    }
    if (stored_key) {
        return (cbm_resolution_t){stored_key, "same_module", CONF_SAME_MODULE, REG_RESOLVED};
    }
    return empty_result();
}

/* C++ and CUDA: definition QNs spell the namespaces of the symbol
 * (`<module>.ns.f`), a name in the source seldom does. `name` with "::" as '.',
 * for a name the scope of the reference decides: false for a member access, a
 * template-id, a rooted name and a name that does not fit. */
static bool cpp_scoped_name(const char *name, char *out, size_t cap) {
    if (!name || name[0] == ':' || strpbrk(name, ".<") || strstr(name, "->") ||
        strlen(name) >= cap) {
        return false;
    }
    size_t w = 0;
    for (const char *s = name; *s; s++) {
        if (s[0] == ':' && s[1] == ':') {
            out[w++] = '.';
            s++;
        } else {
            out[w++] = *s;
        }
    }
    out[w] = '\0';
    return w > 0;
}

static bool registry_is_member(const cbm_registry_t *r, const char *qn, const char *label);

/* The one symbol `name` (cpp_scoped_name) names in some namespace of the
 * calling file: a using-directive, a reference outside every function, or a
 * second namespace of the file leaves the enclosing scopes without it. Never a
 * member: a header's class can lack its node in this module (`K::K` in a .cc). */
static const char *cpp_module_namespace_match(const cbm_registry_t *r, const char *name,
                                              const char *module_qn) {
    const char *leaf = strrchr(name, '.');
    const qn_array_t *arr =
        (const qn_array_t *)cbm_ht_get(r->by_name, leaf ? leaf + SKIP_ONE : name);
    size_t module_len = module_qn ? strlen(module_qn) : 0;
    size_t name_len = strlen(name);
    const char *found = NULL;
    for (int i = 0; module_len && arr && i < arr->count; i++) {
        const char *qn = arr->items[i];
        size_t len = qn ? strlen(qn) : 0;
        if (len < module_len + name_len + 2 || strncmp(qn, module_qn, module_len) != 0 ||
            qn[module_len] != '.' || qn[len - name_len - SKIP_ONE] != '.' ||
            strcmp(qn + len - name_len, name) != 0 ||
            registry_is_member(r, qn, cbm_registry_label_of(r, qn)) ||
            !cpp_only_namespaces(r, qn, module_len + SKIP_ONE, len - name_len - SKIP_ONE)) {
            continue;
        }
        if (found && strcmp(found, qn) != 0) {
            return NULL;
        }
        found = qn;
    }
    return found;
}

void cbm_registry_index_file_begin(const cbm_gbuf_t *gb, const char *rel_path) {
    _index_gbuf = gb;
    _index_rel = gb ? rel_path : NULL;
}

void cbm_registry_index_file_end(void) {
    _index_gbuf = NULL;
    _index_rel = NULL;
}

/* `qn` is a definition the calling index file made under its directory scope. */
static bool index_file_defines(const char *qn) {
    const cbm_gbuf_node_t *node = qn ? cbm_gbuf_find_by_qn(_index_gbuf, qn) : NULL;
    return node && node->file_path && strcmp(node->file_path, _index_rel) == 0;
}

/* Strategy 2 for an index file, whose definitions are named under its directory
 * (cbm_registry_index_file_begin). */
static cbm_resolution_t resolve_index_file_name(const cbm_registry_t *r, const char *name,
                                                const char *module_qn) {
    size_t scope_len = 0;
    if (!_index_rel || !name || strpbrk(name, ".:") ||
        !cbm_fqn_index_scope(_index_rel, module_qn, &scope_len)) {
        return empty_result();
    }
    const char *qn = same_module_candidate(r, module_qn, scope_len, name);
    if (!index_file_defines(qn)) {
        return empty_result();
    }
    return (cbm_resolution_t){qn, "same_module", CONF_SAME_MODULE, REG_RESOLVED};
}

static int filter_include_closure(const cbm_registry_t *r, const qn_array_t *arr, const char **out,
                                  int max_out);

/* Strategy 4: multiple candidates with import filtering. */
static cbm_resolution_t resolve_multi_with_imports(const cbm_registry_t *r, const qn_array_t *arr,
                                                   const char *module_qn, const char **import_vals,
                                                   int import_count,
                                                   const test_caller_t *caller_test) {
    const char *filtered[CBM_SZ_256];
    int fcount = 0;
    for (int i = 0; i < arr->count && fcount < CBM_SZ_256; i++) {
        if (is_import_reachable(r, arr->items[i], import_vals, import_count)) {
            filtered[fcount++] = arr->items[i];
        }
    }
    if (fcount == 0) {
        /* C and C++: the import map holds the direct includes only; a header
         * they include declares the name for the caller just as well. */
        fcount = filter_include_closure(r, arr, filtered, CBM_SZ_256);
    }
    if (fcount == SKIP_ONE) {
        double conf = candidate_count_penalty(CONF_SUFFIX_MATCH, arr->count);
        return (cbm_resolution_t){filtered[0], "suffix_match", conf, arr->count};
    }
    if (fcount > SKIP_ONE) {
        const char *best = best_by_import_distance(r, filtered, fcount, module_qn, caller_test);
        if (best) {
            double conf = candidate_count_penalty(CONF_SUFFIX_MATCH, fcount);
            return (cbm_resolution_t){best, "suffix_match", conf, fcount};
        }
    }
    /* No import-reachable — use all candidates with penalty */
    const char *best =
        best_by_import_distance(r, (const char **)arr->items, arr->count, module_qn, caller_test);
    if (best) {
        double conf = candidate_count_penalty(CONF_SUFFIX_MATCH * REG_HALF_PENALTY, arr->count);
        return (cbm_resolution_t){best, "suffix_match", conf, arr->count};
    }
    return empty_result();
}

/* Confidence for a full qualified-tail match (Strategy 3.5). A package- or
 * namespace-qualified callee that uniquely matches one candidate's full tail is
 * as trustworthy as a same-module hit. */
#define CONF_QUALIFIED_SUFFIX 0.90

/* Copy callee_name into out (capacity cap, always NUL-terminated, truncated to
 * fit), normalizing "::" to "." so a qualified callee composes with dotted
 * candidate QNs. Returns the written length. */
static size_t dotted_callee(const char *callee_name, char *out, size_t cap) {
    size_t w = 0;
    for (const char *s = callee_name; *s && w + SKIP_ONE < cap;) {
        if (s[0] == ':' && s[1] == ':') {
            out[w++] = '.';
            s += 2;
        } else {
            out[w++] = *s++;
        }
    }
    out[w] = '\0';
    return w;
}

/* When a callee is package/namespace-qualified (Foo::Bar::sub or Foo.Bar.sub),
 * disambiguate among same-simple-name candidates by matching the FULL qualified
 * tail against each candidate QN at a segment boundary. Returns the sole
 * candidate whose QN equals or ends with ".<dotted-callee>", or NULL when zero
 * or several candidates match (the caller then falls back to bare-name scoring).
 *
 * Fixes qualified cross-file calls collapsing onto one namespace when the bare
 * symbol name is defined in several — e.g. Perl's Foo::Bar::run and Foo::Baz::run
 * both reduce to "run", so the bare-name scorer would route every caller to a
 * single winner. Language agnostic: callees with no separator return NULL and
 * leave behavior unchanged. */
static const char *qualified_suffix_match(const qn_array_t *arr, const char *callee_name) {
    char dotted[CBM_SZ_512];
    size_t w = dotted_callee(callee_name, dotted, sizeof(dotted));
    /* Must be qualified (contain a '.') — a bare name matches every candidate
     * and carries no disambiguating signal. */
    if (!strchr(dotted, '.')) {
        return NULL;
    }
    const char *match = NULL;
    for (int i = 0; i < arr->count; i++) {
        const char *qn = arr->items[i];
        size_t qlen = strlen(qn);
        if (qlen < w) {
            continue;
        }
        const char *tail = qn + (qlen - w);
        if (strcmp(tail, dotted) != 0) {
            continue;
        }
        /* Segment boundary: tail is the whole QN or is preceded by '.'. */
        if (tail != qn && tail[-1] != '.') {
            continue;
        }
        if (match) {
            return NULL; /* ambiguous — more than one qualified tail matches */
        }
        match = qn;
    }
    return match;
}

/* True when the first segment of the chain `callee` is one of C#'s built-in
 * type keywords (int, string, bool, ...; nint and nuint since C# 9). Closed
 * list: these words are grammar, not a naming heuristic. `dynamic` is not on
 * it: the type has no static members, so `dynamic.X` is a variable named
 * `dynamic` and stays an ordinary lower-case value root (upstream 79396457). */
static bool cs_type_keyword_root(const char *callee) {
    static const char *const keywords[] = {
        "bool",  "byte",   "char",  "decimal", "double", "float", "int",   "long",   "nint",
        "nuint", "object", "sbyte", "short",   "string", "uint",  "ulong", "ushort", "void",
    };
    size_t len = strcspn(callee, ".:");
    for (size_t i = 0; i < sizeof(keywords) / sizeof(keywords[0]); i++) {
        if (strlen(keywords[i]) == len && strncmp(callee, keywords[i], len) == 0) {
            return true;
        }
    }
    return false;
}

/* A dotted callee whose FIRST segment starts upper-case names a type — URLSession,
 * Calendar, JSONEncoder. That receiver chain is evidence the bare-name scorers
 * throw away, and throwing it away binds Foundation's URLSession.shared.data to
 * a project's own PickedFile.data: high confidence, and nothing in the graph
 * shows it is wrong. Require instead that the candidate's own parent segment
 * appears somewhere in the chain. Calendar.utcGregorian.startOfDayUTC resolving
 * to AuthDTOs.Calendar.startOfDayUTC passes, because Calendar is in the chain.
 *
 * Only an upper-case first segment is guarded here. A lower-case root names a
 * value (vm.load, http.Get, os.path.join) whose declared type the chain does
 * not show, so the chain proves nothing there and the call passes through
 * unchanged; on the CALLS path value_receiver_blind judges it instead. A
 * callee with no separator passes through as well.
 *
 * One exception, for C# CALLS only (upstream #2121): C# spells its built-in
 * types as lower-case keywords, so in `int.TryParse` or `string.Join` the root
 * names a type and gets the same check (cs_type_keyword_root). `lang` is the
 * calling file's language on the CALLS path (cbm_registry_resolve_call_lang)
 * and CBM_LANG_COUNT on every other resolve. In Python, JS or Go these words
 * are ordinary identifiers, so a variable named `object` stays a value root
 * there.
 *
 * Otherwise language agnostic by design: every language that writes receiver
 * chains gains the same protection. */
static bool receiver_chain_admits(const char *callee_name, const char *candidate_qn,
                                  CBMLanguage lang) {
    /* Cheap rejects before the copy. A root that is not an upper-case letter
     * (including a leading "::", which normalizes to '.') names a value, not a
     * type -- unless it is a C# type keyword in a C# call. */
    if ((callee_name[0] < 'A' || callee_name[0] > 'Z') &&
        !(lang == CBM_LANG_CSHARP && cs_type_keyword_root(callee_name))) {
        return true;
    }
    if (!strchr(callee_name, '.') && !strstr(callee_name, "::")) {
        return true; /* bare name — no receiver chain to judge */
    }
    char dotted[CBM_SZ_512];
    dotted_callee(callee_name, dotted, sizeof(dotted));
    const char *last_dot = strrchr(dotted, '.');
    if (!last_dot) {
        return true; /* the separator fell past the truncation point */
    }
    /* A name written in capitals with underscores is a constant holding a
     * value, not a type: ISO_4217_URL.lower is a string's own method. JSON and
     * URL carry no underscore and stay guarded. */
    bool has_underscore = false;
    bool all_caps = true;
    for (const char *c = dotted; c < last_dot && *c != '.'; c++) {
        if (*c == '_') {
            has_underscore = true;
        } else if (*c >= 'a' && *c <= 'z') {
            all_caps = false;
            break;
        }
    }
    if (all_caps && has_underscore) {
        return true;
    }

    /* The candidate's ancestry: every segment before its final name. */
    const char *cand_last = strrchr(candidate_qn, '.');
    if (!cand_last || cand_last == candidate_qn) {
        return true; /* top-level candidate — no ancestry to look for */
    }

    /* Walk the chain — every segment before the final callee name. A trailing
     * "()" is dropped so JSONEncoder().encode reads as JSONEncoder. A chain
     * segment admits the candidate when it names ANY segment of the candidate's
     * ancestry, not only the immediate parent: Settings.builder().putList binds
     * settings.Settings.Builder.putList because Settings owns Builder, and
     * RequestOptions.DEFAULT.toBuilder().setWarningsHandler binds
     * RequestOptions.Builder.setWarningsHandler the same way (upstream measured
     * 9,473 refused unique-name calls on elasticsearch, most of them these
     * factory chains into a nested Builder). A foreign root still finds nothing
     * in the ancestry — Base64.getEncoder does not admit
     * DocOffsetsCodec.getEncoder, URLSession.shared.data does not admit
     * PickedFile.data. */
    for (const char *seg = dotted; seg < last_dot;) {
        const char *end = strchr(seg, '.');
        size_t len = (size_t)(end - seg);
        if (len >= 2 && seg[len - 2] == '(' && seg[len - 1] == ')') {
            len -= 2; /* an empty "()" — JSONEncoder().encode names JSONEncoder */
        }
        for (const char *anc = candidate_qn; anc < cand_last;) {
            const char *anc_end = strchr(anc, '.');
            size_t anc_len = (size_t)(anc_end - anc);
            if (anc_len == len && len > 0 && strncmp(seg, anc, len) == 0) {
                return true;
            }
            anc = anc_end + SKIP_ONE;
        }
        seg = end + SKIP_ONE;
    }
    return false;
}

/* A receiver ROOT that is the calling object or its class hierarchy: a call
 * through it names a member the caller's own class defines or inherits, so
 * its receiver is not unknown. `this_` and `_this` are the local aliases of
 * `this` generated protobuf code and compiled JavaScript use. Lower-case
 * spellings only; an upper-case root (Self, Me, MyBase) stays with
 * receiver_chain_admits as before. */
static bool self_receiver_root(const char *root, size_t len) {
    static const char *const roots[] = {"this",  "self",  "cls",   "super", "base",
                                        "$this", "$self", "this_", "_this"};
    for (size_t i = 0; i < sizeof(roots) / sizeof(roots[0]); i++) {
        if (strlen(roots[i]) == len && strncmp(root, roots[i], len) == 0) {
            return true;
        }
    }
    static const char labelled[] = "this@"; /* Kotlin's this@Outer */
    return len > sizeof(labelled) - SKIP_ONE && strncmp(root, labelled, sizeof(labelled) - 1) == 0;
}

static bool ascii_is_upper(char c) {
    return c >= 'A' && c <= 'Z';
}

static char ascii_upper(char c) {
    return c >= 'a' && c <= 'z' ? (char)(c - ('a' - 'A')) : c;
}

static bool ascii_is_space(char c) {
    return c == ' ' || c == '\t' || c == '\n' || c == '\r';
}

/* One receiver-chain segment, normalized for naming: surrounding whitespace,
 * a constructor's `new `, a call's or an index's trailing `(...)` / `[...]`
 * dropped, then a field prefix `_` / `m_` and a trailing number
 * (`context2`). */
typedef struct {
    const char *text;
    size_t len;
} gate_seg_t;

static gate_seg_t gate_segment(const char *seg, size_t len) {
    while (len > 0 && ascii_is_space(seg[0])) {
        seg++;
        len--;
    }
    static const char ctor[] = "new ";
    if (len > sizeof(ctor) - SKIP_ONE && strncmp(seg, ctor, sizeof(ctor) - SKIP_ONE) == 0) {
        seg += sizeof(ctor) - SKIP_ONE;
        len -= sizeof(ctor) - SKIP_ONE;
    }
    for (size_t i = 0; i < len; i++) {
        if (seg[i] == '(' || seg[i] == '[' || seg[i] == '<') {
            len = i;
            break;
        }
    }
    while (len > 0 && ascii_is_space(seg[len - 1])) {
        len--;
    }
    if (len > 0 && (seg[0] == '_' || seg[0] == '$')) {
        seg++;
        len--;
    }
    if (len > 2 && seg[0] == 'm' && seg[1] == '_') {
        seg += 2;
        len -= 2;
    }
    while (len > 1 && seg[len - 1] >= '0' && seg[len - 1] <= '9') {
        len--;
    }
    return gate_seg_t{seg, len};
}

/* A name split into words at `_` / `-` and at camel-case boundaries:
 * fetchSize -> fetch|size, JSONParser -> JSON|parser, flagd_ui -> flagd|ui,
 * otel_guard -> otel|guard. Compared case-blind, word by word. */
enum { GATE_WORDS_MAX = 16, GATE_WORDS_MIN_CHARS = 3 };

typedef struct {
    const char *at[GATE_WORDS_MAX];
    size_t len[GATE_WORDS_MAX];
    int n;
    size_t chars;
} gate_words_t;

static bool ascii_is_lower_or_digit(char c) {
    return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9');
}

static bool gate_word_sep(char c) {
    return c == '_' || c == '-' || c == '$';
}

static void gate_words(const char *s, size_t len, gate_words_t *out) {
    out->n = 0;
    out->chars = 0;
    size_t i = 0;
    while (i < len && out->n < GATE_WORDS_MAX) {
        while (i < len && gate_word_sep(s[i])) {
            i++;
        }
        if (i >= len) {
            break;
        }
        size_t start = i++;
        while (i < len && !gate_word_sep(s[i])) {
            bool acronym_end = ascii_is_upper(s[i - 1]) && i + SKIP_ONE < len &&
                               s[i + SKIP_ONE] >= 'a' && s[i + SKIP_ONE] <= 'z';
            if (ascii_is_upper(s[i]) && (ascii_is_lower_or_digit(s[i - 1]) || acronym_end)) {
                break;
            }
            i++;
        }
        out->at[out->n] = s + start;
        out->len[out->n] = i - start;
        out->chars += i - start;
        out->n++;
    }
}

static bool gate_word_eq(const gate_words_t *a, int i, const gate_words_t *b, int j) {
    if (a->len[i] != b->len[j]) {
        return false;
    }
    for (size_t k = 0; k < a->len[i]; k++) {
        if (ascii_upper(a->at[i][k]) != ascii_upper(b->at[j][k])) {
            return false;
        }
    }
    return true;
}

static bool gate_words_equal(const gate_words_t *a, const gate_words_t *b) {
    if (a->n == 0 || a->n != b->n) {
        return false;
    }
    for (int i = 0; i < a->n; i++) {
        if (!gate_word_eq(a, i, b, i)) {
            return false;
        }
    }
    return true;
}

/* `a`'s words appear in order among `b`'s, ending on `b`'s last word:
 * client in Mock|Client, transaction|manager in Transaction|State|Manager. */
static bool gate_words_end_within(const gate_words_t *a, const gate_words_t *b) {
    if (a->n == 0 || a->n > b->n || a->chars < GATE_WORDS_MIN_CHARS ||
        !gate_word_eq(a, a->n - 1, b, b->n - 1)) {
        return false;
    }
    int j = b->n - 2;
    for (int i = a->n - 2; i >= 0; i--) {
        while (j >= 0 && !gate_word_eq(a, i, b, j)) {
            j--;
        }
        if (j < 0) {
            return false;
        }
        j--;
    }
    return true;
}

/* A chain segment names an ancestry segment: the same words (`repo` / Repo,
 * `store` / the store package, `otel_guard` / OtelGuard), or, for a type
 * (upper-case) ancestry segment, the words of one end within the other's
 * (`cleanerManager` / LogCleanerManager, `spyLogManager` / LogManager,
 * `transactionManager` / TransactionStateManager, `client` / MockClient). */
static bool segment_names(gate_seg_t s, const char *anc, size_t anc_len) {
    if (s.len == 0 || anc_len == 0) {
        return false;
    }
    gate_words_t sw;
    gate_words_t aw;
    gate_words(s.text, s.len, &sw);
    gate_words(anc, anc_len, &aw);
    if (gate_words_equal(&sw, &aw)) {
        return true;
    }
    return ascii_is_upper(anc[0]) &&
           (gate_words_end_within(&sw, &aw) || gate_words_end_within(&aw, &sw));
}

/* The same words only: a type root (`Scheduler` for the scheduler module,
 * `FlagdUi` for flagd_ui) names its type exactly. */
static bool segment_names_exactly(gate_seg_t s, const char *anc, size_t anc_len) {
    gate_words_t sw;
    gate_words_t aw;
    gate_words(s.text, s.len, &sw);
    gate_words(anc, anc_len, &aw);
    return gate_words_equal(&sw, &aw);
}

/* Calls `visit` on each top-level segment of the receiver chain of
 * `callee_name` (every segment before the final name; dots inside a call's
 * arguments do not split), and on the receiver a mocking call hands in
 * (`verify(consumer).commitAsync`, `when(rlm).fetch`, `doReturn(x).when(log)`:
 * its first argument). Stops and returns true when `visit` does. */
typedef bool (*gate_visit_fn)(gate_seg_t seg, const char *candidate_qn);

static bool gate_visit_segment(const char *seg, size_t len, gate_visit_fn visit,
                               const char *candidate_qn) {
    gate_seg_t s = gate_segment(seg, len);
    if (s.len > 0 && visit(s, candidate_qn)) {
        return true;
    }
    static const char *const mockers[] = {"verify", "when", "spy", "inOrder"};
    for (size_t m = 0; m < sizeof(mockers) / sizeof(mockers[0]); m++) {
        size_t mlen = strlen(mockers[m]);
        if (s.len != mlen || strncmp(s.text, mockers[m], mlen) != 0) {
            continue;
        }
        const char *open = (const char *)memchr(seg, '(', len);
        if (!open) {
            return false;
        }
        const char *arg = open + SKIP_ONE;
        const char *end = arg;
        while (end < seg + len && *end != ',' && *end != ')' && *end != '(') {
            end++;
        }
        gate_seg_t a = gate_segment(arg, (size_t)(end - arg));
        return a.len > 0 && visit(a, candidate_qn);
    }
    return false;
}

static bool gate_chain_any(const char *callee_name, gate_visit_fn visit, const char *candidate_qn) {
    const char *seg = callee_name;
    int depth = 0;
    const char *last_top_dot = NULL;
    for (const char *p = callee_name; *p; p++) {
        if (*p == '(' || *p == '[') {
            depth++;
        } else if ((*p == ')' || *p == ']') && depth > 0) {
            depth--;
        } else if (*p == '.' && depth == 0) {
            last_top_dot = p;
        }
    }
    if (!last_top_dot) {
        return false;
    }
    depth = 0;
    for (const char *p = callee_name; p <= last_top_dot; p++) {
        if (*p == '(' || *p == '[') {
            depth++;
        } else if ((*p == ')' || *p == ']') && depth > 0) {
            depth--;
        } else if (*p == '.' && depth == 0) {
            if (gate_visit_segment(seg, (size_t)(p - seg), visit, candidate_qn)) {
                return true;
            }
            seg = p + SKIP_ONE;
        }
    }
    return false;
}

/* Some ancestry segment of `candidate_qn` (everything before its final name)
 * is named by `seg` (segment_names). */
static bool seg_names_ancestry(gate_seg_t seg, const char *candidate_qn) {
    const char *cand_last = strrchr(candidate_qn, '.');
    if (!cand_last || cand_last == candidate_qn) {
        return false;
    }
    for (const char *anc = candidate_qn; anc < cand_last;) {
        const char *anc_end = strchr(anc, '.');
        if (segment_names(seg, anc, (size_t)(anc_end - anc))) {
            return true;
        }
        anc = anc_end + SKIP_ONE;
    }
    return false;
}

/* As seg_names_ancestry, by segment_names_exactly. */
static bool seg_names_ancestry_exactly(gate_seg_t seg, const char *candidate_qn) {
    const char *cand_last = strrchr(candidate_qn, '.');
    if (!cand_last || cand_last == candidate_qn) {
        return false;
    }
    for (const char *anc = candidate_qn; anc < cand_last;) {
        const char *anc_end = strchr(anc, '.');
        if (segment_names_exactly(seg, anc, (size_t)(anc_end - anc))) {
            return true;
        }
        anc = anc_end + SKIP_ONE;
    }
    return false;
}

/* The field-type hint's own convention (try_field_type_hint, pass_parallel.cpp):
 * the candidate's owner -- the segment before its final name -- is the
 * receiver's name capitalized, or that name with an interface `I`. */
static bool seg_is_hint_owner(gate_seg_t seg, const char *candidate_qn) {
    const char *last = strrchr(candidate_qn, '.');
    if (!last || last == candidate_qn) {
        return false;
    }
    const char *owner = last;
    while (owner > candidate_qn && owner[-1] != '.') {
        owner--;
    }
    size_t olen = (size_t)(last - owner);
    if (olen == seg.len + SKIP_ONE && owner[0] == 'I') {
        owner++;
        olen--;
    }
    return olen == seg.len && seg.len > 0 && owner[0] == ascii_upper(seg.text[0]) &&
           strncmp(owner + SKIP_ONE, seg.text + SKIP_ONE, seg.len - SKIP_ONE) == 0;
}

/* The first top-level dot of `callee_name` (not one inside a call's
 * arguments), or NULL. */
static const char *gate_first_dot(const char *callee_name) {
    int depth = 0;
    for (const char *p = callee_name; *p; p++) {
        if (*p == '(' || *p == '[') {
            depth++;
        } else if ((*p == ')' || *p == ']') && depth > 0) {
            depth--;
        } else if (*p == '.' && depth == 0) {
            return p;
        }
    }
    return NULL;
}

/* receiver_chain_admits judges a chain rooted in a TYPE and lets a lower-case
 * root through: `tp.topic`, `vm.load`, `os.path.join` name a value or a module
 * whose type the chain does not show. So on the CALLS path the name alone
 * chose the target of every such member call the LSP had not typed: kafka's
 * `tp.topic()` (a TopicPartition) bound ConsumerRecord.topic, the project's
 * one `topic`, and `new DeleteRecordsPartitionResult().setErrorCode()` a
 * builder of another type. This is the same gate for those calls, a value root
 * or a constructor root (`new X(...)`, whose type the chain does name): the
 * name-only exits (unique_name, suffix_match) bind such a call only on
 * evidence that it means the chosen candidate --
 *   - a chain segment names a segment of its ancestry (segment_names: `repo`
 *     for Repo, `store` for the store package, `cleanerManager` for
 *     LogCleanerManager, `new RaftContext.Builder()` for RaftContext.Builder);
 *   - it lives in the caller's own module (a class beside the caller, a nested
 *     class of its file);
 *   - it is reachable through the file's imports;
 *   - or, in C and C++, the C member resolver decides a call onto a struct
 *     member from the object's type (cbm_call_onto_field_policy), and a
 *     candidate whose owner type the caller's own file declares
 *     (caller_declares_owner) is that type's member.
 * When another candidate is the field-type hint's own pick (its owner is the
 * receiver's name capitalized) the call is left as before, for the parallel
 * resolver to re-pick. Otherwise the guess is refused: a veto, never a
 * re-pick, so a refused call stays unresolved instead of falling to the next
 * name-only candidate. A self receiver (this, self, cls, super, base, $this,
 * $self, this_, _this) is not unknown, and a `::` path (a Rust, C++ or PHP
 * namespace) is not a receiver; both, and a type root, stay with
 * receiver_chain_admits. Every strategy before these exits -- import_map,
 * same_module, qualified_suffix and lsp_* -- is untouched. `lang` is the
 * calling file's language (CALLS path only); a C# keyword root
 * (`int.TryParse`) is a type there. */
/* C and C++: the caller's own file declares the candidate's owner type -- a
 * class re-declared or declared ahead of its use in the calling translation
 * unit (`class Widget { public: int get_id() const; };` above `Widget w(n);
 * w.get_id()`). The C++ resolver types the receiver against that declaration,
 * whose methods have no definition to bind; the candidate is the type's
 * definition elsewhere. */
static bool caller_declares_owner(const cbm_registry_t *r, const char *chosen,
                                  const char *module_qn) {
    const char *last = strrchr(chosen, '.');
    if (!last || !module_qn || !module_qn[0]) {
        return false;
    }
    const char *owner = last;
    while (owner > chosen && owner[-1] != '.') {
        owner--;
    }
    if (owner == chosen || owner == last) {
        return false;
    }
    char qn[CBM_SZ_1K];
    int n = snprintf(qn, sizeof(qn), "%s.%.*s", module_qn, (int)(last - owner), owner);
    if (n < 0 || (size_t)n >= sizeof(qn)) {
        return false;
    }
    return cbm_label_is_type_like(cbm_registry_label_of(r, qn));
}

/* ── Per-file include closure (C/C++ receiver gate) ──────────────
 *
 * A C or C++ file reaches the declarations of every header it includes,
 * directly or through other headers. The import map holds only the direct
 * includes, as header File QNs (`proj.include.leveldb.status.h.__file__`),
 * which never prefix a member's QN (`proj.include.leveldb.status.Status.ok`),
 * so the gate's import evidence never fired for C++, and most targets sit
 * behind a transitive include anyway (leveldb: 82 of 590 refusals in a
 * directly included header). The closure is the set of files reachable from
 * the caller's File node over IMPORTS edges, built lazily on the first gate
 * question of the file and freed at the file's end. Thread-local: each
 * resolve worker owns its own. */
enum { INCLUDE_CLOSURE_MAX = 8192 };

static CBM_TLS const cbm_gbuf_t *_inc_gbuf = NULL;
static CBM_TLS int64_t _inc_file_id = 0;
static CBM_TLS CBMHashTable *_inc_closure = NULL; /* file_path -> node; keys borrowed */
static CBM_TLS bool _inc_built = false;
static CBM_TLS bool _inc_unbounded = false;

void cbm_registry_include_scope_begin(const cbm_gbuf_t *gb, const cbm_gbuf_node_t *file_node) {
    cbm_registry_include_scope_end();
    if (!gb || !file_node) {
        return;
    }
    _inc_gbuf = gb;
    _inc_file_id = file_node->id;
}

void cbm_registry_include_scope_end(void) {
    if (_inc_closure) {
        cbm_ht_free(_inc_closure);
    }
    _inc_closure = NULL;
    _inc_gbuf = NULL;
    _inc_file_id = 0;
    _inc_built = false;
    _inc_unbounded = false;
}

static void include_closure_build(void) {
    _inc_built = true;
    const cbm_gbuf_node_t *start = cbm_gbuf_find_by_id(_inc_gbuf, _inc_file_id);
    if (!start || !start->file_path) {
        return;
    }
    _inc_closure = cbm_ht_create(CBM_SZ_64);
    if (!_inc_closure) {
        _inc_unbounded = true; /* no memory: do not refuse on a closure we could not build */
        return;
    }
    CBM_DYN_ARRAY(const cbm_gbuf_node_t *) stack = {};
    cbm_ht_set(_inc_closure, start->file_path, (void *)start);
    cbm_da_push(&stack, start);
    /* One exit: a capped or unallocatable closure stops the walk and stays
     * permissive (no refusal on a closure we could not finish). */
    bool stop = stack.count == 0;
    if (stop) {
        _inc_unbounded = true;
    }
    while (!stop && stack.count > 0) {
        const cbm_gbuf_node_t *n = stack.items[--stack.count];
        const cbm_gbuf_edge_t **edges = NULL;
        int ec = 0;
        if (cbm_gbuf_find_edges_by_source_type(_inc_gbuf, n->id, "IMPORTS", &edges, &ec) != 0) {
            continue;
        }
        for (int i = 0; i < ec && !stop; i++) {
            const cbm_gbuf_node_t *t = cbm_gbuf_find_by_id(_inc_gbuf, edges[i]->target_id);
            if (!t || !t->file_path || !t->label || strcmp(t->label, "File") != 0 ||
                cbm_ht_get(_inc_closure, t->file_path)) {
                continue;
            }
            if ((int)cbm_ht_count(_inc_closure) >= INCLUDE_CLOSURE_MAX) {
                stop = true;
                break;
            }
            cbm_ht_set(_inc_closure, t->file_path, (void *)t);
            int before = stack.count;
            cbm_da_push(&stack, t);
            stop = stack.count == before; /* no memory */
        }
    }
    if (stop) {
        _inc_unbounded = true;
    }
    free(stack.items);
}

/* `qn`'s graph node is defined in a file of the caller's include closure. */
static bool include_closure_defines(const char *qn) {
    const cbm_gbuf_node_t *n = cbm_gbuf_find_by_qn(_inc_gbuf, qn);
    return n && n->file_path && cbm_ht_get(_inc_closure, n->file_path) != NULL;
}

/* C/C++: the chosen candidate is declared where the caller can see it -- its
 * own node, or (for a method defined out of line in a .cc the caller does not
 * include) a type named like its owner, lives in a file of the caller's
 * include closure. Without an include scope (a unit-level resolve) there is
 * no evidence either way. */
static bool include_closure_reaches(const cbm_registry_t *r, const char *chosen) {
    if (!_inc_gbuf) {
        return false;
    }
    if (!_inc_built) {
        include_closure_build();
    }
    if (_inc_unbounded) {
        return true;
    }
    /* A Python builtin is no C name, though a header may declare a `list` that
     * the owner lookup below would take for `builtins.list`. */
    if (!_inc_closure || strncmp(chosen, "builtins.", strlen("builtins.")) == 0) {
        return false;
    }
    if (include_closure_defines(chosen)) {
        return true;
    }
    const char *last = strrchr(chosen, '.');
    if (!last || last == chosen) {
        return false;
    }
    const char *owner = last;
    while (owner > chosen && owner[-1] != '.') {
        owner--;
    }
    char owner_name[CBM_SZ_256];
    size_t olen = (size_t)(last - owner);
    if (olen == 0 || olen >= sizeof(owner_name)) {
        return false;
    }
    memcpy(owner_name, owner, olen);
    owner_name[olen] = '\0';
    const qn_array_t *types = (const qn_array_t *)cbm_ht_get(r->by_name, owner_name);
    for (int i = 0; types && i < types->count && i < REG_MAX_CANDIDATES; i++) {
        if (cbm_label_is_type_like(cbm_registry_label_of(r, types->items[i])) &&
            include_closure_defines(types->items[i])) {
            return true;
        }
    }
    return false;
}

/* The candidates the caller's include closure declares (at most `max_out`), 0
 * without an include scope or with a closure that could not be finished. */
static int filter_include_closure(const cbm_registry_t *r, const qn_array_t *arr, const char **out,
                                  int max_out) {
    int n = 0;
    for (int i = 0; _inc_gbuf && i < arr->count && n < max_out; i++) {
        bool reached = include_closure_reaches(r, arr->items[i]);
        if (_inc_unbounded) {
            return 0;
        }
        if (reached) {
            out[n++] = arr->items[i];
        }
    }
    return n;
}

static bool value_receiver_blind(const cbm_registry_t *r, const qn_array_t *arr,
                                 const char *callee_name, const char *chosen, const char *module_qn,
                                 const char **import_vals, int import_count, CBMLanguage lang) {
    const char *dot = gate_first_dot(callee_name);
    const char *colons = strstr(callee_name, "::");
    if (!dot || (colons && colons < dot)) {
        return false; /* bare name, or a :: path */
    }
    const char *start = callee_name;
    while (ascii_is_space(*start)) {
        start++;
    }
    bool ctor = strncmp(start, "new ", 4) == 0;
    if (!ctor &&
        (ascii_is_upper(start[0]) || (lang == CBM_LANG_CSHARP && cs_type_keyword_root(start)))) {
        return false; /* a type root: receiver_chain_admits */
    }
    gate_seg_t root = gate_segment(start, (size_t)(dot - start));
    if (!ctor && self_receiver_root(root.text, root.len)) {
        return false;
    }
    if (import_count > 0 && is_import_reachable(r, chosen, import_vals, import_count)) {
        return false;
    }
    size_t mlen = module_qn ? strlen(module_qn) : 0;
    if (mlen > 0 && strncmp(chosen, module_qn, mlen) == 0 && chosen[mlen] == '.') {
        return false;
    }
    if (lang == CBM_LANG_C || lang == CBM_LANG_CPP) {
        const char *label = cbm_registry_label_of(r, chosen);
        if (label && strcmp(label, "Field") == 0) {
            return false; /* CBM_FIELD_CALL_BY_OWNER: the C member resolver decides */
        }
        if (caller_declares_owner(r, chosen, module_qn)) {
            return false;
        }
        if (include_closure_reaches(r, chosen)) {
            return false; /* declared in a header the caller includes */
        }
    }
    if (gate_chain_any(callee_name, seg_names_ancestry, chosen)) {
        return false;
    }
    if (!ctor && lang != CBM_LANG_GO) { /* the hint never runs for Go */
        for (int i = 0; i < arr->count; i++) {
            if (arr->items[i] != chosen && seg_is_hint_owner(root, arr->items[i])) {
                return false;
            }
        }
    }
    return true;
}

/* Where the receiver gate applies, by the calling file's language: an
 * allowlist by measurement. A language is listed only where a hand-read
 * seeded sample of the calls the gate refuses there, on a real corpus, was
 * at least ~85% wrong. GATE_FULL: both its unique_name binds and its
 * suffix_match picks cleared that. GATE_SUFFIX_ONLY: only the suffix_match
 * picks (a choice among same-named candidates by path proximity alone) did,
 * so the language keeps its unique_name binds. Every other language -- the
 * ones measured below the bar (Java, Kotlin, Swift, Ruby, Objective-C), the
 * ones where it refused nothing (C, Dart, and the languages with their own
 * member-call guard after resolution: Python, the JS/TS family, Perl), and
 * every language not measured -- keeps its name-only binds. */
typedef enum { GATE_OFF, GATE_SUFFIX_ONLY, GATE_FULL } gate_scope_t;

static gate_scope_t gate_scope(CBMLanguage lang) {
    switch (lang) {
    case CBM_LANG_GO:
    case CBM_LANG_CPP:
    case CBM_LANG_CSHARP:
    case CBM_LANG_LUA:
    case CBM_LANG_TCL:
    case CBM_LANG_GROOVY:
    case CBM_LANG_ELIXIR:
        return GATE_FULL;
    case CBM_LANG_SCALA:
    case CBM_LANG_RUST:
    case CBM_LANG_PHP:
        return GATE_SUFFIX_ONLY;
    default:
        return GATE_OFF;
    }
}

/* #1897's type check for the one name-only exit it did not cover: the
 * fallback of resolve_multi_with_imports that ranks every candidate when the
 * file's imports reach none (Scala `Future.exception` bound a Variable in a
 * test, then MultiplexedFinagleService.exception). Refused when the chosen
 * candidate's ancestry is not in the chain and no candidate's is by the same
 * words (Elixir's `Scheduler` names the scheduler module) -- when one is, the
 * pick is left for the parallel resolver's field-type hint. */
static bool type_receiver_blind(const qn_array_t *arr, const char *callee_name, const char *chosen,
                                CBMLanguage lang) {
    if (receiver_chain_admits(callee_name, chosen, lang)) {
        return false;
    }
    for (int i = 0; i < arr->count; i++) {
        if (gate_chain_any(callee_name, seg_names_ancestry_exactly, arr->items[i])) {
            return false;
        }
    }
    return true;
}

/* `qn` has a dot-separated segment equal to `seg[0, len)`. */
static bool qn_has_segment(const char *qn, const char *seg, size_t len) {
    for (const char *p = qn; *p;) {
        const char *dot = strchr(p, '.');
        size_t n = dot ? (size_t)(dot - p) : strlen(p);
        if (n == len && memcmp(p, seg, len) == 0) {
            return true;
        }
        if (!dot) {
            break;
        }
        p = dot + SKIP_ONE;
    }
    return false;
}

/* C/C++ CALLS: a callee written with an explicit namespace qualifier
 * (`std::move`, `fmt::format`, `port::AcquireLoad`) names a symbol of that
 * namespace. Definition QNs spell it, but not an inline namespace, an alias or
 * one that a macro opens (FMT_BEGIN_NAMESPACE), so each qualifier segment
 * restricts the candidates only when some candidate spells it, as a namespace
 * or as a directory (include/fmt/...) -- then the ones that do not are not the
 * call's target (fmt: `fmt::format` bound a test file's
 * formatter<copy_throwable>.format). `std` is never project code: a `std::`
 * callee keeps only candidates that spell `std` (fmt: `std::move` bound
 * test/mock-allocator.h's allocator_ref.move 67 times). The surviving
 * candidates go to `view` (backed by `items`, at most REG_MAX_CANDIDATES);
 * returns false when the callee has no such qualifier (view untouched). */
static bool candidates_in_cpp_namespace(const qn_array_t *arr, const char *callee_name,
                                        qn_array_t *view, char **items) {
    const char *last = NULL;
    for (const char *p = strstr(callee_name, "::"); p; p = strstr(p + 2, "::")) {
        last = p;
    }
    if (!last || strchr(callee_name, '.') || strstr(callee_name, "->")) {
        return false;
    }
    int n = 0;
    for (int i = 0; i < arr->count && n < REG_MAX_CANDIDATES; i++) {
        items[n++] = arr->items[i];
    }
    for (const char *seg = callee_name; seg < last;) {
        const char *end = strstr(seg, "::");
        size_t len = strcspn(seg, "<:");
        if (len > (size_t)(end - seg)) {
            len = (size_t)(end - seg);
        }
        if (len > 0) {
            bool is_std = len == 3 && memcmp(seg, "std", 3) == 0;
            bool any = is_std;
            for (int i = 0; i < n && !any; i++) {
                any = qn_has_segment(items[i], seg, len);
            }
            if (any) {
                int kept = 0;
                for (int i = 0; i < n; i++) {
                    if (qn_has_segment(items[i], seg, len)) {
                        items[kept++] = items[i];
                    }
                }
                n = kept;
            }
        }
        seg = end + 2;
    }
    memset(view, 0, sizeof(*view));
    view->items = items;
    view->count = n;
    view->cap = n;
    return true;
}

/* A Field, a Method, or the anchor of a class's overload family. */
static bool registry_is_member(const cbm_registry_t *r, const char *qn, const char *label) {
    if (!label) {
        return false;
    }
    if (strcmp(label, "OverloadSet") != 0) {
        return strcmp(label, "Field") == 0 || strcmp(label, "Method") == 0;
    }
    const char *leaf = strrchr(qn, '.');
    char owner[CBM_SZ_1K];
    if (!leaf || (size_t)(leaf - qn) >= sizeof(owner)) {
        return false;
    }
    memcpy(owner, qn, (size_t)(leaf - qn));
    owner[leaf - qn] = '\0';
    return cbm_label_is_type_like(cbm_registry_label_of(r, owner));
}

/* The same-name candidates without the members (registry_is_member)
 * or, when `members` is false, without the free Function nodes, in `view`
 * (backed by `items`, at most REG_MAX_CANDIDATES). */
static void candidates_without(const cbm_registry_t *r, const qn_array_t *arr, bool members,
                               qn_array_t *view, char **items) {
    int n = 0;
    for (int i = 0; i < arr->count; i++) {
        const char *label = cbm_registry_label_of(r, arr->items[i]);
        bool member = registry_is_member(r, arr->items[i], label);
        bool free_function = label && strcmp(label, "Function") == 0;
        if (members ? member : free_function) {
            continue;
        }
        items[n++] = arr->items[i];
    }
    memset(view, 0, sizeof(*view));
    view->items = items;
    view->count = n;
    view->cap = n;
}

/* C++ and CUDA: `obj.f` and `obj->f` name a member of obj, never a free
 * function f (upstream 3444fca2). */
static bool cpp_member_callee(const char *callee_name, CBMLanguage lang) {
    return (lang == CBM_LANG_CPP || lang == CBM_LANG_CUDA) &&
           (strchr(callee_name, '.') || strstr(callee_name, "->"));
}

/* `qn` is a member of a class of the calling file: every segment between the
 * file's symbol scope (`module_qn[0, scope_len)`) and the final name is a
 * class. */
static bool py_own_class_member(const cbm_registry_t *r, const char *qn, const char *module_qn,
                                size_t scope_len) {
    size_t index_len = 0;
    if (_index_rel && cbm_fqn_index_scope(_index_rel, module_qn, &index_len) &&
        index_file_defines(qn)) {
        scope_len = index_len;
    }
    if (!module_qn || strncmp(qn, module_qn, scope_len) != 0 || qn[scope_len] != '.') {
        return false;
    }
    const char *seg = strchr(qn + scope_len + SKIP_ONE, '.');
    if (!seg) {
        return false;
    }
    char owner[CBM_SZ_1K];
    for (; seg; seg = strchr(seg + SKIP_ONE, '.')) {
        size_t len = (size_t)(seg - qn);
        if (len >= sizeof(owner)) {
            return false;
        }
        memcpy(owner, qn, len);
        owner[len] = '\0';
        if (!cbm_label_is_type_like(cbm_registry_label_of(r, owner))) {
            return false;
        }
    }
    return true;
}

/* Strategies 3.5, 3 and 4 over the candidates `arr` (not empty). */
static cbm_resolution_t resolve_name_candidates(const cbm_registry_t *r, const qn_array_t *arr,
                                                const char *callee_name, const char *module_qn,
                                                const char **import_vals, int import_count,
                                                CBMLanguage lang,
                                                const test_caller_t *caller_test) {
    gate_scope_t gate = gate_scope(lang);

    /* Strategy 3.5: a qualified callee disambiguates among multiple same-name
     * candidates by full qualified tail, before bare-name scoring collapses
     * them onto a single winner. */
    if (arr->count > 1) {
        const char *q = qualified_suffix_match(arr, callee_name);
        if (q) {
            return (cbm_resolution_t){q, "qualified_suffix", CONF_QUALIFIED_SUFFIX, REG_RESOLVED};
        }
    }

    /* Strategy 3: unique name, judged by the receiver gate only where it is
     * whole (gate_scope). */
    if (arr->count == SKIP_ONE) {
        if (!receiver_chain_admits(callee_name, arr->items[0], lang) ||
            (gate == GATE_FULL &&
             value_receiver_blind(r, arr, callee_name, arr->items[0], module_qn, import_vals,
                                  import_count, lang))) {
            return empty_result();
        }
        double conf = CONF_UNIQUE_NAME;
        if (import_vals && import_count > 0 &&
            !is_import_reachable(r, arr->items[0], import_vals, import_count)) {
            conf *= DEFAULT_CONFIDENCE;
        }
        return (cbm_resolution_t){arr->items[0], "unique_name", conf, REG_RESOLVED};
    }

    /* Strategy 4: multiple candidates */
    if (import_vals && import_count > 0) {
        cbm_resolution_t res =
            resolve_multi_with_imports(r, arr, module_qn, import_vals, import_count, caller_test);
        /* An answer the file's imports do not reach came from the fallback
         * that ranks every candidate: a name-only guess like the exits here,
         * so on the CALLS path it passes the same receiver gates. */
        if (gate != GATE_OFF && res.qualified_name && res.qualified_name[0] &&
            !is_import_reachable(r, res.qualified_name, import_vals, import_count) &&
            (type_receiver_blind(arr, callee_name, res.qualified_name, lang) ||
             value_receiver_blind(r, arr, callee_name, res.qualified_name, module_qn, import_vals,
                                  import_count, lang))) {
            return empty_result();
        }
        return res;
    }
    /* C and C++: no include maps to a module, but the headers still decide. */
    const char *reached[REG_MAX_CANDIDATES];
    const int reached_count = filter_include_closure(r, arr, reached, REG_MAX_CANDIDATES);
    const char *best =
        reached_count > 0
            ? best_by_import_distance(r, reached, reached_count, module_qn, caller_test)
            : best_by_import_distance(r, (const char **)arr->items, arr->count, module_qn,
                                      caller_test);
    if (best) {
        if (!receiver_chain_admits(callee_name, best, lang) ||
            (gate != GATE_OFF &&
             value_receiver_blind(r, arr, callee_name, best, module_qn, NULL, 0, lang))) {
            return empty_result();
        }
        double conf = candidate_count_penalty(CONF_SUFFIX_MATCH, arr->count);
        return (cbm_resolution_t){best, "suffix_match", conf, arr->count};
    }
    return empty_result();
}

/* The Methods among `arr` that are members of a class of the calling file
 * (`own`), or the candidates that are no Method and that the file's imports
 * reach (`!own`), in `view`, backed by `items` of REG_MAX_CANDIDATES. */
static void candidates_for_python_bare(const cbm_registry_t *r, const qn_array_t *arr, bool own,
                                       const char *module_qn, size_t scope_len,
                                       const char **import_vals, int import_count, qn_array_t *view,
                                       char **items) {
    int n = 0;
    for (int i = 0; i < arr->count; i++) {
        bool method = label_is_method(cbm_registry_label_of(r, arr->items[i]));
        if (method == own &&
            (own ? py_own_class_member(r, arr->items[i], module_qn, scope_len)
                 : import_vals &&
                       is_import_reachable(r, arr->items[i], import_vals, import_count))) {
            items[n++] = arr->items[i];
        }
    }
    memset(view, 0, sizeof(*view));
    view->items = items;
    view->count = n;
    view->cap = n;
}

/* A bare Python name never binds a Method by a name guess: a method is named
 * through a receiver (`self.m`, `obj.m`, `Cls.m`). Upstream 97ebc7d3 states
 * it for calls (celery's `group(...)` bound the method chunks.group, not the
 * class canvas.group); here it covers references and assignments too (78% of
 * django's WRITES were `data = ...` onto GDALBand.data and the like).
 *
 * The one legal bare spelling is a class body naming a method defined earlier
 * in it (`save.alters_data = True`, `@x.setter`, `lookups = wrap(lookups)`).
 * The extractor records no enclosing function there, so such a reference
 * (NAME_RULE_PY_OWN) binds a method of a class of its own file first. An
 * assignment (NAME_RULE_PY_WRITE) binds a name of its own scope: nothing else
 * is left for it to guess.
 *
 * Every other answer that is no Method stands. A Method is refused, and the
 * next choice binds only where the file's imports reach it (django's
 * `reverse(...)`; click's builtin `open(...)` must not go from _LazyFile.open
 * to a function of an example script). */
static cbm_resolution_t resolve_python_bare(const cbm_registry_t *r, const qn_array_t *arr,
                                            const char *callee_name, const char *module_qn,
                                            const char **import_vals, int import_count,
                                            size_t scope_len, uint8_t rule, CBMLanguage lang,
                                            const test_caller_t *caller_test) {
    qn_array_t view;
    char *items[REG_MAX_CANDIDATES];
    if (rule & NAME_RULE_PY_OWN) {
        candidates_for_python_bare(r, arr, true, module_qn, scope_len, NULL, 0, &view, items);
        if (view.count > 0) {
            return resolve_name_candidates(r, &view, callee_name, module_qn, import_vals,
                                           import_count, lang, caller_test);
        }
    }
    if (rule & NAME_RULE_PY_WRITE) {
        return empty_result();
    }
    cbm_resolution_t res = resolve_name_candidates(r, arr, callee_name, module_qn, import_vals,
                                                   import_count, lang, caller_test);
    if (!label_is_method(cbm_registry_label_of(r, res.qualified_name))) {
        return res;
    }
    candidates_for_python_bare(r, arr, false, module_qn, scope_len, import_vals, import_count,
                               &view, items);
    return view.count > 0 ? resolve_name_candidates(r, &view, callee_name, module_qn, import_vals,
                                                    import_count, lang, caller_test)
                          : empty_result();
}

/* Strategy 3+4: Name lookup + suffix match. `rule` (name_rule_t) says which
 * namesakes compete. NAME_RULE_C_CALL: the callee cannot name a member (a
 * bare C call: C has no methods, and a struct member is only ever reached
 * through its object), so Field and Method nodes do not compete.
 * With a Field in the bucket, a unique header function became a suffix_match
 * that the #725 guard then refused (.h is C++): kernel `put_page(page)`
 * 345 -> 9 callers (upstream 2026-10-13 graph audit). Dropping only the
 * Fields made libc `read()` the unique name of a C++ adapter's Method. */
static cbm_resolution_t resolve_name_lookup(const cbm_registry_t *r, const char *callee_name,
                                            const char *module_qn, const char **import_vals,
                                            int import_count, size_t scope_len, uint8_t rule,
                                            CBMLanguage lang, const test_caller_t *caller_test) {
    const char *lookup = simple_name(callee_name);
    qn_array_t *arr = (qn_array_t *)cbm_ht_get(r->by_name, lookup);
    if (!arr || arr->count == 0) {
        return empty_result();
    }
    if (arr->count > REG_MAX_CANDIDATES) {
        return empty_result(); /* unresolvably ambiguous — see REG_MAX_CANDIDATES */
    }
    qn_array_t view;
    // cppcheck-suppress variableScope ; view.items points here
    char *view_items[REG_MAX_CANDIDATES];
    if (rule & NAME_RULE_PY_BARE) {
        return resolve_python_bare(r, arr, callee_name, module_qn, import_vals, import_count,
                                   scope_len, rule, lang, caller_test);
    }
    bool c_call = (rule & NAME_RULE_C_CALL) != 0;
    if (c_call || cpp_member_callee(callee_name, lang)) {
        candidates_without(r, arr, c_call, &view, view_items);
        if (view.count == 0) {
            return empty_result();
        }
        arr = &view;
    }
    qn_array_t ns_view;
    // cppcheck-suppress variableScope ; ns_view.items points here
    char *ns_items[REG_MAX_CANDIDATES];
    if ((lang == CBM_LANG_CPP || lang == CBM_LANG_CUDA) &&
        candidates_in_cpp_namespace(arr, callee_name, &ns_view, ns_items)) {
        if (ns_view.count == 0) {
            return empty_result();
        }
        arr = &ns_view;
    }

    return resolve_name_candidates(r, arr, callee_name, module_qn, import_vals, import_count, lang,
                                   caller_test);
}

/* The strategy chain shared by both public resolve variants. No caching here —
 * cbm_registry_resolve owns the per-file cache. `lang`: see
 * receiver_chain_admits; `caller_test`: see candidate_score. */
static cbm_resolution_t registry_resolve_chain(const cbm_registry_t *r, const char *callee_name,
                                               const char *module_qn, const char **import_map_keys,
                                               const char **import_map_vals, int import_map_count,
                                               size_t scope_len, uint8_t rule, CBMLanguage lang,
                                               const test_caller_t *caller_test) {
    /* Split callee at the first path separator: "pkg.Func" → prefix="pkg",
     * suffix="Func".  Rust/C++ use "::" rather than ".", so honor whichever
     * separator appears first ("lib::square" → prefix="lib", suffix="square").
     * Both separators are unambiguous, so handling "::" never affects "."-only
     * callees. */
    char prefix[CBM_SZ_256] = {0};
    const char *suffix = NULL;
    const char *dot = strchr(callee_name, '.');
    const char *colons = strstr(callee_name, "::");
    const char *sep = dot;
    size_t sep_len = SKIP_ONE; /* length of '.' */
    if (colons && (!sep || colons < sep)) {
        sep = colons;
        sep_len = 2; /* length of "::" */
    }
    if (sep) {
        size_t plen = sep - callee_name;
        if (plen >= sizeof(prefix)) {
            plen = sizeof(prefix) - SKIP_ONE;
        }
        memcpy(prefix, callee_name, plen);
        prefix[plen] = '\0';
        suffix = sep + sep_len;
    } else {
        snprintf(prefix, sizeof(prefix), "%s", callee_name);
    }

    /* Strategy 1: import map */
    const char *imported =
        import_map_lookup(prefix, import_map_keys, import_map_vals, import_map_count);
    bool on_module =
        (rule & NAME_RULE_PY_DOTTED) && py_module_attribute(r, prefix, suffix, imported);
    cbm_resolution_t res = resolve_import_map(r, prefix, suffix, imported, on_module);
    if (lang == CBM_LANG_PYTHON && res.qualified_name && res.qualified_name[0]) {
        res.qualified_name = callable_behind_variable(r, res.qualified_name);
    }
    if (!(res.qualified_name && res.qualified_name[0])) {
        /* Strategy 2: same module */
        res = resolve_same_module(r, callee_name, suffix, module_qn, scope_len);
    }
    char scoped[CBM_SZ_512];
    if ((rule & NAME_RULE_CPP_SCOPED) && !(res.qualified_name && res.qualified_name[0]) &&
        cpp_scoped_name(callee_name, scoped, sizeof(scoped))) {
        const char *qn = cpp_module_namespace_match(r, scoped, module_qn);
        if (qn) {
            res = (cbm_resolution_t){qn, "same_module", CONF_SAME_MODULE, REG_RESOLVED};
        }
    }
    if (res.qualified_name && res.qualified_name[0] && cpp_member_callee(callee_name, lang)) {
        /* The two strategies above look the bare suffix up: a free function
         * they found is not the member, which strategy 3 may still find. */
        const char *label = cbm_registry_label_of(r, res.qualified_name);
        if (label && strcmp(label, "Function") == 0) {
            res = empty_result();
        }
    }
    if (!(res.qualified_name && res.qualified_name[0])) {
        res = resolve_index_file_name(r, callee_name, module_qn);
    }
    if (!(res.qualified_name && res.qualified_name[0])) {
        /* Strategy 3+4: name lookup */
        bool dotted = (rule & NAME_RULE_PY_DOTTED) != 0;
        res = resolve_name_lookup(r, callee_name, module_qn, import_map_vals, import_map_count,
                                  scope_len, dotted ? (uint8_t)NAME_RULE_ANY : rule, lang,
                                  caller_test);
        if (on_module && label_is_method(cbm_registry_label_of(r, res.qualified_name))) {
            res = empty_result(); /* a module has no methods */
        }
    }

    return res;
}

/* call_lang: the calling file's language for a CALLS resolve, CBM_LANG_COUNT
 * for every other one (see receiver_chain_admits). caller_test: the reference
 * comes from test or test-double code (see candidate_score). */
static cbm_resolution_t registry_resolve_scoped(const cbm_registry_t *r, const char *callee_name,
                                                const char *module_qn, const char **import_map_keys,
                                                const char **import_map_vals, int import_map_count,
                                                size_t scope_len, uint8_t rule,
                                                CBMLanguage call_lang,
                                                const test_caller_t *caller_test) {
    if (!r || !callee_name) {
        return empty_result();
    }

    /* Per-file cache: same callee_name in N call sites → 1 chain walk
     * + N-1 O(1) hash hits. module_qn is constant per file so the
     * cache key only needs callee_name (plus the effective scope and the member choice).
     * Within one file call_lang is either the file's own language (a CALLS
     * resolve, which the receiver gate and the C# keyword rule read) or
     * CBM_LANG_COUNT, so "is it a CALLS resolve" pins it and is all the entry
     * has to record of it beside the C# bit; the caller's test verdict can
     * differ between two functions of one file. */
    bool calls_path = call_lang < CBM_LANG_COUNT;
    bool cs_keywords = call_lang == CBM_LANG_CSHARP;
    resolve_cache_entry_t *cached =
        _resolve_cache ? (resolve_cache_entry_t *)cbm_ht_get(_resolve_cache, callee_name) : NULL;
    if (cached && cached->scope_len == scope_len && cached->name_rule == rule &&
        cached->calls_path == calls_path && cached->cs_keywords == cs_keywords &&
        cached->caller_test == (caller_test != NULL)) {
        return cached->res;
    }

    cbm_resolution_t res =
        registry_resolve_chain(r, callee_name, module_qn, import_map_keys, import_map_vals,
                               import_map_count, scope_len, rule, call_lang, caller_test);

    /* Data relations (Table/View) are LINEAGE-ONLY registry members. Common
     * table names (users, orders, config) collide with code identifiers in
     * every language, so no CALLS/USAGE/READS/WRITES/THROWS/handler/decorator
     * consumer may bind them. The SQL lineage path opts in explicitly through
     * cbm_registry_resolve_lineage. */
    if (res.qualified_name && res.qualified_name[0] &&
        cbm_label_is_relation(cbm_registry_label_of(r, res.qualified_name))) {
        res = empty_result();
    }

    /* Cache the result (including empty — caching the negative answer
     * is just as valuable; same name asks the same question). */
    if (cached) {
        /* Same key, different effective scope or member choice: reuse its owned entry/key. */
        cached->res = res;
        cached->scope_len = scope_len;
        cached->name_rule = rule;
        cached->calls_path = calls_path;
        cached->cs_keywords = cs_keywords;
        cached->caller_test = caller_test != NULL;
    } else if (_resolve_cache) {
        resolve_cache_entry_t *e = (resolve_cache_entry_t *)malloc(sizeof(*e));
        if (e) {
            e->res = res;
            e->scope_len = scope_len;
            e->name_rule = rule;
            e->calls_path = calls_path;
            e->cs_keywords = cs_keywords;
            e->caller_test = caller_test != NULL;
            char *kdup = strdup(callee_name);
            if (kdup) {
                cbm_ht_set(_resolve_cache, kdup, e);
            } else {
                free(e);
            }
        }
    }
    return res;
}

cbm_resolution_t cbm_registry_resolve(const cbm_registry_t *r, const char *callee_name,
                                      const char *module_qn, const char **import_map_keys,
                                      const char **import_map_vals, int import_map_count) {
    return registry_resolve_scoped(r, callee_name, module_qn, import_map_keys, import_map_vals,
                                   import_map_count, module_qn ? strlen(module_qn) : 0,
                                   NAME_RULE_ANY, CBM_LANG_COUNT, NULL);
}

/* What `name` (cpp_scoped_name) names in the innermost scope of `scope_qn`, a
 * symbol of the module, that has it. The scopes are the namespaces, and the
 * classes for a base clause (`in_class`; a member call is the LSP's to bind).
 * The module itself is left to strategy 2. */
static const char *cpp_lexical_match(const cbm_registry_t *r, const char *name,
                                     const char *scope_qn, const char *module_qn, bool in_class) {
    char candidate[CBM_SZ_1K];
    size_t module_len = strlen(module_qn);
    size_t name_len = strlen(name);
    size_t len = strlen(scope_qn);
    if (len + name_len + 2 > sizeof(candidate)) {
        return NULL;
    }
    memcpy(candidate, scope_qn, len);
    for (; len > module_len; len--) {
        if (candidate[len - SKIP_ONE] == '.' || (len < strlen(scope_qn) && scope_qn[len] != '.')) {
            continue;
        }
        candidate[len] = '\0';
        const char *label = cbm_registry_label_of(r, candidate);
        if (label && !(in_class && cbm_label_is_type_like(label))) {
            continue;
        }
        candidate[len] = '.';
        memcpy(candidate + len + SKIP_ONE, name, name_len + SKIP_ONE);
        const char *hit = (const char *)cbm_ht_get_key(r->exact, candidate);
        memcpy(candidate, scope_qn, strlen(scope_qn));
        if (hit && strcmp(hit, scope_qn) != 0 && !constructor_qn(hit)) {
            return hit;
        }
    }
    return NULL;
}

/* Of the same-name candidates a suffix match had to guess among, the one in
 * the innermost namespace that encloses `scope_qn`: `run()` in namespace b is
 * b::run of another file before a::run. Reached candidates (by import or
 * include) come first; `guess` stands where the namespaces do not decide. */
static const char *cpp_enclosing_namespace_match(const cbm_registry_t *r, const char *name,
                                                 const char *scope_qn, const char *module_qn,
                                                 const char **import_vals, int import_count,
                                                 const char *guess,
                                                 const test_caller_t *caller_test) {
    const char *leaf = strrchr(name, '.');
    const qn_array_t *arr =
        (const qn_array_t *)cbm_ht_get(r->by_name, leaf ? leaf + SKIP_ONE : name);
    if (!arr || arr->count > REG_MAX_CANDIDATES) {
        return guess;
    }
    const char *scope = scope_qn + strlen(module_qn) + SKIP_ONE;
    size_t name_len = strlen(name);
    bool guess_reached = is_import_reachable(r, guess, import_vals, import_count) ||
                         include_closure_reaches(r, guess);
    size_t scope_len = strlen(scope);
    while (scope_len > 0) {
        do {
            scope_len--;
        } while (scope_len > 0 && scope[scope_len] != '.');
        if (scope_len == 0) {
            break;
        }
        const char *reached[REG_MAX_CANDIDATES];
        const char *other[REG_MAX_CANDIDATES];
        int reached_count = 0;
        int other_count = 0;
        for (int i = 0; i < arr->count; i++) {
            const char *qn = arr->items[i];
            size_t len = strlen(qn);
            size_t tail = scope_len + name_len + SKIP_ONE;
            if (len <= tail + SKIP_ONE || qn[len - tail - SKIP_ONE] != '.' ||
                strncmp(qn + len - tail, scope, scope_len) != 0 ||
                qn[len - name_len - SKIP_ONE] != '.' || strcmp(qn + len - name_len, name) != 0) {
                continue;
            }
            if (strcmp(qn, guess) == 0) {
                return guess;
            }
            if (constructor_qn(qn)) {
                continue;
            }
            bool included = is_import_reachable(r, qn, import_vals, import_count) ||
                            include_closure_reaches(r, qn);
            for (int v = 0; v < import_count && !included; v++) {
                included = cpp_include_holds(r, qn, import_vals[v]);
            }
            if (included) {
                reached[reached_count++] = qn;
            } else {
                other[other_count++] = qn;
            }
        }
        const char *best = NULL;
        if (reached_count > 0) {
            best = best_by_import_distance(r, reached, reached_count, module_qn, caller_test);
        } else if (!guess_reached && other_count > 0) {
            best = best_by_import_distance(r, other, other_count, module_qn, caller_test);
        }
        if (best) {
            return best;
        }
    }
    return guess;
}

/* registry_resolve_scoped for a C++ or CUDA name written in `scope_qn`, the QN
 * of the enclosing function or class; NULL or the module's own when unknown. */
static cbm_resolution_t resolve_cpp_scoped(const cbm_registry_t *r, const char *name,
                                           const char *module_qn, const char **import_map_keys,
                                           const char **import_map_vals, int import_map_count,
                                           uint8_t rule, CBMLanguage call_lang,
                                           const char *scope_qn, bool in_class,
                                           const test_caller_t *caller_test) {
    char scoped[CBM_SZ_512];
    size_t module_len = module_qn ? strlen(module_qn) : 0;
    bool has_scope = r && module_len && scope_qn && strncmp(scope_qn, module_qn, module_len) == 0 &&
                     scope_qn[module_len] == '.' && cpp_scoped_name(name, scoped, sizeof(scoped));
    if (has_scope) {
        const char *hit = cpp_lexical_match(r, scoped, scope_qn, module_qn, in_class);
        if (!hit && strstr(name, "::")) { /* `struct Table::Rep {` keeps its spelling */
            hit = cpp_lexical_match(r, name, scope_qn, module_qn, in_class);
        }
        if (hit) {
            return (cbm_resolution_t){hit, "same_module", CONF_SAME_MODULE, REG_RESOLVED};
        }
    }
    cbm_resolution_t res = registry_resolve_scoped(
        r, name, module_qn, import_map_keys, import_map_vals, import_map_count, module_len,
        (uint8_t)(rule | NAME_RULE_CPP_SCOPED), call_lang, caller_test);
    /* The one candidate left counts as a guess too: `void b::f() {}` of a file
     * that does not open b is a Method, which a bare call never competes for. */
    if (has_scope && res.qualified_name && res.qualified_name[0] && res.strategy &&
        (strcmp(res.strategy, "suffix_match") == 0 || strcmp(res.strategy, "unique_name") == 0)) {
        res.qualified_name =
            cpp_enclosing_namespace_match(r, scoped, scope_qn, module_qn, import_map_vals,
                                          import_map_count, res.qualified_name, caller_test);
    }
    return res;
}

static bool lang_is_cpp(CBMLanguage lang) {
    return lang == CBM_LANG_CPP || lang == CBM_LANG_CUDA;
}

static size_t lang_scope_len(const char *module_qn, CBMLanguage lang) {
    return lang == CBM_LANG_PYTHON ? cbm_fqn_symbol_scope_len(module_qn)
                                   : (module_qn ? strlen(module_qn) : 0);
}

cbm_resolution_t cbm_registry_resolve_lang(const cbm_registry_t *r, const char *callee_name,
                                           const char *module_qn, const char **import_map_keys,
                                           const char **import_map_vals, int import_map_count,
                                           CBMLanguage lang) {
    if (lang_is_cpp(lang)) {
        return resolve_cpp_scoped(r, callee_name, module_qn, import_map_keys, import_map_vals,
                                  import_map_count, NAME_RULE_ANY, CBM_LANG_COUNT, NULL, false,
                                  NULL);
    }
    return registry_resolve_scoped(r, callee_name, module_qn, import_map_keys, import_map_vals,
                                   import_map_count, lang_scope_len(module_qn, lang), NAME_RULE_ANY,
                                   CBM_LANG_COUNT, NULL);
}

/* The name_rule_t of a Python reference or call written in `scope_qn`, the
 * enclosing function's QN (the module's at module level and in a class body). */
static uint8_t python_bare_rule(const cbm_registry_t *r, const char *name, const char *scope_qn,
                                bool is_write) {
    if (!name || strpbrk(name, ".:")) {
        return NAME_RULE_PY_DOTTED;
    }
    uint8_t rule = NAME_RULE_PY_BARE;
    const char *label = scope_qn ? cbm_registry_label_of(r, scope_qn) : NULL;
    if (!label || (strcmp(label, "Function") != 0 && strcmp(label, "Method") != 0)) {
        rule |= NAME_RULE_PY_OWN;
    }
    if (is_write) {
        rule |= NAME_RULE_PY_WRITE;
    }
    return rule;
}

cbm_resolution_t cbm_registry_resolve_base_lang(const cbm_registry_t *r, const char *base_name,
                                                const char *module_qn, const char **import_map_keys,
                                                const char **import_map_vals, int import_map_count,
                                                CBMLanguage lang, const char *class_qn) {
    if (lang_is_cpp(lang)) {
        return resolve_cpp_scoped(r, base_name, module_qn, import_map_keys, import_map_vals,
                                  import_map_count, NAME_RULE_C_CALL, CBM_LANG_COUNT, class_qn,
                                  true, NULL);
    }
    return registry_resolve_scoped(r, base_name, module_qn, import_map_keys, import_map_vals,
                                   import_map_count, lang_scope_len(module_qn, lang), NAME_RULE_ANY,
                                   CBM_LANG_COUNT, NULL);
}

cbm_resolution_t cbm_registry_resolve_ref(const cbm_registry_t *r, const char *ref_name,
                                          const char *module_qn, const char **import_map_keys,
                                          const char **import_map_vals, int import_map_count,
                                          CBMLanguage lang, const char *scope_qn, bool is_write,
                                          const char *caller_test) {
    test_caller_t tc = {caller_test, lang};
    if (lang_is_cpp(lang)) {
        return resolve_cpp_scoped(r, ref_name, module_qn, import_map_keys, import_map_vals,
                                  import_map_count, NAME_RULE_ANY, CBM_LANG_COUNT, scope_qn, false,
                                  caller_test ? &tc : NULL);
    }
    return registry_resolve_scoped(r, ref_name, module_qn, import_map_keys, import_map_vals,
                                   import_map_count, lang_scope_len(module_qn, lang),
                                   lang == CBM_LANG_PYTHON
                                       ? python_bare_rule(r, ref_name, scope_qn, is_write)
                                       : (uint8_t)NAME_RULE_ANY,
                                   CBM_LANG_COUNT, caller_test ? &tc : NULL);
}

static cbm_resolution_t resolve_call_lang(const cbm_registry_t *r, const char *callee_name,
                                          const char *module_qn, const char **import_map_keys,
                                          const char **import_map_vals, int import_map_count,
                                          CBMLanguage lang, const char *scope_qn,
                                          const char *caller_test) {
    test_caller_t tc = {caller_test, lang};
    if (lang_is_cpp(lang)) {
        return resolve_cpp_scoped(r, callee_name, module_qn, import_map_keys, import_map_vals,
                                  import_map_count, NAME_RULE_ANY, lang, scope_qn, false,
                                  caller_test ? &tc : NULL);
    }
    /* A bare C call never names a member: a struct member is reached through
     * its object (cbm_call_onto_field_policy refuses every Field it lands on)
     * and C has no methods. So its Field and Method namesakes do not compete
     * for the name; a C member call keeps them. A bare Python call has its
     * own rule (resolve_python_bare); every other language takes all. */
    uint8_t rule = NAME_RULE_ANY;
    if (lang == CBM_LANG_PYTHON) {
        rule = python_bare_rule(r, callee_name, scope_qn, false);
    } else if (lang == CBM_LANG_C && callee_name && !strchr(callee_name, '.') &&
               !strstr(callee_name, "->")) {
        rule = NAME_RULE_C_CALL;
    }
    return registry_resolve_scoped(r, callee_name, module_qn, import_map_keys, import_map_vals,
                                   import_map_count, lang_scope_len(module_qn, lang), rule, lang,
                                   caller_test ? &tc : NULL);
}

cbm_resolution_t cbm_registry_resolve_call_lang(const cbm_registry_t *r, const char *callee_name,
                                                const char *module_qn, const char **import_map_keys,
                                                const char **import_map_vals, int import_map_count,
                                                CBMLanguage lang) {
    return resolve_call_lang(r, callee_name, module_qn, import_map_keys, import_map_vals,
                             import_map_count, lang, NULL, NULL);
}

cbm_resolution_t cbm_registry_resolve_lineage(const cbm_registry_t *r, const char *callee_name,
                                              const char *module_qn, const char **import_map_keys,
                                              const char **import_map_vals, int import_map_count) {
    if (!r || !callee_name) {
        return empty_result();
    }
    /* Relation-PERMITTING variant, for SQL FROM/JOIN lineage usages only.
     * Deliberately uncached: the per-file cache is keyed by bare callee_name and
     * stores the relation-VETOED answer of the default variant, so sharing it
     * would poison one variant with the other's semantics. A SQL file holds few
     * distinct relation refs, so the chain walk stays cheap. */
    return registry_resolve_chain(r, callee_name, module_qn, import_map_keys, import_map_vals,
                                  import_map_count, module_qn ? strlen(module_qn) : 0,
                                  NAME_RULE_ANY, CBM_LANG_COUNT, NULL);
}

/* ── Fuzzy Resolve ──────────────────────────────────────────────── */

/* Filter candidates by import reachability. Returns count of reachable. */
static int filter_import_reachable(const cbm_registry_t *r, const char **candidates, int count,
                                   const char **import_vals, int import_count, const char **out,
                                   int max_out) {
    int n = 0;
    for (int i = 0; i < count && n < max_out; i++) {
        if (is_import_reachable(r, candidates[i], import_vals, import_count)) {
            out[n++] = candidates[i];
        }
    }
    return n;
}

cbm_fuzzy_result_t cbm_registry_fuzzy_resolve(const cbm_registry_t *r, const char *callee_name,
                                              const char *module_qn, const char **import_map_keys,
                                              const char **import_map_vals, int import_map_count) {
    (void)import_map_keys;
    cbm_fuzzy_result_t no_match = {{0}, false};
    if (!r || !callee_name) {
        return no_match;
    }

    /* Extract simple name (last segment after dots) */
    const char *lookup = simple_name(callee_name);
    qn_array_t *arr = (qn_array_t *)cbm_ht_get(r->by_name, lookup);
    if (!arr || arr->count == 0) {
        return no_match;
    }
    if (arr->count > REG_MAX_CANDIDATES) {
        return no_match; /* unresolvably ambiguous — see REG_MAX_CANDIDATES */
    }

    bool have_imports = (import_map_vals && import_map_count > 0);

    /* Single candidate */
    if (arr->count == SKIP_ONE) {
        double conf = CONF_FUZZY_SINGLE;
        if (have_imports &&
            !is_import_reachable(r, arr->items[0], import_map_vals, import_map_count)) {
            conf *= DEFAULT_CONFIDENCE;
        }
        return (cbm_fuzzy_result_t){{arr->items[0], "fuzzy", conf, REG_RESOLVED}, true};
    }

    /* Multiple candidates: filter by import reachability */
    const char *filtered[CBM_SZ_256];
    int fcount = arr->count;
    const char **fptr = (const char **)arr->items;

    if (have_imports) {
        fcount = filter_import_reachable(r, (const char **)arr->items, arr->count, import_map_vals,
                                         import_map_count, filtered, CBM_SZ_256);
        fptr = filtered;
    }

    if (fcount == 0) {
        /* No import-reachable — use originals with penalty */
        const char *best =
            best_by_import_distance(r, (const char **)arr->items, arr->count, module_qn, NULL);
        if (!best) {
            return no_match;
        }
        return (cbm_fuzzy_result_t){
            {best, "fuzzy",
             candidate_count_penalty(CONF_FUZZY_MULTI * REG_HALF_PENALTY, arr->count), arr->count},
            true};
    }
    if (fcount == SKIP_ONE) {
        return (cbm_fuzzy_result_t){
            {fptr[0], "fuzzy", candidate_count_penalty(CONF_FUZZY_SINGLE, arr->count), arr->count},
            true};
    }
    const char *best = best_by_import_distance(r, fptr, fcount, module_qn, NULL);
    if (!best) {
        return no_match;
    }
    return (cbm_fuzzy_result_t){
        {best, "fuzzy", candidate_count_penalty(CONF_FUZZY_MULTI, fcount), fcount}, true};
}

/* ── FindEndingWith ─────────────────────────────────────────────── */

struct few_ctx {
    const char *target; /* ".suffix" */
    size_t target_len;
    const char **results;
    int count;
    int cap;
};

static void few_scan(const char *key, void *value, void *ud) {
    (void)value;
    struct few_ctx *ctx = (few_ctx *)ud;
    size_t klen = strlen(key);
    if (klen >= ctx->target_len && strcmp(key + klen - ctx->target_len, ctx->target) == 0) {
        if (ctx->count >= ctx->cap) {
            ctx->cap = ctx->cap ? ctx->cap * PAIR_LEN : REG_INIT_CAP;
            ctx->results = (__typeof__(ctx->results))safe_realloc(ctx->results, (size_t)ctx->cap *
                                                                                    sizeof(char *));
        }
        ctx->results[ctx->count++] = key;
    }
}

int cbm_registry_find_ending_with(const cbm_registry_t *r, const char *suffix, const char ***out) {
    if (!r || !suffix || !out) {
        if (out) {
            *out = NULL;
        }
        return 0;
    }

    /* Build ".suffix" target */
    size_t slen = strlen(suffix);
    char *target = (char *)malloc(slen + REG_SUFFIX_ALLOC);
    target[0] = '.';
    memcpy(target + SKIP_ONE, suffix, slen + SKIP_ONE);

    struct few_ctx ctx = {target, slen + SKIP_ONE, NULL, 0, 0};
    cbm_ht_foreach(r->exact, few_scan, &ctx);

    free(target);
    *out = ctx.results;
    return ctx.count;
}

/* Public wrapper for is_import_reachable (testing). */
bool cbm_registry_is_import_reachable(const char *candidate_qn, const char **import_vals,
                                      int import_count) {
    return is_import_reachable(NULL, candidate_qn, import_vals, import_count);
}

/* #725: drop a suffix_match CALLS edge when the caller language and the target
 * file's language disagree.
 *
 * suffix_match is language-AGNOSTIC: two same-named symbols in different
 * languages collapse onto one winner chosen by import distance, so a Python
 * Store.commit() call attaches to a JS function named commit, and a Bash main
 * to a Python main. get_architecture then reports hotspots whose in-degree is
 * inherited from another language entirely.
 *
 * unique_name (candidates == 1) is a different strategy and is deliberately
 * left alone; so are same_module / import_map / lsp_*, which all have real
 * evidence behind them. JS/TS/TSX are ONE family, so a .ts helper calling a
 * .tsx function is not dropped. Pure; unit-tested in test_registry.cpp. */
static bool cbm_js_ts_family(CBMLanguage lang) {
    return lang == CBM_LANG_JAVASCRIPT || lang == CBM_LANG_TYPESCRIPT || lang == CBM_LANG_TSX;
}

static const char *cbm_reg_path_basename(const char *path) {
    if (!path || !path[0]) {
        return path;
    }
    const char *slash = strrchr(path, '/');
#ifdef _WIN32
    const char *bslash = strrchr(path, '\\');
    if (bslash && (!slash || bslash > slash)) {
        slash = bslash;
    }
#endif
    return slash ? slash + 1 : path;
}

/* C and C++ are one family for cross-language reference checks: .h maps to
 * CBM_LANG_CPP in the extension table, so a .c file referencing a symbol
 * declared in its own header would otherwise read as a language boundary. */
static bool cbm_c_cpp_family(CBMLanguage lang) {
    return lang == CBM_LANG_C || lang == CBM_LANG_CPP;
}

/* True when a and b count as one language for the cross-language guards. The
 * JS/TS/TSX family is one language for both guards. C and C++ are one family
 * only when c_cpp_is_one_family is set (the reference guard): .h maps to
 * CBM_LANG_CPP, so a .c file referencing its own header would otherwise read as
 * a boundary. */
static bool same_language_family(CBMLanguage a, CBMLanguage b, bool c_cpp_is_one_family) {
    if (a == b) {
        return true;
    }
    if (cbm_js_ts_family(a) && cbm_js_ts_family(b)) {
        return true;
    }
    return c_cpp_is_one_family && cbm_c_cpp_family(a) && cbm_c_cpp_family(b);
}

/* Language of a target file, from its basename. cbm_language_for_filename
 * scans the special-filename and extension tables (hundreds of strcmp calls),
 * and the guards run once per resolved edge. Consecutive edges from one file
 * mostly land in the same few target files, so a caller-owned memo of the last
 * basename skips the table scan. The answer is identical: the lookup is a pure
 * function of the basename for the lifetime of one per-file loop. memo may be
 * NULL. */
static CBMLanguage target_file_language(const char *target_file_path, cbm_lang_memo_t *memo) {
    const char *base = cbm_reg_path_basename(target_file_path);
    if (!memo) {
        return cbm_language_for_filename(base);
    }
    if (memo->valid && strcmp(memo->base, base) == 0) {
        return memo->lang;
    }
    CBMLanguage lang = cbm_language_for_filename(base);
    size_t len = strlen(base);
    if (len < sizeof(memo->base)) {
        memcpy(memo->base, base, len + SKIP_ONE);
        memo->lang = lang;
        memo->valid = true;
    }
    return lang;
}

/* A `.inc` basename maps to BitBake, but discovery parses a C-family `.inc`
 * fragment as C++ by content (cbm_disambiguate_inc). The basename alone cannot
 * tell which grammar indexed the target, so a C or C++ caller is not across a
 * language boundary from a `.inc` target. Fork-side: upstream 51fd445f routes
 * the file but leaves its guards reading the extension table. */
static bool c_family_reaches_inc(CBMLanguage caller_lang, CBMLanguage target_lang,
                                 const char *target_file_path) {
    if (!cbm_c_cpp_family(caller_lang) || target_lang != CBM_LANG_BITBAKE) {
        return false;
    }
    const char *dot = strrchr(cbm_reg_path_basename(target_file_path), '.');
    return dot && strcmp(dot, ".inc") == 0;
}

/* Build and configuration languages have no cross-language call semantics: a
 * Makefile's `$(eval ...)` or a CMake `function(...)` names nothing in a C
 * file, so a bare-name bind into another language is always a collision
 * (upstream's kernel probe: Makefile targets bound to `sk_psock.eval`). */
static bool build_config_language(CBMLanguage lang) {
    return lang == CBM_LANG_MAKEFILE || lang == CBM_LANG_CMAKE || lang == CBM_LANG_YAML ||
           lang == CBM_LANG_TOML || lang == CBM_LANG_JSON || lang == CBM_LANG_INI ||
           lang == CBM_LANG_DOCKERFILE;
}

bool cbm_suppress_cross_language_suffix_match(CBMLanguage caller_lang, const char *target_file_path,
                                              const char *strategy) {
    /* unique_name is the candidates==1 case and is not this guard — except for
     * a build or configuration caller, where even a unique match into another
     * language is a collision by construction. */
    if (!strategy) {
        return false;
    }
    bool config_caller = build_config_language(caller_lang);
    if (strcmp(strategy, "suffix_match") != 0 &&
        !(config_caller && strcmp(strategy, "unique_name") == 0)) {
        return false;
    }
    if (caller_lang == CBM_LANG_COUNT || !target_file_path || !target_file_path[0]) {
        return false;
    }
    CBMLanguage target_lang = target_file_language(target_file_path, NULL);
    return target_lang != CBM_LANG_COUNT &&
           !same_language_family(caller_lang, target_lang, /*c_cpp_is_one_family=*/false) &&
           !c_family_reaches_inc(caller_lang, target_lang, target_file_path);
}

/* #1928: USAGE / WRITES / READS analog of the CALLS guard above. A variable or
 * field reference resolved by the short-name registry must not cross a
 * language boundary: unlike CALLS, a reference edge carries no import-closure
 * evidence at all -- a Go test's local `event` and an eBPF C probe's automatic
 * `event` share nothing but the spelling, so EVERY registry strategy is a
 * bare-name guess here and none is exempt. The JS/TS family keeps its
 * exemption, and C/C++ count as one family (.h maps to CBM_LANG_CPP). */
static bool cross_language_ref(CBMLanguage caller_lang, const char *target_file_path,
                               cbm_lang_memo_t *memo) {
    if (caller_lang == CBM_LANG_COUNT || !target_file_path || !target_file_path[0]) {
        return false;
    }
    CBMLanguage target_lang = target_file_language(target_file_path, memo);
    return target_lang != CBM_LANG_COUNT &&
           !same_language_family(caller_lang, target_lang, /*c_cpp_is_one_family=*/true) &&
           !c_family_reaches_inc(caller_lang, target_lang, target_file_path);
}

bool cbm_suppress_cross_language_ref(CBMLanguage caller_lang, const char *target_file_path) {
    return cross_language_ref(caller_lang, target_file_path, NULL);
}

bool cbm_suppress_ref_edge(CBMLanguage lang, bool is_member_access, const cbm_gbuf_node_t *target,
                           cbm_lang_memo_t *memo) {
    return cross_language_ref(lang, target->file_path, memo) ||
           cbm_suppress_bare_field_ref(lang, is_member_access, target->label);
}

bool cbm_go_suppress_unexported_ref(CBMLanguage lang, const char *caller_file,
                                    const cbm_gbuf_node_t *target) {
    if (lang != CBM_LANG_GO || !caller_file || !target->name || !target->file_path) {
        return false;
    }
    char first = target->name[0];
    if (first != '_' && (first < 'a' || first > 'z')) {
        return false;
    }
    size_t len = strlen(target->file_path);
    if (len < strlen(".go") || strcmp(target->file_path + len - strlen(".go"), ".go") != 0) {
        return false;
    }
    const char *here = strrchr(caller_file, '/');
    const char *there = strrchr(target->file_path, '/');
    size_t here_len = here ? (size_t)(here - caller_file) : 0;
    size_t there_len = there ? (size_t)(there - target->file_path) : 0;
    return here_len != there_len || strncmp(caller_file, target->file_path, here_len) != 0;
}

cbm_field_call_policy_t cbm_call_onto_field_policy(CBMLanguage caller_lang, const char *callee_text,
                                                   const char *target_label,
                                                   const char *target_file_path) {
    /* The short-name registry holds Field nodes, so a call spelled like some
     * struct member can resolve onto that Field. Three shapes are decided here:
     *   - a caller in another language: nothing but the spelling connects a
     *     Bash `command` or a Python `sorted()` to a C struct member (the
     *     #1928 reference rule, with its C/C++ family exemption);
     *   - a bare C call (`socket(...)`, a function-pointer parameter
     *     `want(x)`): a bare C name is never a struct member;
     *   - a C or C++ member call (`cb.close(ctx)`, `text.size()`): the type of
     *     the object decides which struct's member is called, never the
     *     member name alone. The C LSP publishes owners in both modes.
     * A bare C++ call keeps its resolution (a method body reaches its own
     * members without a selector), and so does every other language. */
    if (!target_label || strcmp(target_label, "Field") != 0) {
        return CBM_FIELD_CALL_KEEP;
    }
    if (cbm_suppress_cross_language_ref(caller_lang, target_file_path)) {
        return CBM_FIELD_CALL_DROP;
    }
    if (caller_lang != CBM_LANG_C && caller_lang != CBM_LANG_CPP) {
        return CBM_FIELD_CALL_KEEP;
    }
    if (callee_text && (strchr(callee_text, '.') || strstr(callee_text, "->"))) {
        return CBM_FIELD_CALL_BY_OWNER;
    }
    return caller_lang == CBM_LANG_C ? CBM_FIELD_CALL_DROP : CBM_FIELD_CALL_KEEP;
}

/* ── C++ calls bound by name onto a class member ─────────────────── */

static bool node_has_prop(const cbm_gbuf_node_t *node, const char *quoted_key) {
    return node->properties_json && strstr(node->properties_json, quoted_key);
}

/* Read without doubt: no parse trouble, and one definition behind the QN. A
 * typedef ("Type") names another class. */
static bool cpp_node_is_certain(const cbm_gbuf_node_t *node) {
    return !node_has_prop(node, "\"" CBM_PROP_UNCERTAIN "\":") &&
           !node_has_prop(node, "\"variants\":") && strcmp(node->label, "Type") != 0;
}

/* The node at `qn` without its last segment (split outside template brackets,
 * at '.' or "::"); *parent_len is the length left. NULL when nothing is there. */
static const cbm_gbuf_node_t *cpp_enclosing_node(const cbm_gbuf_t *gbuf, std::string_view qn,
                                                 size_t *parent_len) {
    int depth = 0;
    size_t cut = 0;
    for (size_t i = 0; i < qn.size(); i++) {
        if (qn[i] == '<') {
            depth++;
        } else if (qn[i] == '>' && depth > 0) {
            depth--;
        } else if (depth == 0 && (qn[i] == '.' || qn.substr(i, 2) == "::")) {
            cut = i;
            i += qn[i] == ':';
        }
    }
    *parent_len = depth == 0 ? cut : 0;
    return *parent_len ? cbm_gbuf_find_by_qn(gbuf, std::string(qn.substr(0, cut)).c_str()) : NULL;
}

/* The one class named `name`; NULL for none or several (*count tells). */
static const cbm_gbuf_node_t *cpp_only_type_named(const cbm_gbuf_t *gbuf, std::string_view name,
                                                  int *count) {
    const cbm_gbuf_node_t **nodes = NULL;
    int n = 0;
    const cbm_gbuf_node_t *type = NULL;
    *count = 0;
    if (cbm_gbuf_find_by_name(gbuf, std::string(name).c_str(), &nodes, &n) == 0) {
        for (int i = 0; i < n; i++) {
            if (nodes[i] && cbm_label_is_type_like(nodes[i]->label)) {
                type = nodes[i];
                ++*count;
            }
        }
    }
    return *count == 1 ? type : NULL;
}

/* The class name without template arguments: a specialization is taken for its
 * primary template. */
static std::string_view cpp_class_name(const cbm_gbuf_node_t *type) {
    std::string_view name = type->name ? type->name : "";
    return name.substr(0, name.find('<'));
}

/* The bases in the class's `base_classes`, as written. */
static std::vector<std::string_view> cpp_bases(const cbm_gbuf_node_t *type) {
    static const char key[] = "\"base_classes\":[";
    std::vector<std::string_view> bases;
    const char *p = type->properties_json ? strstr(type->properties_json, key) : NULL;
    for (p = p ? p + sizeof(key) - 1 : ""; *p == '"';) {
        const char *end = strchr(++p, '"');
        if (!end) {
            break;
        }
        bases.emplace_back(p, (size_t)(end - p));
        p = end + 1;
        p += *p == ',';
    }
    return bases;
}

/* Every base of the class is GoogleTest's own. */
static bool cpp_only_gtest_bases(const cbm_gbuf_node_t *type) {
    for (std::string_view base : cpp_bases(type)) {
        if (base.starts_with("::")) {
            base.remove_prefix(2);
        }
        if (base != "testing::Test" && base != "testing::TestWithParam" &&
            base != "testing::WithParamInterface") {
            return false;
        }
    }
    return true;
}

/* `type` derives from a class named `name`, by the names of its bases. */
static bool cpp_derives_from(const cbm_gbuf_t *gbuf, const cbm_gbuf_node_t *type,
                             std::string_view name, int depth) {
    enum { MAX_DEPTH = 6 };
    for (std::string_view base : cpp_bases(type)) {
        size_t colons = base.rfind("::");
        base.remove_prefix(colons == std::string_view::npos ? 0 : colons + 2);
        if (base == name) {
            return true;
        }
        int count = 0;
        const cbm_gbuf_node_t *next = cpp_only_type_named(gbuf, base, &count);
        if (count > 1 ||
            (next && depth < MAX_DEPTH && cpp_derives_from(gbuf, next, name, depth + 1))) {
            return true; /* several classes of that name: not ruled out */
        }
    }
    return false;
}

/* `caller` is a function outside every class. True when it is no GoogleTest
 * body, or one whose fixture is one clean class unrelated to `owner`. The node
 * is named `<macro>_<fixture>_<test>`; the fixture is the only prefix of the
 * rest that names a class. */
static bool cpp_function_is_foreign(const cbm_gbuf_t *gbuf, const cbm_gbuf_node_t *caller,
                                    const cbm_gbuf_node_t *owner) {
    std::string_view name = caller->name ? caller->name : "";
    if (!name.starts_with("TEST_") && !name.starts_with("TYPED_TEST_")) {
        return true;
    }
    /* Every body derives from testing::Test, whose members a repository that
     * holds GoogleTest defines. */
    if (strcmp(owner->name, "Test") == 0 || strcmp(owner->name, "TestWithParam") == 0 ||
        strcmp(owner->name, "WithParamInterface") == 0) {
        return false;
    }
    bool has_fixture = false;
    for (std::string_view macro : {"TYPED_TEST_P_", "TYPED_TEST_", "TEST_F_", "TEST_P_"}) {
        if (name.starts_with(macro)) {
            name.remove_prefix(macro.size());
            has_fixture = true;
            break;
        }
    }
    if (!has_fixture) {
        return true; /* TEST names a suite, not a class */
    }
    const cbm_gbuf_node_t *fixture = NULL;
    for (size_t cut = name.find('_'); cut != std::string_view::npos;
         cut = name.find('_', cut + 1)) {
        int count = 0;
        const cbm_gbuf_node_t *type = cpp_only_type_named(gbuf, name.substr(0, cut), &count);
        if (count > 1 || (type && fixture)) {
            return false;
        }
        fixture = type ? type : fixture;
    }
    return fixture && fixture != owner && cpp_node_is_certain(fixture) &&
           cpp_only_gtest_bases(fixture);
}

bool cbm_cpp_suppress_foreign_member_call(const cbm_gbuf_t *gbuf, CBMLanguage caller_lang,
                                          const char *module_qn, const char *callee_text,
                                          const cbm_gbuf_node_t *caller,
                                          const cbm_gbuf_node_t *target, const char *strategy) {
    if ((caller_lang != CBM_LANG_CPP && caller_lang != CBM_LANG_CUDA) || !gbuf || !module_qn ||
        !callee_text || !strategy || !caller || !caller->label || !caller->qualified_name ||
        !target || !target->label || !target->qualified_name || strchr(callee_text, '.') ||
        strstr(callee_text, "->")) {
        return false;
    }
    bool field = strcmp(target->label, "Field") == 0;
    if (!field &&
        ((strcmp(target->label, "Method") != 0 && strcmp(target->label, "OverloadSet") != 0) ||
         (strcmp(strategy, "unique_name") != 0 && strcmp(strategy, "suffix_match") != 0))) {
        return false;
    }
    /* The class at the target's scope; a namespace function stored as Method
     * has none. */
    size_t owner_len = 0;
    const cbm_gbuf_node_t *owner = cpp_enclosing_node(gbuf, target->qualified_name, &owner_len);
    if (!owner || !owner->name || !cbm_label_is_type_like(owner->label) ||
        !cpp_node_is_certain(owner) ||
        (!field && (node_has_prop(target, "\"" CBM_PROP_UNCERTAIN "\":") ||
                    (target->name && cpp_class_name(owner) == target->name)))) {
        return false; /* unclear, or a constructor call */
    }
    std::string_view callee = callee_text;
    if (size_t colons = callee.rfind("::"); colons != std::string_view::npos) {
        if (!field) {
            return false;
        }
        std::string_view scope = callee.substr(0, colons);
        scope = scope.substr(0, scope.find('<'));
        size_t inner = scope.rfind("::");
        scope.remove_prefix(inner == std::string_view::npos ? 0 : inner + 2);
        int count = 0;
        const cbm_gbuf_node_t *named = cpp_only_type_named(gbuf, scope, &count);
        return scope != cpp_class_name(owner) &&
               (count == 0 || (named && cpp_node_is_certain(named) &&
                               !node_has_prop(named, "\"base_classes\":")));
    }
    if ((strcmp(caller->label, "Function") != 0 && strcmp(caller->label, "Method") != 0) ||
        node_has_prop(caller, "\"" CBM_PROP_UNCERTAIN "\":")) {
        return false;
    }
    std::string_view qn = caller->qualified_name;
    size_t module_len = strlen(module_qn);
    if (!qn.starts_with(module_qn) || qn.size() <= module_len || qn[module_len] != '.') {
        return false;
    }
    int classes = 0;
    for (;;) {
        size_t len = 0;
        const cbm_gbuf_node_t *scope = cpp_enclosing_node(gbuf, qn, &len);
        if (len <= module_len) {
            break;
        }
        qn = qn.substr(0, len);
        if (scope && cbm_label_is_type_like(scope->label)) {
            /* The owner itself, a class with bases, or one the owner derives
             * from (`run()` calls a virtual hook() a derived class defines). */
            if (cpp_class_name(scope) == cpp_class_name(owner) || !cpp_node_is_certain(scope) ||
                node_has_prop(scope, "\"base_classes\":") ||
                (!field && cpp_derives_from(gbuf, owner, cpp_class_name(scope), 0))) {
                return false;
            }
            classes++;
        }
    }
    if (classes > 0) {
        return true;
    }
    /* A Method whose class is not at its scope could be a member of anything. */
    return strcmp(caller->label, "Function") == 0 && cpp_function_is_foreign(gbuf, caller, owner);
}

bool cbm_c_member_binds_by_owner(bool is_c, bool is_member_access) {
    /* The member half of `a.b` / `a->b` is not a name in any C scope: only the
     * type of `a` gives `b` a meaning. Handing the bare `b` to the short-name
     * registry bound whichever Field (or function, or variable) was called
     * `b`. Such a reference binds through the C LSP's field-owner rows; an
     * object the LSP could not type binds only a member name that is unique
     * in the project (cbm_registry_unique_field_qn), never one of several.
     *
     * C-gated like the Go rule above: a C++ or Objective-C method body
     * reaches its own members without a selector, and their member accesses
     * keep the existing resolution until their LSPs publish owners too. */
    return is_c && is_member_access;
}

const char *cbm_registry_unique_field_qn(const cbm_registry_t *r, const char *member_name) {
    /* A member name that exactly one Field in the whole project carries names
     * that Field without any choice being made. This is what an untyped C
     * member access may still bind: the defect in bare-name member resolution
     * was the arbitrary pick among SEVERAL same-named members. Only Fields are
     * candidates -- a function or variable of the same name can never be what
     * `a.b` means -- and two of them bind nothing. */
    const char **qns = NULL;
    int count = 0;
    if (!r || !member_name || cbm_registry_find_by_name(r, member_name, &qns, &count) != 0 ||
        !qns) {
        return NULL;
    }
    const char *only = NULL;
    for (int i = 0; i < count; i++) {
        const char *label = qns[i] ? cbm_registry_label_of(r, qns[i]) : NULL;
        if (!label || strcmp(label, "Field") != 0) {
            continue;
        }
        if (only && strcmp(only, qns[i]) != 0) {
            return NULL;
        }
        only = qns[i];
    }
    return only;
}

bool cbm_registry_field_name_ambiguous(const cbm_registry_t *r, const char *member_name) {
    const char **qns = NULL;
    int count = 0;
    if (!r || !member_name || cbm_registry_find_by_name(r, member_name, &qns, &count) != 0 ||
        !qns) {
        return false;
    }
    const char *first = NULL;
    for (int i = 0; i < count; i++) {
        const char *label = qns[i] ? cbm_registry_label_of(r, qns[i]) : NULL;
        if (!label || strcmp(label, "Field") != 0) {
            continue;
        }
        if (first && strcmp(first, qns[i]) != 0) {
            return true;
        }
        first = qns[i];
    }
    return false;
}

bool cbm_suppress_call_target(CBMLanguage lang, const cbm_gbuf_node_t *target,
                              const char *strategy) {
    return cbm_suppress_cross_language_suffix_match(lang, target->file_path, strategy) ||
           cbm_go_suppress_textual_field_call(lang == CBM_LANG_GO, target->label, strategy);
}

/* Length of the QN prefix the defs of the caller's file carry: its module QN
 * (cbm_pipeline_fqn_module), minus the trailing `__init__` / `index` segment
 * that symbol QNs drop (pkg/__init__.py defines proj.pkg.f). 0 when there is
 * no module QN or `qualified_name` does not extend that prefix. */
static size_t python_def_prefix_len(const char *module_qn, const char *qualified_name) {
    static const char *const dropped[] = {".__init__", ".index"};
    size_t n = module_qn ? strlen(module_qn) : 0;
    for (size_t i = 0; i < sizeof(dropped) / sizeof(dropped[0]); i++) {
        size_t k = strlen(dropped[i]);
        if (n > k && strcmp(module_qn + n - k, dropped[i]) == 0) {
            n -= k;
            break;
        }
    }
    if (n == 0 || !qualified_name || strncmp(qualified_name, module_qn, n) != 0 ||
        qualified_name[n] != '.') {
        return 0;
    }
    return n;
}

/* Python looks a bare name up in the calling def's own scope, then in each
 * enclosing def's scope, and only then in the module and the builtins; a class
 * body is never among them. So a bare `index()` in create_app, or `visit(...)`
 * in a def nested in method Tree.visit, names the def bound in the nearest
 * enclosing def -- create_app.index, Tree.visit.visit -- before anything a
 * module-wide strategy would find. Walks scope_qn outward while its prefixes
 * are registered defs or classes (skipping the classes) and stops at the
 * caller's module (`module_qn`), which the other strategies own -- a same-QN
 * function of a package __init__.py is never an enclosing scope. Empty unless
 * such a local exists. Uncached: the answer depends on the caller, not only on
 * the name (upstream #1548). */
cbm_resolution_t cbm_registry_resolve_lexical(const cbm_registry_t *r, const char *callee_name,
                                              const char *scope_qn, const char *module_qn) {
    char scope[CBM_SZ_512];
    char candidate[CBM_SZ_512];
    size_t len = scope_qn ? strlen(scope_qn) : 0;
    size_t floor = python_def_prefix_len(module_qn, scope_qn);
    if (!r || !callee_name || !callee_name[0] || strchr(callee_name, '.') ||
        strstr(callee_name, "::") || len == 0 || len >= sizeof(scope) || floor == 0) {
        return empty_result();
    }
    memcpy(scope, scope_qn, len + SKIP_ONE);
    while (strlen(scope) > floor) {
        const char *label = (const char *)cbm_ht_get(r->exact, scope);
        if (!label) {
            break;
        }
        if (registry_label_is_callable(label)) {
            int n = snprintf(candidate, sizeof(candidate), "%s.%s", scope, callee_name);
            const char *stored_key =
                n > 0 && (size_t)n < sizeof(candidate) ? cbm_ht_get_key(r->exact, candidate) : NULL;
            if (stored_key) {
                return (cbm_resolution_t){stored_key, "lexical_scope", CONF_LEXICAL_SCOPE,
                                          REG_RESOLVED};
            }
        }
        char *dot = strrchr(scope, '.');
        if (!dot) {
            break;
        }
        *dot = '\0';
    }
    return empty_result();
}

/* The registry step both call resolvers (pass_calls.cpp, pass_parallel.cpp)
 * run once the LSP has not answered: a Python bare name bound in an enclosing
 * def first (the LSP binds those locals itself; this covers the sites it did
 * not resolve), then the language-aware chain. One entry point, so the two
 * resolvers cannot diverge on the rule. */
cbm_resolution_t cbm_registry_resolve_call_scoped(const cbm_registry_t *r, const char *callee_name,
                                                  const char *module_qn,
                                                  const char **import_map_keys,
                                                  const char **import_map_vals,
                                                  int import_map_count, CBMLanguage lang,
                                                  const char *scope_qn, const char *caller_test) {
    if (lang == CBM_LANG_PYTHON) {
        cbm_resolution_t lexical =
            cbm_registry_resolve_lexical(r, callee_name, scope_qn, module_qn);
        if (lexical.qualified_name && lexical.qualified_name[0]) {
            return lexical;
        }
    }
    return resolve_call_lang(r, callee_name, module_qn, import_map_keys, import_map_vals,
                             import_map_count, lang, scope_qn, caller_test);
}

/* ── JS/TS import bindings read from the graph (upstream 5ea878ef) ────────
 *
 * The IMPORTS edges of a file are the same on both routes and after an update, so the
 * names its import statements bind are followed there, from the file the calling pass
 * set with cbm_registry_index_file_begin. */
enum { JS_REEXPORT_HOPS = 4 };

/* The IMPORTS edge of the import `local` of the file `rel`; NULL when no statement binds
 * that name. */
static const cbm_gbuf_edge_t *js_import_edge(const char *project, const char *rel,
                                             const char *local) {
    char key[CBM_SZ_256];
    int n = snprintf(key, sizeof(key), "\"local_name\":\"%s\"", local);
    if (n <= 0 || (size_t)n >= sizeof(key)) {
        return NULL;
    }
    char *file_qn = cbm_pipeline_fqn_compute(project, rel, "__file__");
    const cbm_gbuf_node_t *file = file_qn ? cbm_gbuf_find_by_qn(_index_gbuf, file_qn) : NULL;
    free(file_qn);
    const cbm_gbuf_edge_t **edges = NULL;
    int count = 0;
    if (!file ||
        cbm_gbuf_find_edges_by_source_type(_index_gbuf, file->id, "IMPORTS", &edges, &count) != 0) {
        return NULL;
    }
    for (int i = 0; i < count; i++) {
        const char *props = edges[i]->properties_json;
        if (props && strstr(props, key) && !strstr(props, CBM_IMPORT_PROP_STAND_IN)) {
            return edges[i];
        }
    }
    return NULL;
}

/* The member an edge of a destructured require takes out of its module; false for any
 * other import. */
static bool js_import_edge_member(const cbm_gbuf_edge_t *edge, char *out, size_t size) {
    const char *at = strstr(edge->properties_json, CBM_IMPORT_PROP_MEMBER);
    if (!at) {
        return false;
    }
    at += strlen(CBM_IMPORT_PROP_MEMBER);
    const char *end = strchr(at, '"');
    if (!end || end == at || (size_t)(end - at) >= size) {
        return false;
    }
    memcpy(out, at, (size_t)(end - at));
    out[end - at] = '\0';
    return true;
}

/* The Module node behind an import target. An import of a directory names its Folder (the
 * Project for the root) and means the index file there. */
static const cbm_gbuf_node_t *js_target_module(const cbm_gbuf_node_t *target) {
    if (!target || !target->label || !target->qualified_name) {
        return NULL;
    }
    if (strcmp(target->label, "Folder") != 0 && strcmp(target->label, "Project") != 0) {
        return target;
    }
    char qn[CBM_SZ_512];
    int n = snprintf(qn, sizeof(qn), "%s.index", target->qualified_name);
    return n > 0 && (size_t)n < sizeof(qn) ? cbm_gbuf_find_by_qn(_index_gbuf, qn) : NULL;
}

/* The definition `member` of the file of the Module node `module`. An index file's
 * definitions are named under its directory, a scope it shares with a file beside that
 * directory, so there the definition must be the index file's own. */
static const char *js_own_member(const cbm_registry_t *r, const cbm_gbuf_node_t *module,
                                 const char *member) {
    size_t scope_len = strlen(module->qualified_name);
    bool index_file = cbm_fqn_index_scope(module->file_path, module->qualified_name, &scope_len);
    char qn[CBM_SZ_512];
    int n = snprintf(qn, sizeof(qn), "%.*s.%s", (int)scope_len, module->qualified_name, member);
    const char *found = n > 0 && (size_t)n < sizeof(qn) ? cbm_ht_get_key(r->exact, qn) : NULL;
    if (!found || !index_file) {
        return found;
    }
    const cbm_gbuf_node_t *def = cbm_gbuf_find_by_qn(_index_gbuf, found);
    bool own = def && def->file_path && strcmp(def->file_path, module->file_path) == 0;
    return own ? found : NULL;
}

/* The definition that `member` of the module `target` is: the module's own, or, for a
 * CommonJS module that passes on what it requires itself (`const { m } =
 * require('./impl'); module.exports = { m };`), the one that name is there. */
static const char *js_exported_member(const cbm_registry_t *r, const char *project,
                                      const cbm_gbuf_node_t *target, const char *member) {
    char passed_on[CBM_SZ_128];
    for (int hop = 0; hop < JS_REEXPORT_HOPS; hop++) {
        const cbm_gbuf_node_t *module = js_target_module(target);
        if (!module || !module->file_path) {
            return NULL;
        }
        const char *found = js_own_member(r, module, member);
        if (found) {
            return found;
        }
        const cbm_gbuf_edge_t *edge = js_import_edge(project, module->file_path, member);
        if (!edge || !js_import_edge_member(edge, passed_on, sizeof(passed_on))) {
            return NULL;
        }
        member = passed_on;
        target = cbm_gbuf_find_by_id(_index_gbuf, edge->target_id);
    }
    return NULL;
}

/* What a name of a JS/TS file is, when an import statement of the file binds it.
 * `name` may be a member call, `Local.rest`. */
typedef struct {
    const char *target; /* the definition; NULL when it was not found */
    bool exact;         /* bound by a destructured require: `target` or nothing */
} js_import_name_t;

static js_import_name_t js_resolve_import_name(const cbm_registry_t *r, const char *name,
                                               const CBMImportArray *imports, const char *project,
                                               CBMLanguage lang) {
    js_import_name_t none = {NULL, false};
    bool js = lang == CBM_LANG_JAVASCRIPT || lang == CBM_LANG_TYPESCRIPT || lang == CBM_LANG_TSX;
    if (!js || !r || !name || !imports || !project || !_index_gbuf || !_index_rel) {
        return none;
    }
    size_t root_len = js_receiver_root_len(name);
    const char *rest = root_len > 0 ? name + root_len + SKIP_ONE : NULL;
    if (rest && name[root_len] != '.') {
        return none; /* `a?.b` */
    }
    if (!rest) {
        root_len = strlen(name);
    }
    const CBMImport *bound = NULL;
    for (int i = 0; i < imports->count; i++) {
        const CBMImport *imp = &imports->items[i];
        if (imp->local_name && !imp->local_name_synthesized &&
            strncmp(imp->local_name, name, root_len) == 0 && imp->local_name[root_len] == '\0') {
            bound = imp;
            if (imp->require_member) {
                break;
            }
        }
    }
    if (!bound) {
        return none;
    }
    js_import_name_t result = {NULL, bound->require_member && !rest};
    const cbm_gbuf_edge_t *edge = js_import_edge(project, _index_rel, bound->local_name);
    if (!edge) {
        return result;
    }
    const cbm_gbuf_node_t *module = cbm_gbuf_find_by_id(_index_gbuf, edge->target_id);
    if (!rest) {
        result.target = js_exported_member(
            r, project, module, bound->require_member ? bound->require_member : bound->local_name);
        return result;
    }
    if (!bound->require_member) {
        /* `lib.f()`: `lib` is the module when the statement binds the whole of it. */
        result.target = strchr(rest, '.') ? NULL : js_exported_member(r, project, module, rest);
        return result;
    }
    const char *owner = js_exported_member(r, project, module, bound->require_member);
    char qn[CBM_SZ_512];
    int n = owner ? snprintf(qn, sizeof(qn), "%s.%s", owner, rest) : 0;
    result.target = n > 0 && (size_t)n < sizeof(qn) ? cbm_ht_get_key(r->exact, qn) : NULL;
    return result;
}

/* An answer that names no import binding: none, a name guess, or a definition found
 * somewhere below the imported path. */
static bool js_import_answer_is_open(const cbm_resolution_t *res) {
    return !res->qualified_name || !res->qualified_name[0] ||
           cbm_weak_short_name_strategy(res->strategy) ||
           (res->strategy && strcmp(res->strategy, "import_map_suffix") == 0);
}

cbm_resolution_t cbm_registry_resolve_call_site(const cbm_registry_t *r, const CBMCall *call,
                                                const CBMImportArray *imports, const char *project,
                                                const char *module_qn, const char **import_map_keys,
                                                const char **import_map_vals, int import_map_count,
                                                CBMLanguage lang, const char *caller_test) {
    js_import_name_t name = js_resolve_import_name(r, call->callee_name, imports, project, lang);
    if (call->callee_is_locally_bound) {
        name.target = NULL; /* a parameter or variable hides the import */
    }
    cbm_resolution_t bound = {name.target, "import_map", CONF_IMPORT_MAP, REG_RESOLVED};
    if (name.exact) {
        return name.target ? bound : empty_result();
    }
    if (name.target && strchr(call->callee_name, '.')) {
        return bound;
    }
    cbm_resolution_t res = cbm_registry_resolve_call_scoped(
        r, call->callee_name, module_qn, import_map_keys, import_map_vals, import_map_count, lang,
        call->enclosing_func_qn, caller_test);
    return name.target && js_import_answer_is_open(&res) ? bound : res;
}

cbm_resolution_t cbm_registry_resolve_ref_site(const cbm_registry_t *r, const char *ref_name,
                                               bool is_member_access, const CBMImportArray *imports,
                                               const char *project, const char *module_qn,
                                               const char **import_map_keys,
                                               const char **import_map_vals, int import_map_count,
                                               CBMLanguage lang, const char *scope_qn,
                                               bool is_write, const char *caller_test) {
    js_import_name_t name = {NULL, false};
    if (!is_member_access && ref_name && !strchr(ref_name, '.')) {
        name = js_resolve_import_name(r, ref_name, imports, project, lang);
    }
    cbm_resolution_t bound = {name.target, "import_map", CONF_IMPORT_MAP, REG_RESOLVED};
    if (name.exact) {
        return name.target ? bound : empty_result();
    }
    cbm_resolution_t res =
        cbm_registry_resolve_ref(r, ref_name, module_qn, import_map_keys, import_map_vals,
                                 import_map_count, lang, scope_qn, is_write, caller_test);
    return name.target && js_import_answer_is_open(&res) ? bound : res;
}
