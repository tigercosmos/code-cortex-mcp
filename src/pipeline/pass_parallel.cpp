#include "pipeline/result_store.h"
/*
 * pass_parallel.c — Three-phase parallel pipeline.
 *
 * Phase 3A: Parallel extract + create definition nodes (per-worker gbufs)
 * Phase 3B: Serial registry build + edge creation from cached results
 * Phase 4:  Parallel call/usage/semantic resolution (per-worker edge bufs)
 *
 * Each file is read and parsed ONCE (Phase 3A). The CBMFileResult is cached
 * and reused for resolution (Phase 4), eliminating 3x redundant I/O + parsing.
 *
 * Depends on: worker_pool, graph_buffer (shared IDs + merge), extraction (cbm.h)
 */
#include "foundation/constants.h"

enum {
    PP_RING = 4,
    PP_RING_MASK = 3,
    PP_JSON_MARGIN = 10,
    PP_ESC_MARGIN = 3,
    PP_ESC_SPACE = 2,
    /* Fixed bytes around a serialized JSON field: ,"key":"value" / ,"key":[...]
     * -> comma + 2 key quotes + colon + 2 value quotes (resp. brackets). */
    PP_JSON_FIELD_OVERHEAD = 6,
    PP_ARGS_MARGIN = 20,
    /* ,"line":<int> -> comma + key (7) + colon + up to 10 digits + NUL. */
    PP_LINE_MARGIN = 24,
    PP_LOG_THRESH = 24,
    PP_LOG_INTERVAL = 10,
    PP_TIMER_THRESH = 1000,
    /* Extraction memory back-pressure: when the process is over its RSS budget,
     * a worker reclaims + naps before pulling another file so peers can finish
     * and return pages. Bounded spins avoid deadlock when the resident graph
     * itself is near budget (then proceed with a soft overshoot). */
    PP_BACKPRESSURE_MAX_SPINS = 40,
    PP_BACKPRESSURE_NAP_NS = 3000000, /* 3 ms */
};
#define PP_NSEC_PER_SEC 1000000000ULL
#define PP_USEC_PER_MS 1000000ULL
#define PP_HALF_CONF 0.5
#define PP_FIELD_HINT_CONF 0.85
enum { PP_CSHARP_M_PREFIX_LEN = 2 };

/* Absolute source-retention ceilings for the parallel extract pipeline.
 *
 * The extract worker copies each file's source bytes into result->arena so
 * the fused cross-file LSP step in resolve_worker can re-parse without
 * re-opening the file. That retention is TRANSIENT (freed at run end) but it
 * is a PEAK-RSS driver: every retained byte is resident at once across the
 * extract→resolve handoff.
 *
 * A cap here is a FLOOR as much as a ceiling: whatever total we allow, we
 * WILL hold that much resident at peak on a large repo. rust-analyzer bounds
 * retained file *text* to a small fixed budget and re-reads source on a miss
 * rather than scaling the retained set with host RAM — because the re-read is
 * cheap relative to holding tens of GB resident. We follow the same model:
 *   - derive the total budget from the process memory budget (budget/8),
 *   - BUT clamp the RAM-derived DEFAULT to a small absolute ceiling (1 GiB)
 *     so a 512 GiB host does not retain 64 GiB of source it would re-read
 *     cheaply anyway, and keep the per-file cap modest (32 MiB) so one
 *     pathological generated blob cannot monopolise the budget.
 * A file dropped from retention is NOT lost to cross-file resolution:
 * resolve_worker re-reads it on demand, bounded and freed immediately
 * (source_reread fallback). Both caps are env-overridable — CBM_RETAIN_TOTAL_MB
 * / CBM_RETAIN_PER_FILE_MB raise or lower the auto-derived defaults directly
 * (the hard ceilings bound only the RAM-derived default, never a deliberate
 * operator/caller choice). */
#define PP_RETAIN_TOTAL_HARD_MAX_BYTES (1024ULL * 1024 * 1024)  /* 1 GiB default ceiling */
#define PP_RETAIN_PER_FILE_HARD_MAX_BYTES (32ULL * 1024 * 1024) /* 32 MiB per file */
#include "pipeline/pipeline.h"
#include "pipeline/pipeline_internal.h"
#include "pipeline/pass_lsp_cross.h" /* cbm_pxc_* helpers for fused cross-file LSP */
#include "pipeline/lsp_resolve.h"
#include "helpers.h" /* cbm_kind_in_set_free_cache — per-worker-thread cache teardown */
#include "pipeline/worker_pool.h"
#include "foundation/compat.h"
#include "foundation/compat_fs.h"
#include "foundation/compat_thread.h"
#include "graph_buffer/graph_buffer.h"
#include "service_patterns.h"
#include "foundation/platform.h"
#include "foundation/hash_table.h"
#include "foundation/log.h"
#include "foundation/slab_alloc.h"
#include "foundation/mem.h"
#include "foundation/str_util.h"
#include "foundation/profile.h"
#include "foundation/compat_regex.h"
#include "foundation/limits.h"
#include "foundation/sha256.h"
#include "cbm.h"
#include "simhash/minhash.h"
#include "semantic/ast_profile.h"

#include "foundation/cbm_atomic.h"
#include <errno.h>
#include <stdint.h>

#include <algorithm>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <string>
#include <unordered_set>
#include <time.h>

/* Back-pressure nap-cycle counter (test observability): each execution of the
 * over-budget collect+nap gate counts one cycle. Lets tests assert the gate does
 * not re-pay the full nap tax on every file pull when napping cannot reclaim
 * memory (the resident floor, not in-flight transients, holds the budget). */
static std::atomic<long> g_bp_nap_cycles{0};

long cbm_pp_bp_nap_cycles(void) {
    return atomic_load_explicit(&g_bp_nap_cycles, memory_order_relaxed);
}

void cbm_pp_bp_nap_cycles_reset(void) {
    atomic_store_explicit(&g_bp_nap_cycles, 0L, memory_order_relaxed);
}

/* A truncated walk is a coverage gap like a partial parse, and until now it was
 * the only one kept quiet: walk_truncated and lsp_skipped were set and nothing
 * reported them, so a file the walk abandoned halfway looked fully indexed.
 * Saying how far it got is the difference between a graph with a known hole
 * and a graph that quietly lies about its coverage. Independent of the parse
 * coverage entries: a truncated walk is not a parse error. */
const char *cbm_walk_coverage_entry(const CBMFileResult *r, char *reason, size_t reason_sz) {
    if (!r || r->has_error) {
        return NULL;
    }
    if (r->walk_truncated) {
        snprintf(reason, reason_sz, "%u/%u nodes walked", r->walk_nodes_visited, r->tree_nodes);
        return "walk_truncated";
    }
    if (r->lsp_skipped) {
        snprintf(reason, reason_sz, "%s, %u nodes", cbm_lsp_skip_reason_name(r->lsp_skip_reason),
                 r->tree_nodes);
        return "lsp_skipped";
    }
    return NULL;
}

/* Parse a positive MB-valued retention env knob (CBM_RETAIN_*_MB) into bytes.
 * Follows the limits.c strtol convention: unset / unparseable / non-positive
 * → return 0 so the caller keeps its derived default. */
static size_t cbm_retain_env_bytes(const char *name) {
    const char *raw = getenv(name);
    if (!raw || !raw[0]) {
        return 0;
    }
    errno = 0;
    char *end = NULL;
    long v = strtol(raw, &end, 10);
    if (errno != 0 || end == raw || *end != '\0' || v <= 0) {
        return 0;
    }
    return (size_t)v * 1024 * 1024;
}

/* Auto-derived TOTAL retention budget: a fraction of the process memory
 * budget, clamped to the absolute ceiling. The clamp bounds ONLY this
 * RAM-derived default — a huge-RAM host must not retain tens of GB it would
 * re-read cheaply. When the budget is unset (tests / no cgroup) fall back to
 * the ceiling. */
static size_t cbm_parallel_extract_default_total_cap(void) {
    size_t cap = cbm_mem_budget();
    if (cap > 0) {
        cap /= 8;
    } else {
        cap = PP_RETAIN_TOTAL_HARD_MAX_BYTES;
    }
    if (cap > PP_RETAIN_TOTAL_HARD_MAX_BYTES) {
        cap = PP_RETAIN_TOTAL_HARD_MAX_BYTES;
    }
    return cap;
}

/* Auto-derived PER-FILE cap: modest absolute ceiling, never above the total. */
static size_t cbm_parallel_extract_default_per_file_cap(size_t total_cap) {
    size_t cap = PP_RETAIN_PER_FILE_HARD_MAX_BYTES;
    if (cap > total_cap) {
        cap = total_cap;
    }
    return cap;
}

/* Resolve the effective retention options from (in precedence order):
 * explicit caller opts > CBM_RETAIN_*_MB env knobs > RAM-derived defaults.
 * The absolute hard ceilings apply only to the RAM-derived defaults; an
 * operator/caller that sets a value explicitly is trusted. The only invariant
 * enforced unconditionally is per-file ≤ total. */
static cbm_parallel_extract_opts_t cbm_parallel_extract_resolve_opts(
    const cbm_parallel_extract_opts_t *opts) {
    cbm_parallel_extract_opts_t resolved = {
        .retain_sources = true,
        .retain_sources_set = true,
        .retain_total_budget_bytes = cbm_parallel_extract_default_total_cap(),
        .retain_per_file_max_bytes = 0,
    };

    size_t env_total = cbm_retain_env_bytes("CBM_RETAIN_TOTAL_MB");
    if (env_total > 0) {
        resolved.retain_total_budget_bytes = env_total;
    }

    resolved.retain_per_file_max_bytes =
        cbm_parallel_extract_default_per_file_cap(resolved.retain_total_budget_bytes);
    size_t env_per_file = cbm_retain_env_bytes("CBM_RETAIN_PER_FILE_MB");
    if (env_per_file > 0) {
        resolved.retain_per_file_max_bytes = env_per_file;
    }

    if (opts) {
        if (opts->retain_sources_set) {
            resolved.retain_sources = opts->retain_sources;
        }
        if (opts->retain_total_budget_bytes > 0) {
            resolved.retain_total_budget_bytes = opts->retain_total_budget_bytes;
        }
        if (opts->retain_per_file_max_bytes > 0) {
            resolved.retain_per_file_max_bytes = opts->retain_per_file_max_bytes;
        }
    }

    /* Correctness invariant: a single file can never exceed the total budget. */
    if (resolved.retain_per_file_max_bytes > resolved.retain_total_budget_bytes) {
        resolved.retain_per_file_max_bytes = resolved.retain_total_budget_bytes;
    }
    return resolved;
}

static uint64_t extract_now_ns(void) {
    struct timespec ts;
    cbm_clock_gettime(CLOCK_MONOTONIC, &ts);
    return ((uint64_t)ts.tv_sec * PP_NSEC_PER_SEC) + (uint64_t)ts.tv_nsec;
}

/* ── Helpers (duplicated from pass files — kept static for isolation) ── */

/* Read file into a malloc'd buffer (= mimalloc in production).
 * *out_size receives the on-disk size and *out_status the failure reason so the
 * caller can attribute a skip to the right phase (read vs oversized) instead of
 * a silent drop. Both out params may be NULL. */
static char *read_file(const char *path, int *out_len, long *out_size,
                       cbm_read_status_t *out_status) {
    if (out_size) {
        *out_size = 0;
    }
    if (out_status) {
        *out_status = CBM_READ_OK;
    }
    FILE *f = cbm_fopen(path, "rb");
    if (!f) {
        if (out_status) {
            *out_status = CBM_READ_OPEN_FAIL;
        }
        return NULL;
    }
    (void)fseek(f, 0, SEEK_END);
    long size = ftell(f);
    (void)fseek(f, 0, SEEK_SET);
    if (out_size) {
        *out_size = size;
    }
    if (size <= 0) {
        (void)fclose(f);
        if (out_status) {
            *out_status = CBM_READ_EMPTY;
        }
        return NULL;
    }
    if (size > cbm_max_file_bytes()) { /* generous, env-configurable cap (B4) */
        (void)fclose(f);
        if (out_status) {
            *out_status = CBM_READ_OVERSIZED;
        }
        return NULL;
    }
    char *buf = (char *)malloc((size_t)size + SKIP_ONE);
    if (!buf) {
        (void)fclose(f);
        if (out_status) {
            *out_status = CBM_READ_OOM;
        }
        return NULL;
    }
    size_t nread = fread(buf, SKIP_ONE, (size_t)size, f);
    (void)fclose(f);
    buf[nread] = '\0';
    *out_len = (int)nread;
    return buf;
}

/* ── Per-worker skip list (Stage 2 / Track B) ───────────────────────
 * Each extract worker appends read/extract/oversized skips into its OWN list
 * (no lock on the hot path); the lists are merged into the pipeline's
 * cbm_file_error_t array in the existing sequential merge loop. */
typedef struct {
    cbm_file_error_t *items;
    int count;
    int cap;
} pp_err_list_t;

/* NULL-safe heap strdup. */
static char *pp_err_dup(const char *s) {
    if (!s) {
        return NULL;
    }
    size_t n = strlen(s) + 1;
    char *d = (char *)malloc(n);
    if (d) {
        memcpy(d, s, n);
    }
    return d;
}

static void pp_err_add(pp_err_list_t *list, const char *path, const char *reason,
                       const char *phase) {
    if (!list) {
        return;
    }
    if (list->count >= list->cap) {
        int ncap = list->cap ? list->cap * 2 : 8;
        cbm_file_error_t *grown =
            (cbm_file_error_t *)realloc(list->items, (size_t)ncap * sizeof(*grown));
        if (!grown) {
            return; /* drop on OOM — never fail extraction to record a skip */
        }
        list->items = grown;
        list->cap = ncap;
    }
    list->items[list->count].path = pp_err_dup(path);
    list->items[list->count].reason = pp_err_dup(reason);
    list->items[list->count].phase = pp_err_dup(phase);
    list->count++;
}

/* Free source buffer. */
static void free_source(char *buf) {
    free(buf);
}

static const char *itoa_log(int val) {
    static CBM_TLS char bufs[PP_RING][CBM_SZ_32];
    static CBM_TLS int idx = 0;
    int i = idx;
    idx = (idx + SKIP_ONE) & PP_RING_MASK;
    snprintf(bufs[i], sizeof(bufs[i]), "%d", val);
    return bufs[i];
}

/* Append a JSON-escaped string value to buf at position *pos. */
/* Escape one character for JSON. Returns bytes written (1 or 2). */
static int json_escape_char(char *buf, size_t avail, char ch) {
    char esc = 0;
    switch (ch) {
    case '"':
        esc = '"';
        break;
    case '\\':
        esc = '\\';
        break;
    case '\n':
        esc = 'n';
        break;
    case '\r':
        esc = 'r';
        break;
    case '\t':
        esc = 't';
        break;
    default:
        if (avail >= SKIP_ONE) {
            /* Any other raw control byte (e.g. form feed) is invalid inside a
             * JSON string — degrade to a space. */
            buf[0] = ((unsigned char)ch < 0x20) ? ' ' : ch;
        }
        return SKIP_ONE;
    }
    if (avail >= PP_ESC_SPACE) {
        buf[0] = '\\';
        buf[SKIP_ONE] = esc;
    }
    return PP_ESC_SPACE;
}

/* Escaped length of a string under json_escape_char's rules: escaped
 * characters expand to 2 bytes, everything else stays 1. */
static size_t pp_json_escaped_len(const char *s) {
    size_t n = 0;
    for (; *s; s++) {
        switch (*s) {
        case '"':
        case '\\':
        case '\n':
        case '\r':
        case '\t':
            n += PP_ESC_SPACE;
            break;
        default:
            n += SKIP_ONE;
        }
    }
    return n;
}

/* Appends are ATOMIC: a field is emitted only if the WHOLE serialized form
 * fits (with PP_ESC_SPACE bytes reserved for the closing '}' + NUL). Cutting a
 * field mid-value produced unterminated strings/arrays — malformed properties
 * JSON that aborts every json_extract()-based consumer downstream (seen on the
 * Linux kernel: 50-param functions truncated at the 2 KB cap). Dropping an
 * oversized optional field whole keeps the JSON valid. Twin of
 * pass_definitions.c — keep both in sync. */
static void append_json_string(char *buf, size_t bufsize, size_t *pos, const char *key,
                               const char *val) {
    if (!val || val[0] == '\0') {
        return;
    }
    size_t required = strlen(key) + pp_json_escaped_len(val) + PP_JSON_FIELD_OVERHEAD;
    if (*pos + required + PP_ESC_SPACE > bufsize) {
        return; /* whole field would not fit — skip it atomically */
    }
    size_t p = *pos;
    int w = snprintf(buf + p, bufsize - p, ",\"%s\":\"", key);
    if (w <= 0 || (size_t)w >= bufsize - p) {
        return;
    }
    p += (size_t)w;
    for (const char *s = val; *s && p < bufsize - PP_ESC_MARGIN; s++) {
        int n = json_escape_char(buf + p, bufsize - p - PP_ESC_SPACE, *s);
        p += (size_t)n;
    }
    if (p < bufsize - SKIP_ONE) {
        buf[p++] = '"';
    }
    buf[p] = '\0';
    *pos = p;
}

/* Append a JSON array of strings: ,"key":["a","b","c"]. Atomic like
 * append_json_string: emitted only if the whole array fits. */
/* Append an already-serialized JSON value verbatim: ,"key":<json>. Atomic like
 * append_json_string. For `variants`, which extraction builds as a JSON array
 * of objects (cbm.h). Twin of pass_definitions.cpp -- keep both in sync. */
static void append_json_raw(char *buf, size_t bufsize, size_t *pos, const char *key,
                            const char *json) {
    if (!json || json[0] == '\0') {
        return;
    }
    size_t required = strlen(key) + strlen(json) + PP_JSON_FIELD_OVERHEAD;
    if (*pos + required + PP_ESC_SPACE > bufsize) {
        return; /* whole field would not fit — skip it atomically */
    }
    int w = snprintf(buf + *pos, bufsize - *pos, ",\"%s\":%s", key, json);
    if (w > 0 && (size_t)w < bufsize - *pos) {
        *pos += (size_t)w;
    }
}

static void append_json_str_array(char *buf, size_t bufsize, size_t *pos, const char *key,
                                  const char **arr) {
    if (!arr || !arr[0] || *pos >= bufsize - PP_JSON_MARGIN) {
        return;
    }
    /* ,"key":[ + per item "<escaped>" + separating commas + ] */
    size_t required = strlen(key) + PP_JSON_FIELD_OVERHEAD;
    for (int i = 0; arr[i]; i++) {
        required += pp_json_escaped_len(arr[i]) + PP_ESC_SPACE + (i > 0 ? SKIP_ONE : 0);
    }
    if (*pos + required + PP_ESC_SPACE > bufsize) {
        return; /* whole array would not fit — skip it atomically */
    }
    size_t p = *pos;
    int n = snprintf(buf + p, bufsize - p, ",\"%s\":[", key);
    if (n <= 0 || p + (size_t)n >= bufsize - PP_ESC_SPACE) {
        return;
    }
    p += (size_t)n;
    for (int i = 0; arr[i]; i++) {
        if (i > 0 && p < bufsize - SKIP_ONE) {
            buf[p++] = ',';
        }
        if (p < bufsize - SKIP_ONE) {
            buf[p++] = '"';
        }
        /* Full escaping (not just quote/backslash): items like C param types
         * sliced from multi-line declarations carry raw \n/\t bytes, which are
         * invalid inside JSON strings. */
        for (const char *s = arr[i]; *s && p < bufsize - PP_ESC_SPACE; s++) {
            p += (size_t)json_escape_char(buf + p, bufsize - p - PP_ESC_SPACE, *s);
        }
        if (p < bufsize - SKIP_ONE) {
            buf[p++] = '"';
        }
    }
    if (p < bufsize - SKIP_ONE) {
        buf[p++] = ']';
    }
    buf[p] = '\0';
    *pos = p;
}

static void build_def_props(char *buf, size_t bufsize, const CBMDefinition *def) {
    /* Complexity/loop/recursion metrics are meaningful only for Function/Method.
     * Gate the block so the millions of Macro/Field/Variable/Class/Enum nodes
     * keep a lean properties blob (lossless — those fields are always zero for
     * non-functions). Cuts RAM, gbuf-merge copy and dump volume. Mirrors
     * pass_definitions.c::build_def_props — keep both in sync. */
    const bool is_fn =
        def->label && (strcmp(def->label, "Function") == 0 || strcmp(def->label, "Method") == 0);
    int n;
    if (is_fn) {
        n = snprintf(buf, bufsize,
                     "{\"complexity\":%d,\"cognitive\":%d,\"loop_count\":%d,\"loop_depth\":%d,"
                     "\"self_recursive\":%s,\"param_count\":%d,\"max_access_depth\":%d,"
                     "\"linear_scan_in_loop\":%d,\"alloc_in_loop\":%d,\"recursion_in_loop\":%s,"
                     "\"unguarded_recursion\":%s,"
                     "\"lines\":%d,\"is_exported\":%s,\"is_test\":%s,\"is_entry_point\":%s",
                     def->complexity, def->cognitive, def->loop_count, def->loop_depth,
                     def->is_recursive ? "true" : "false", def->param_count, def->max_access_depth,
                     def->linear_scan_in_loop, def->alloc_in_loop,
                     def->recursion_in_loop ? "true" : "false",
                     def->unguarded_recursion ? "true" : "false", def->lines,
                     def->is_exported ? "true" : "false", def->is_test ? "true" : "false",
                     def->is_entry_point ? "true" : "false");
    } else {
        n = snprintf(buf, bufsize,
                     "{\"complexity\":%d,\"lines\":%d,\"is_exported\":%s,\"is_test\":%s,"
                     "\"is_entry_point\":%s",
                     def->complexity, def->lines, def->is_exported ? "true" : "false",
                     def->is_test ? "true" : "false", def->is_entry_point ? "true" : "false");
    }
    if (n <= 0 || (size_t)n >= bufsize) {
        /* Never leave an empty blob: json_valid('') is 0, so "" is as malformed
         * as a truncated object to every json_extract() consumer. */
        snprintf(buf, bufsize, "%s", CBM_JSON_EMPTY_OBJECT);
        return;
    }
    size_t pos = (size_t)n;
    append_json_string(buf, bufsize, &pos, "declaration_key", def->declaration_key);
    append_json_string(buf, bufsize, &pos, "docstring", def->docstring);
    /* The buffer is sized for every field below (pp_props_buf), so none can be
     * squeezed out. */
    append_json_raw(buf, bufsize, &pos, "variants", def->variants);
    /* A generated member's mark (cbm.h CBM_PROP_GENERATED). Early, so it can
     * never be squeezed out: the incremental registry seed reads it back. */
    append_json_string(buf, bufsize, &pos, CBM_PROP_GENERATED, def->generated);
    append_json_string(buf, bufsize, &pos, CBM_PROP_UNCERTAIN, def->uncertain);
    /* A Retrofit client request (upstream a031122a); the route pass turns it
     * into an HTTP_CALLS edge. Early for the same reason. */
    append_json_string(buf, bufsize, &pos, "client_route_path", def->client_route_path);
    /* A .proto service's full name; the route pass reads it. */
    append_json_string(buf, bufsize, &pos, CBM_PROP_GRPC_SERVICE, def->grpc_service);
    append_json_string(buf, bufsize, &pos, "signature", def->signature);
    append_json_string(buf, bufsize, &pos, "return_type", def->return_type);
    append_json_string(buf, bufsize, &pos, "parent_class", def->parent_class);
    append_json_str_array(buf, bufsize, &pos, "decorators", def->decorators);
    append_json_str_array(buf, bufsize, &pos, "base_classes", def->base_classes);
    append_json_str_array(buf, bufsize, &pos, "param_names", def->param_names);
    append_json_str_array(buf, bufsize, &pos, "param_types", def->param_types);
    append_json_string(buf, bufsize, &pos, "route_path", def->route_path);
    append_json_string(buf, bufsize, &pos, "route_method", def->route_method);

    /* MinHash fingerprint — append if present and buffer has room.
     * Hex-encoded K=64 uint32 = 512 chars + key/quotes ≈ 520 chars. */
    if (def->fingerprint && def->fingerprint_k > 0 &&
        pos + CBM_MINHASH_HEX_LEN + CBM_MINHASH_JSON_OVERHEAD < bufsize) {
        char fp_hex[CBM_MINHASH_HEX_BUF];
        cbm_minhash_to_hex((const cbm_minhash_t *)def->fingerprint, fp_hex, sizeof(fp_hex));
        append_json_string(buf, bufsize, &pos, "fp", fp_hex);
    }

    /* AST structural profile — append if present and buffer has room. */
    if (def->structural_profile && pos + CBM_AST_PROFILE_BUF < bufsize) {
        append_json_string(buf, bufsize, &pos, "sp", def->structural_profile);
    }

    /* Body tokens — raw identifiers from function body AST for semantic search. */
    if (def->body_tokens && pos + CBM_SZ_512 < bufsize) {
        append_json_string(buf, bufsize, &pos, "bt", def->body_tokens);
    }

    if (pos < bufsize - SKIP_ONE) {
        buf[pos] = '}';
        buf[pos + SKIP_ONE] = '\0';
    }
}

/* Build import map from graph buffer IMPORTS edges (read-only access to gbuf).
 * Without include_type_only it is the CALLS map: a local name only an
 * annotation-only import binds (Python `if TYPE_CHECKING:`, #1277) is left
 * out. With it, the LSP map, which resolves annotations through such names.
 * The sequential twins are pass_calls.cpp build_import_map (CALLS) and
 * pass_lsp_cross.cpp cbm_pxc_build_import_map (LSP). */
static int build_import_map(const cbm_gbuf_t *gbuf, const char *project_name, const char *rel_path,
                            CBMLanguage lang, CBMFileResult *result, bool include_type_only,
                            const char ***out_keys, const char ***out_vals, int *out_count) {
    *out_keys = NULL;
    *out_vals = NULL;
    *out_count = 0;

    if (cbm_import_names_declaration(lang)) {
        return cbm_pxc_build_import_map(gbuf, project_name, rel_path, lang, &result->imports,
                                        include_type_only ? &result->arena : NULL, out_keys,
                                        out_vals, out_count);
    }

    char *file_qn = cbm_pipeline_fqn_compute(project_name, rel_path, "__file__");
    const cbm_gbuf_node_t *file_node = cbm_gbuf_find_by_qn(gbuf, file_qn);
    free(file_qn);
    if (!file_node) {
        return 0;
    }

    const cbm_gbuf_edge_t **edges = NULL;
    int edge_count = 0;
    int rc =
        cbm_gbuf_find_edges_by_source_type(gbuf, file_node->id, "IMPORTS", &edges, &edge_count);
    if (rc != 0 || edge_count == 0) {
        return 0;
    }

    const char **keys = (const char **)calloc(edge_count, sizeof(const char *));
    const char **vals = (const char **)calloc(edge_count, sizeof(const char *));
    int count = 0;

    for (int i = 0; i < edge_count; i++) {
        const cbm_gbuf_edge_t *e = edges[i];
        const cbm_gbuf_node_t *target = cbm_gbuf_find_by_id(gbuf, e->target_id);
        if (!target || !e->properties_json) {
            continue;
        }
        const char *start = strstr(e->properties_json, "\"local_name\":\"");
        if (start) {
            start += strlen("\"local_name\":\"");
            const char *end = strchr(start, '"');
            if (end && end > start) {
                bool stand_in = strstr(e->properties_json, CBM_IMPORT_PROP_STAND_IN) != NULL;
                char *key =
                    stand_in ? strdup(CBM_IMPORT_KEY_STAND_IN) : cbm_strndup(start, end - start);
                if (key && !stand_in && !include_type_only &&
                    !cbm_imports_local_binds_runtime_name(result ? &result->imports : NULL, key)) {
                    free(key); /* annotation-only import (#1277): no CALLS binding */
                    key = NULL;
                }
                if (key) {
                    keys[count] = key;
                    vals[count] = target->qualified_name;
                    count++;
                }
            }
        }
    }

    *out_keys = keys;
    *out_vals = vals;
    *out_count = count;
    return 0;
}

static void free_import_map(const char **keys, const char **vals, int count) {
    if (keys) {
        for (int i = 0; i < count; i++) {
            free((void *)keys[i]);
        }
        free((void *)keys);
    }
    if (vals) {
        free((void *)vals);
    }
}

/* True for languages whose module QN derives from the CONTAINING DIRECTORY
 * (Java/Go package). MUST match cbm_lang_module_is_dir() (internal/cbm/helpers.c)
 * and pxc_module_is_dir() (pass_lsp_cross.c) so same-module callee resolution
 * keys against the directory-based def-node QNs in the registry. */
static bool pp_module_is_dir(CBMLanguage lang) {
    return lang == CBM_LANG_JAVA || lang == CBM_LANG_GO;
}

static bool is_checked_exception(const char *name) {
    if (!name) {
        return false;
    }
    if (strstr(name, "Error") || strstr(name, "Panic") || strstr(name, "error") ||
        strstr(name, "panic")) {
        return false;
    }
    return true;
}

static const char *resolve_as_class(const cbm_registry_t *reg, const char *name,
                                    const char *module_qn, const char **imp_keys,
                                    const char **imp_vals, int imp_count, CBMLanguage lang,
                                    const char *class_qn) {
    cbm_resolution_t res = cbm_registry_resolve_base_lang(reg, name, module_qn, imp_keys, imp_vals,
                                                          imp_count, lang, class_qn);
    if (!res.qualified_name || res.qualified_name[0] == '\0') {
        return NULL;
    }
    /* Accept any type-like container (Class/Struct/Interface/Enum/Type/Trait):
     * base classes, Rust `impl Trait for S` struct receivers, and Go struct
     * embedding all resolve through here. Struct included so the struct receiver
     * of an IMPLEMENTS edge is not dropped. */
    const char *label = cbm_registry_label_of(reg, res.qualified_name);
    if (!cbm_label_is_type_like(label)) {
        return NULL;
    }
    return res.qualified_name;
}

static void extract_decorator_func(const char *dec, char *out, size_t outsz) {
    out[0] = '\0';
    if (!dec) {
        return;
    }
    const char *start = dec;
    if (*start == '@') {
        start++;
    }
    const char *paren = strchr(start, '(');
    size_t len = paren ? (size_t)(paren - start) : strlen(start);
    if (len == 0 || len >= outsz) {
        return;
    }
    memcpy(out, start, len);
    out[len] = '\0';
}

/* ── File sort for tail-latency reduction ────────────────────────── */

typedef struct {
    int idx;
    int64_t size;
} file_sort_entry_t;

static bool file_size_greater(const file_sort_entry_t &a, const file_sort_entry_t &b) {
    return a.size > b.size; /* descending by size */
}

/* ── Phase 3A: Parallel Extract ──────────────────────────────────── */

#define CBM_CACHE_LINE CBM_SZ_128

typedef struct __attribute__((aligned(CBM_CACHE_LINE))) {
    cbm_gbuf_t *local_gbuf;
    int nodes_created;
    int errors;
    char _pad[CBM_CACHE_LINE - sizeof(cbm_gbuf_t *) - (PP_ESC_SPACE * sizeof(int))];
} extract_worker_state_t;

typedef struct {
    const cbm_file_info_t *files;
    file_sort_entry_t *sorted;
    int file_count;
    const char *project_name;
    const char *repo_path;

    extract_worker_state_t *workers;
    int max_workers;
    std::atomic<int> next_worker_id;

    CBMFileResult **result_cache;
    char *source_sha256; /* file_count contiguous 65-byte digest buffers */
    cbm::ResultStore *result_store;
    std::atomic<int64_t> *shared_ids;
    std::atomic<int> *cancelled;
    std::atomic<int> next_file_idx;

    cbm_pkg_entries_t *pkg_entries; /* per-worker manifest arrays (separate allocation) */

    const cbm_cc_index_t *cc_index;     /* compile_commands flags (C/C++), borrowed */
    const cbm_stem_marks_t *stem_marks; /* Module QN marks (borrowed; may be NULL) */

    bool retain_sources;                 /* copy source into result->arena for cross-file LSP */
    size_t retain_total_budget_bytes;    /* project-wide retention cap (peak-RSS bound) */
    size_t retain_per_file_max_bytes;    /* per-file retention cap */
    std::atomic<int64_t> retained_bytes; /* total source bytes copied into result arenas */
    std::atomic<int> retain_cap_warned;  /* WARN index.retain_capped emitted once per run */

    /* Per-worker skip lists (separate allocation, indexed by worker_id — no hot-
     * path lock). Merged into the pipeline in the sequential merge loop. */
    pp_err_list_t *err_lists;
    std::atomic<int> oversized_warned; /* throttle for the index.file_oversized WARN */

    /* Back-pressure futility latch: set when a full collect+nap cycle ended
     * still over budget — the resident floor (graph + retained sources), not
     * in-flight transients, holds the memory, so napping cannot reclaim it.
     * While set, pulls skip the nap (the designed soft overshoot); the cheap
     * over-budget probe re-arms the gate once RSS drains under budget. */
    std::atomic<int> bp_futile;
    /* Superlinearity probe — see foundation/profile.h. Ticked on each file claim. */
    cbm_scale_probe_t scale;
} extract_ctx_t;

/* Cap on the number of index.file_oversized WARN lines (the full list still goes
 * to the response/logfile — this only throttles the stderr noise). */
enum { PP_OVERSIZED_WARN_MAX = 32 };

/* Upper bound of build_def_props' fixed prefix: the Function/Method metrics
 * literal (about 330 B) with nine ints and five true/false strings at their
 * widest stays under 600 B. */
enum { PP_PROPS_PREFIX_MAX = CBM_SZ_1K };

/* Serialized size of one optional field as append_json_string emits it
 * (0 when the field is absent). */
static size_t pp_str_field_len(const char *key, const char *val) {
    return val && val[0] ? strlen(key) + pp_json_escaped_len(val) + PP_JSON_FIELD_OVERHEAD : 0;
}

/* Serialized size of a string array as append_json_str_array emits it. */
static size_t pp_arr_field_len(const char *key, const char **arr) {
    if (!arr || !arr[0]) {
        return 0;
    }
    size_t n = strlen(key) + PP_JSON_FIELD_OVERHEAD;
    for (int i = 0; arr[i]; i++) {
        n += pp_json_escaped_len(arr[i]) + PP_ESC_SPACE + (i > 0 ? SKIP_ONE : 0);
    }
    return n;
}

/* A def's properties buffer, sized so EVERY field build_def_props appends fits
 * (upstream 5992ea61): the fixed metrics prefix plus each optional field's
 * whole serialized form. A field that does not fit is dropped whole, so a
 * buffer sized for only the docstring and variants let a long signature,
 * decorator list or parameter list squeeze out the MinHash fingerprint ("fp"),
 * structural profile ("sp") and body tokens ("bt") behind them: no SIMILAR_TO
 * edge and fewer SEMANTICALLY_RELATED edges for exactly the widest
 * definitions. fp/sp/bt are appended behind their own room checks, so both the
 * check's reserve and the field are counted. Returns `stack` when everything
 * fits it, or when the larger buffer cannot be allocated. Twin of pass_definitions.cpp --
 * keep both in sync. */
static char *pp_props_buf(const CBMDefinition *def, char *stack, size_t *size) {
    size_t need = PP_PROPS_PREFIX_MAX + pp_str_field_len("declaration_key", def->declaration_key) +
                  pp_str_field_len("docstring", def->docstring);
    if (def->variants && def->variants[0]) {
        need += strlen("variants") + strlen(def->variants) + PP_JSON_FIELD_OVERHEAD;
    }
    need += pp_str_field_len(CBM_PROP_GENERATED, def->generated) +
            pp_str_field_len(CBM_PROP_UNCERTAIN, def->uncertain) +
            pp_str_field_len("client_route_path", def->client_route_path) +
            pp_str_field_len(CBM_PROP_GRPC_SERVICE, def->grpc_service);
    need += pp_str_field_len("signature", def->signature) +
            pp_str_field_len("return_type", def->return_type) +
            pp_str_field_len("parent_class", def->parent_class) +
            pp_arr_field_len("decorators", def->decorators) +
            pp_arr_field_len("base_classes", def->base_classes) +
            pp_arr_field_len("param_names", def->param_names) +
            pp_arr_field_len("param_types", def->param_types) +
            pp_str_field_len("route_path", def->route_path) +
            pp_str_field_len("route_method", def->route_method);
    if (def->fingerprint && def->fingerprint_k > 0) {
        need += CBM_MINHASH_HEX_LEN + CBM_MINHASH_JSON_OVERHEAD + SKIP_ONE;
    }
    if (def->structural_profile) {
        need += CBM_AST_PROFILE_BUF + pp_str_field_len("sp", def->structural_profile) + SKIP_ONE;
    }
    if (def->body_tokens) {
        need += CBM_SZ_512 + pp_str_field_len("bt", def->body_tokens) + SKIP_ONE;
    }
    need += PP_ESC_SPACE; /* the closing '}' + NUL */
    if (need <= *size) {
        return stack;
    }
    char *buf = (char *)malloc(need);
    if (!buf) {
        return stack;
    }
    *size = need;
    return buf;
}

/* Insert one definition node (and its route if present) into the local gbuf. */
static void insert_def_into_gbuf(extract_worker_state_t *ws, const cbm_stem_marks_t *marks,
                                 const cbm_file_info_t *fi, CBMDefinition *def) {
    /* 4K, not 2K: a function with fp/sp/bt is sized past 2K by *_props_buf
     * (the room reserves alone are ~1.3K), and the common case should stay
     * allocation-free. */
    char stack[CBM_SZ_4K];
    size_t props_size = sizeof(stack);
    char *props = pp_props_buf(def, stack, &props_size);
    build_def_props(props, props_size, def);
    const char *rel = def->file_path ? def->file_path : fi->rel_path;
    char marked[CBM_SZ_4K];
    const char *qn = def->label && strcmp(def->label, "Module") == 0
                         ? cbm_stem_marks_module_qn(marks, def->qualified_name, rel, fi->language,
                                                    marked, sizeof(marked))
                         : def->qualified_name;
    int64_t func_id =
        cbm_gbuf_upsert_node(ws->local_gbuf, def->label ? def->label : "Function", def->name, qn,
                             rel, (int)def->start_line, (int)def->end_line, props);
    if (props != stack) {
        free(props);
    }
    ws->nodes_created++;
    /* A Retrofit client request: HTTP_CALLS, never a served Route. Twin of
     * pass_definitions.cpp process_def. */
    if (func_id > 0 && def->client_route_path) {
        cbm_pipeline_emit_client_route_call(ws->local_gbuf, func_id, def->client_route_path,
                                            def->route_method);
    }
    /* Per definition, like pass_definitions.cpp: overloads sharing this QN each
     * keep their own route (the merged node properties hold only one). */
    cbm_pipeline_emit_def_route(ws->local_gbuf, func_id, def, fi->rel_path);
}

static void log_extract_fail(int pos, uint64_t ms, const char *path) {
    if (pos < PP_LOG_THRESH) {
        cbm_log_warn("parallel.extract.file.fail", "pos", itoa_log(pos), "elapsed_ms",
                     itoa_log((int)ms), "path", path);
    }
}

static void log_extract_done(int pos, uint64_t ms, int defs, const char *path) {
    if (pos < PP_LOG_THRESH || ms > PP_TIMER_THRESH) {
        cbm_log_info("parallel.extract.file.done", "pos", itoa_log(pos), "elapsed_ms",
                     itoa_log((int)ms), "defs", itoa_log(defs), "path", path);
    }
}

static void extract_worker(int worker_id, void *ctx_ptr) {
    extract_ctx_t *ec = (extract_ctx_t *)ctx_ptr;
    extract_worker_state_t *ws = &ec->workers[worker_id];

    /* Lazy gbuf creation */
    if (!ws->local_gbuf) {
        /* Worker buffer: append + merge only. It is never queried by id,
         * label, name or edge type here (the only find_by_id /
         * find_edges_by_source_type caller, build_import_map, reads
         * rc->main_gbuf), so it builds none of those indexes. */
        ws->local_gbuf = cbm_gbuf_new_worker(ec->project_name, ec->repo_path, ec->shared_ids);
    }

    /* Pull files from shared atomic counter */
    while (SKIP_ONE) {
        int sort_pos =
            atomic_fetch_add_explicit(&ec->next_file_idx, SKIP_ONE, memory_order_relaxed);
        if (sort_pos >= ec->file_count) {
            break;
        }
        cbm_scale_tick(&ec->scale, sort_pos);
        if (atomic_load_explicit(ec->cancelled, memory_order_relaxed)) {
            break;
        }

        /* Memory back-pressure (large repos): if the process is over its RSS
         * budget, reclaim this thread's freed pages and nap so peer workers can
         * finish their current file and return memory before this worker adds
         * another parse working set. Caps the concurrent extraction transient
         * near the budget instead of letting all workers parse their biggest
         * files at once. Self-disabling when the budget is unset (tests) or RSS
         * is under budget; bounded spins avoid deadlock when the resident graph
         * is itself near budget (then proceed with a soft overshoot).
         *
         * Futility latch: when a FULL nap cycle ends still over budget, the
         * resident floor — not transients — holds the memory; napping again on
         * the next pull cannot reclaim it and only idles workers (linux kernel:
         * one full cycle per pull ≈ 390 s at 79% avg CPU). Latch bp_futile and
         * proceed with the soft overshoot; the over-budget probe below re-arms
         * the gate as soon as RSS drains under budget. */
        if (cbm_mem_budget() > 0) {
            bool over = cbm_mem_over_budget();
            bool futile = atomic_load_explicit(&ec->bp_futile, memory_order_relaxed) != 0;
            if (over && !futile) {
                cbm_mem_collect();
                atomic_fetch_add_explicit(&g_bp_nap_cycles, 1L, memory_order_relaxed);
                int bp = 0;
                for (; bp < PP_BACKPRESSURE_MAX_SPINS && cbm_mem_over_budget() &&
                       !atomic_load_explicit(ec->cancelled, memory_order_relaxed);
                     bp++) {
                    struct timespec nap = {0, PP_BACKPRESSURE_NAP_NS};
                    cbm_nanosleep(&nap, NULL);
                }
                if (bp == PP_BACKPRESSURE_MAX_SPINS && cbm_mem_over_budget()) {
                    /* Log only the 0→1 transition: all workers race into the
                     * gate before anyone latches, so a plain store would WARN
                     * once per worker (12 lines per latch event). */
                    if (atomic_exchange_explicit(&ec->bp_futile, 1, memory_order_relaxed) == 0) {
                        cbm_log_warn("mem.backpressure.futile", "action", "soft_overshoot");
                    }
                }
            } else if (!over && futile) {
                atomic_store_explicit(&ec->bp_futile, 0, memory_order_relaxed);
            }
        }

        int file_idx = ec->sorted[sort_pos].idx;
        const cbm_file_info_t *fi = &ec->files[file_idx];
        pp_err_list_t *errs = ec->err_lists ? &ec->err_lists[worker_id] : NULL;

        /* Crash-quarantine skip (Stage 3c): a file the supervisor pinned as a
         * crasher must never be extracted again. Record it as a phase="crash"
         * skip in this worker's list (merged into the pipeline's file-error list
         * later, surfacing in skipped[]) and move on — the good files still
         * index and status stays "indexed". No-op unless the supervisor set
         * CBM_INDEX_QUARANTINE_FILE. Covers the parallel path; the supervisor's
         * single-threaded recovery run instead takes the sequential path
         * (pass_definitions.c), and cbm_extract_file's hard guard backstops both. */
        if (cbm_index_is_quarantined(fi->rel_path)) {
            const char *phase = cbm_index_quarantine_phase(fi->rel_path);
            if (!phase) {
                phase = "crash";
            }
            const char *reason = (strcmp(phase, "hang") == 0)    ? "quarantined after hang"
                                 : (strcmp(phase, "error") == 0) ? "quarantined after error"
                                                                 : "quarantined after crash";
            pp_err_add(errs, fi->rel_path, reason, phase);
            ws->errors++;
            continue;
        }

        /* Read + extract */
        int source_len = 0;
        long file_size = 0;
        cbm_read_status_t rst = CBM_READ_OK;
        char *source = read_file(fi->path, &source_len, &file_size, &rst);
        if (!source) {
            ws->errors++;
            if (rst == CBM_READ_OVERSIZED) {
                /* Never a silent drop: record the oversized skip + a throttled
                 * WARN so the file surfaces in the response/logfile. */
                long cap = cbm_max_file_bytes();
                char reason[96];
                snprintf(reason, sizeof(reason), "oversized (%lld MB > %lld MB)",
                         (long long)(file_size / (CBM_SZ_1K * CBM_SZ_1K)),
                         (long long)(cap / (CBM_SZ_1K * CBM_SZ_1K)));
                pp_err_add(errs, fi->rel_path, reason, "oversized");
                if (atomic_fetch_add_explicit(&ec->oversized_warned, 1, memory_order_relaxed) <
                    PP_OVERSIZED_WARN_MAX) {
                    cbm_log_warn("index.file_oversized", "path", fi->rel_path, "size_mb",
                                 itoa_log((int)(file_size / (CBM_SZ_1K * CBM_SZ_1K))), "cap_mb",
                                 itoa_log((int)(cap / (CBM_SZ_1K * CBM_SZ_1K))));
                }
            } else if (rst == CBM_READ_OPEN_FAIL || rst == CBM_READ_OOM) {
                pp_err_add(errs, fi->rel_path, "read failed", "read");
            }
            /* CBM_READ_EMPTY: benign 0-byte file — not reported. */
            continue;
        }

        /* Per-file start log: shows which file each worker is processing.
         * Critical for diagnosing stuck workers on large vendored files. */
        if (sort_pos < PP_LOG_THRESH) { /* first 2 rounds of workers = most interesting */
            cbm_log_info("parallel.extract.file.start", "pos", itoa_log(sort_pos), "size_kb",
                         itoa_log(source_len / CBM_SZ_1K), "path", fi->rel_path);
        }

        uint64_t file_t0 = extract_now_ns();

        const CBMExtractOptions extract_options = {
            .defer_cpp_operators = true, .deduplicate_usages = true, .repo_root = ec->repo_path};
        CBMFileResult *result = cbm_extract_file_with_options(
            source, source_len, fi->language, ec->project_name, fi->rel_path, CBM_EXTRACT_BUDGET,
            cbm_cc_index_defines(ec->cc_index, fi->rel_path),
            cbm_cc_index_includes(ec->cc_index, fi->rel_path), &extract_options);

        if (result && ec->source_sha256) {
            cbm_sha256_hex(source, (size_t)source_len,
                           ec->source_sha256 + (size_t)file_idx * (CBM_SHA256_HEX_LEN + 1));
        }

        uint64_t file_elapsed_ms = (extract_now_ns() - file_t0) / PP_USEC_PER_MS;

        if (!result) {
            log_extract_fail(sort_pos, file_elapsed_ms, fi->rel_path);
            free_source(source);
            ws->errors++;
            continue;
        }
        log_extract_done(sort_pos, file_elapsed_ms, result->defs.count, fi->rel_path);

        /* Consume the previously-ignored has_error flag: a parse timeout / parse
         * failure / unsupported-grammar result carries no defs but must still be
         * reported (phase "extract", reason = the extractor's message). The empty
         * result flows through unchanged below (the defs loop is a no-op). */
        if (result->has_error) {
            pp_err_add(errs, fi->rel_path, result->error_msg ? result->error_msg : "extract failed",
                       "extract");
            ws->errors++;
        } else if (result->parse_incomplete) {
            /* Best-effort parse-coverage signal (#963): the file WAS indexed,
             * but its tree contains ERROR/MISSING regions whose constructs are
             * silently absent from the graph. Not a skip — recorded under the
             * distinct "parse_partial" phase (reason = the line-range list) so
             * the MCP layer reports it separately from skipped[]; "parse_unusable"
             * when one range covers nearly the whole file (see cbm.h). */
            pp_err_add(errs, fi->rel_path, result->error_ranges ? result->error_ranges : "unknown",
                       result->parse_unusable ? "parse_unusable" : "parse_partial");
        }
        {
            char walk_reason[CBM_SZ_64];
            const char *walk_phase =
                cbm_walk_coverage_entry(result, walk_reason, sizeof(walk_reason));
            if (walk_phase) {
                pp_err_add(errs, fi->rel_path, walk_reason, walk_phase);
            }
        }

        /* Create definition nodes in local gbuf */
        for (int d = 0; d < result->defs.count; d++) {
            CBMDefinition *def = &result->defs.items[d];
            if (def->qualified_name && def->name) {
                insert_def_into_gbuf(ws, ec->stem_marks, fi, def);
            }
        }

        /* Free TSTree immediately — arena strings survive for registry+resolve.
         * This makes slab reset safe: tree-sitter's internal nodes (in slab)
         * are released before the slab is bulk-reclaimed. */
        cbm_free_tree(result);

        /* Detect and parse manifest files for package map */
        {
            const char *bn = strrchr(fi->rel_path, '/');
            cbm_pkgmap_try_parse(bn ? bn + SKIP_ONE : fi->rel_path, fi->rel_path, source,
                                 source_len, &ec->pkg_entries[worker_id]);
        }

        /* Retain source bytes in result->arena so the fused cross-file LSP
         * step in resolve_worker can re-parse without re-reading from disk.
         * Bounded per-file (retain_per_file_max_bytes) and by a project-wide
         * budget (retain_total_budget_bytes) to bound peak RSS — see the
         * retention-cap comment at the top of this file. A file DROPPED here
         * is NOT lost to cross-file resolution: resolve_worker re-reads it on
         * demand (bounded, freed immediately). WARN once per run so the
         * operator knows retention was capped (index.retain_capped). */
        if (ec->retain_sources && source_len > 0) {
            bool dropped = false;
            if ((size_t)source_len > ec->retain_per_file_max_bytes) {
                dropped = true; /* over the per-file cap */
            } else {
                int64_t prior = atomic_fetch_add_explicit(&ec->retained_bytes, (int64_t)source_len,
                                                          memory_order_relaxed);
                if ((size_t)(prior + (int64_t)source_len) <= ec->retain_total_budget_bytes) {
                    char *copy = (char *)cbm_arena_alloc(&result->arena, (size_t)source_len + 1);
                    if (copy) {
                        memcpy(copy, source, (size_t)source_len);
                        copy[source_len] = '\0';
                        result->source = copy;
                        result->source_len = source_len;
                    } else {
                        /* Arena OOM — not a cap drop; re-read still covers
                         * cross-file resolution, so don't emit the WARN. */
                        atomic_fetch_sub_explicit(&ec->retained_bytes, (int64_t)source_len,
                                                  memory_order_relaxed);
                    }
                } else {
                    atomic_fetch_sub_explicit(&ec->retained_bytes, (int64_t)source_len,
                                              memory_order_relaxed);
                    dropped = true; /* project-wide budget exhausted */
                }
            }
            if (dropped &&
                atomic_exchange_explicit(&ec->retain_cap_warned, 1, memory_order_relaxed) == 0) {
                cbm_log_warn("index.retain_capped", "path", fi->rel_path ? fi->rel_path : "?",
                             "bytes", itoa_log((int)source_len));
            }
        }

        /* Free source buffer — extraction captured everything needed,
         * and the retention copy (if any) lives in result->arena. */
        free_source(source);

        /* Cache result (arena + extracted data, no tree) for Phase 3B and Phase 4 */
        if (ec->result_store) {
            std::string error;
            auto *summary = cbm::make_registry_summary(*result, 256ULL * 1024 * 1024, error);
            if (!summary || !ec->result_store->put(file_idx, *result, error)) {
                cbm_free_result(summary);
                cbm_free_result(result);
                cbm_log_error("result_store.publish_failed", "path", fi->rel_path, "reason",
                              error.c_str());
                atomic_store(ec->cancelled, 1);
                cbm_destroy_thread_parser();
                cbm_slab_reclaim();
                cbm_mem_collect();
                break;
            }
            cbm_free_result(result);
            result = summary;
        }
        ec->result_cache[file_idx] = result;

        /* Progress logging: log every 10 files (atomic read, no contention) */
        if ((sort_pos + SKIP_ONE) % PP_LOG_INTERVAL == 0 || sort_pos + SKIP_ONE == ec->file_count) {
            cbm_log_info("parallel.extract.progress", "done", itoa_log(sort_pos + SKIP_ONE),
                         "total", itoa_log(ec->file_count));
        }

        /* Reclaim all slab + tier2 memory between files.
         *
         * After cbm_free_tree(result), all tree nodes are on free lists.
         * We then destroy the parser (frees its internal allocations too),
         * leaving ZERO live slab/tier2 pointers. At that point, we can
         * safely munmap/free every page, bounding peak memory per-file
         * instead of accumulating across all 644 files.
         *
         * get_thread_parser() in cbm_extract_file will create a fresh
         * parser for the next file — cost is microseconds vs seconds
         * for parsing. This prevents unbounded memory accumulation and works
         * identically on macOS, Linux, and Windows. */
        cbm_destroy_thread_parser();
        cbm_slab_reclaim();
        cbm_mem_collect();
    }

    /* Final cleanup (parser already destroyed in loop, just slab state) */
    cbm_slab_destroy_thread();
    cbm_kind_in_set_free_cache(); /* free this worker thread's node-type bitset cache */
}

static void merge_pkg_entries(cbm_pipeline_ctx_t *ctx, cbm_pkg_entries_t *pkg_entries,
                              int worker_count) {
    if (!pkg_entries) {
        return;
    }
    /* Supplement with a repo-wide filesystem walk so manifests filtered
     * by the main discoverer (package.json, composer.json — in
     * IGNORED_JSON_FILES) still feed pkgmap. Append into worker 0's
     * array so the existing merge below sees them. */
    cbm_pkgmap_scan_repo(ctx->repo_path, &pkg_entries[0], ctx->excluded_dirs, ctx->excluded_count);
    cbm_pipeline_set_pkgmap(cbm_pkgmap_build(pkg_entries, worker_count, ctx->project_name));
    for (int i = 0; i < worker_count; i++) {
        cbm_pkg_entries_free(&pkg_entries[i]);
    }
    free(pkg_entries);
}

static void log_extract_mem_stats(int worker_count) {
    if (cbm_mem_budget() > 0) {
        size_t mb = (size_t)CBM_SZ_1K * CBM_SZ_1K;
        cbm_log_info("parallel.extract.mem", "rss_mb", itoa_log((int)(cbm_mem_rss() / mb)),
                     "peak_mb", itoa_log((int)(cbm_mem_peak_rss() / mb)), "budget_mb",
                     itoa_log((int)(cbm_mem_budget() / mb)), "per_worker_mb",
                     itoa_log((int)(cbm_mem_worker_budget(worker_count) / mb)));
    }
}

int cbm_parallel_extract_ex(cbm_pipeline_ctx_t *ctx, const cbm_file_info_t *files, int file_count,
                            CBMFileResult **result_cache, std::atomic<int64_t> *shared_ids,
                            int worker_count, const cbm_parallel_extract_opts_t *opts) {
    cbm_parallel_extract_opts_t resolved_opts = cbm_parallel_extract_resolve_opts(opts);

    if (file_count == 0) {
        return 0;
    }

    cbm_log_info("parallel.extract.start", "files", itoa_log(file_count), "workers",
                 itoa_log(worker_count));
    {
        size_t mb = (size_t)CBM_SZ_1K * CBM_SZ_1K;
        cbm_log_info("parallel.extract.retention", "retain_sources",
                     resolved_opts.retain_sources ? "true" : "false", "total_mb",
                     itoa_log((int)(resolved_opts.retain_total_budget_bytes / mb)), "per_file_mb",
                     itoa_log((int)(resolved_opts.retain_per_file_max_bytes / mb)));
    }

    /* Log per-worker memory budget */
    if (cbm_mem_budget() > 0) {
        size_t worker_budget = cbm_mem_worker_budget(worker_count);
        cbm_log_info("parallel.mem.budget", "total_mb",
                     itoa_log((int)(cbm_mem_budget() / ((size_t)CBM_SZ_1K * CBM_SZ_1K))),
                     "per_worker_mb",
                     itoa_log((int)(worker_budget / ((size_t)CBM_SZ_1K * CBM_SZ_1K))));
    }

    /* Sub-phase: Ensure extraction library is initialized */
    CBM_PROF_START(t_init);
    cbm_init();

    /* Slab allocator for tree-sitter (thread-safe via TLS). Destroy any
     * parser this thread still holds BEFORE switching the global ts
     * allocator: a parser created in the mimalloc epoch (sequential run,
     * watcher tick) must be freed by the allocator that created it, or its
     * teardown after the switch routes mi pointers into plain free()
     * (#773). */
    cbm_destroy_thread_parser();
    cbm_slab_install();
    CBM_PROF_END("parallel_extract", "1_init_libs", t_init);

    /* Sub-phase: Sort files by descending size for tail-latency reduction */
    CBM_PROF_START(t_sort);
    file_sort_entry_t *sorted =
        (file_sort_entry_t *)malloc((size_t)file_count * sizeof(file_sort_entry_t));
    if (!sorted) {
        return CBM_NOT_FOUND;
    }
    for (int i = 0; i < file_count; i++) {
        sorted[i].idx = i;
        sorted[i].size = files[i].size;
    }
    std::sort(sorted, sorted + file_count, file_size_greater);
    CBM_PROF_END_N("parallel_extract", "2_sort_files", t_sort, file_count);

    /* Allocate per-worker state (cache-line aligned via posix_memalign) */
    extract_worker_state_t *workers = NULL;
    if (cbm_aligned_alloc((void **)&workers, CBM_CACHE_LINE,
                          (size_t)worker_count * sizeof(extract_worker_state_t)) != 0) {
        free(sorted);
        return CBM_NOT_FOUND;
    }
    memset(workers, 0, (size_t)worker_count * sizeof(extract_worker_state_t));

    /* Per-worker manifest entry arrays (separate from cache-line-aligned worker state) */
    cbm_pkg_entries_t *pkg_entries =
        (cbm_pkg_entries_t *)calloc((size_t)worker_count, sizeof(cbm_pkg_entries_t));
    if (!pkg_entries) {
        cbm_aligned_free(workers);
        free(sorted);
        return CBM_NOT_FOUND;
    }

    /* Per-worker skip lists (separate allocation; merged into the pipeline in the
     * sequential merge loop below). */
    pp_err_list_t *err_lists = (pp_err_list_t *)calloc((size_t)worker_count, sizeof(pp_err_list_t));

    extract_ctx_t ec = {
        .files = files,
        .sorted = sorted,
        .file_count = file_count,
        .project_name = ctx->project_name,
        .repo_path = ctx->repo_path,
        .workers = workers,
        .max_workers = worker_count,
        .result_cache = result_cache,
        .source_sha256 = ctx->source_sha256,
        .result_store = static_cast<cbm::ResultStore *>(ctx->result_store),
        .shared_ids = shared_ids,
        .cancelled = ctx->cancelled,
        .pkg_entries = pkg_entries,
        .cc_index = ctx->cc_index,
        .stem_marks = ctx->stem_marks,
        .retain_sources = resolved_opts.retain_sources,
        .retain_total_budget_bytes = resolved_opts.retain_total_budget_bytes,
        .retain_per_file_max_bytes = resolved_opts.retain_per_file_max_bytes,
        .err_lists = err_lists,
    };
    atomic_init(&ec.next_worker_id, 0);
    atomic_init(&ec.next_file_idx, 0);
    atomic_init(&ec.retained_bytes, 0);
    atomic_init(&ec.retain_cap_warned, 0);
    atomic_init(&ec.oversized_warned, 0);
    atomic_init(&ec.bp_futile, 0);
    cbm_scale_begin(&ec.scale, "parallel_extract", (long)file_count);

    /* Sub-phase: Dispatch workers (parse + extract per file, PARALLEL) */
    CBM_PROF_START(t_dispatch);
    cbm_parallel_for_opts_t pf_opts = {.max_workers = worker_count, .force_pthreads = false};
    cbm_parallel_for(worker_count, extract_worker, &ec, pf_opts);
    CBM_PROF_END_N("parallel_extract", "3_dispatch_workers_parallel", t_dispatch, file_count);
    cbm_scale_end(&ec.scale);

    /* Sub-phase: Merge all local gbufs into main gbuf (SEQUENTIAL, gbuf not thread-safe) */
    CBM_PROF_START(t_merge);
    int total_nodes = 0;
    int total_errors = 0;
    for (int i = 0; i < worker_count; i++) {
        if (workers[i].local_gbuf) {
            cbm_gbuf_merge(ctx->gbuf, workers[i].local_gbuf);
            total_nodes += workers[i].nodes_created;
            total_errors += workers[i].errors;
            cbm_gbuf_free(workers[i].local_gbuf);
        }
    }
    CBM_PROF_END_N("parallel_extract", "4_merge_gbufs_seq", t_merge, total_nodes);

    /* Workers finish in whatever order the scheduler gives them, so the merge
     * above leaves the node/edge arrays in a run-dependent order. Restore a
     * canonical one before any consumer sees it. */
    cbm_gbuf_canonicalize(ctx->gbuf);

    /* Merge per-worker skip lists into the pipeline (SEQUENTIAL — no lock).
     * Runs unconditionally (not gated on local_gbuf) so a worker whose files all
     * failed still surfaces its skips. */
    if (err_lists) {
        for (int i = 0; i < worker_count; i++) {
            for (int j = 0; j < err_lists[i].count; j++) {
                cbm_pipeline_add_file_error(ctx->pipeline, err_lists[i].items[j].path,
                                            err_lists[i].items[j].reason,
                                            err_lists[i].items[j].phase);
                free(err_lists[i].items[j].path);
                free(err_lists[i].items[j].reason);
                free(err_lists[i].items[j].phase);
            }
            free(err_lists[i].items);
        }
        free(err_lists);
    }

    merge_pkg_entries(ctx, pkg_entries, worker_count);

    cbm_aligned_free(workers);
    free(sorted);

    if (atomic_load(ctx->cancelled)) {
        return CBM_NOT_FOUND;
    }

    log_extract_mem_stats(worker_count);

    cbm_log_info("parallel.extract.done", "nodes", itoa_log(total_nodes), "errors",
                 itoa_log(total_errors));
    return 0;
}

int cbm_parallel_extract(cbm_pipeline_ctx_t *ctx, const cbm_file_info_t *files, int file_count,
                         CBMFileResult **result_cache, std::atomic<int64_t> *shared_ids,
                         int worker_count) {
    return cbm_parallel_extract_ex(ctx, files, file_count, result_cache, shared_ids, worker_count,
                                   NULL);
}

/* ── Phase 3B: Serial Registry Build ─────────────────────────────── */

/* Register one definition and create DEFINES + DEFINES_METHOD edges. Returns edge count. */
static int register_and_link_def(cbm_pipeline_ctx_t *ctx, const CBMDefinition *def, const char *rel,
                                 CBMLanguage lang, size_t module_prefix_len, int *reg_entries) {
    int edges = 0;
    if (!def->name || !def->qualified_name || !def->label) {
        return 0;
    }
    /* Registry membership is defined ONCE by cbm_label_is_registry_symbol
     * (helpers.cpp) — see pass_definitions.cpp for the per-label rationale,
     * and for the test verdict (the extractor's, its file rule, the
     * test-double path rule), judged on the path the def's node stores. */
    if (cbm_label_is_registry_symbol(def->label)) {
        /* A generated member: qualified name only (see pass_definitions.cpp). */
        if (cbm_def_generated(def)) {
            cbm_registry_add_qn_only(ctx->registry, def->qualified_name, def->label);
        } else {
            const char *def_rel = def->file_path ? def->file_path : rel;
            bool is_test = def->is_test || cbm_is_test_file(def_rel, lang) ||
                           cbm_registry_test_double_path(def_rel);
            cbm_registry_add_lang_in_module(ctx->registry, def->name, def->qualified_name,
                                            def->label, lang, module_prefix_len, is_test);
        }
        (*reg_entries)++;
    }
    char *file_qn = cbm_pipeline_fqn_compute(ctx->project_name, rel, "__file__");
    const cbm_gbuf_node_t *file_node = cbm_gbuf_find_by_qn(ctx->gbuf, file_qn);
    char marked[CBM_SZ_4K];
    const char *def_qn = strcmp(def->label, "Module") == 0
                             ? cbm_stem_marks_module_qn(ctx->stem_marks, def->qualified_name,
                                                        def->file_path ? def->file_path : rel, lang,
                                                        marked, sizeof(marked))
                             : def->qualified_name;
    const cbm_gbuf_node_t *def_node = cbm_gbuf_find_by_qn(ctx->gbuf, def_qn);
    if (file_node && def_node) {
        cbm_gbuf_insert_edge(ctx->gbuf, file_node->id, def_node->id, "DEFINES", "{}");
        edges++;
    }
    free(file_qn);
    if (def->parent_class && strcmp(def->label, "Method") == 0) {
        const cbm_gbuf_node_t *parent = cbm_gbuf_find_by_qn(ctx->gbuf, def->parent_class);
        if (!parent) {
            parent = cbm_pipeline_resolve_method_parent(ctx->gbuf, def->parent_class, lang);
        }
        if (parent && def_node) {
            cbm_gbuf_insert_edge(ctx->gbuf, parent->id, def_node->id, "DEFINES_METHOD", "{}");
        }
    }
    return edges;
}

/* Create IMPORTS edges for one file's imports (parallel path). */
static int create_imports_edges(cbm_pipeline_ctx_t *ctx, const CBMFileResult *result,
                                const char *rel, CBMHashTable *namespace_map) {
    int count = 0;
    char *file_qn = cbm_pipeline_fqn_compute(ctx->project_name, rel, "__file__");
    const cbm_gbuf_node_t *source_node = cbm_gbuf_find_by_qn(ctx->gbuf, file_qn);
    if (!source_node) {
        free(file_qn);
        return 0;
    }
    for (int j = 0; j < result->imports.count; j++) {
        CBMImport *imp = &result->imports.items[j];
        if (!imp->module_path) {
            continue;
        }
        const cbm_gbuf_node_t *target =
            cbm_pipeline_resolve_import_node(ctx, rel, file_qn, imp, namespace_map);
        if (target && target->id != source_node->id) {
            char imp_props[CBM_SZ_512];
            cbm_gbuf_insert_edge(ctx->gbuf, source_node->id, target->id, "IMPORTS",
                                 cbm_pipeline_import_props(imp, imp_props, sizeof(imp_props)));
            count++;
            cbm_pipeline_link_import_package(ctx, source_node, rel, imp, target);
        }
    }
    free(file_qn);
    return count;
}

/* Find channel source node (enclosing function or file). */
static const cbm_gbuf_node_t *find_channel_src(cbm_pipeline_ctx_t *ctx, const CBMChannel *ch,
                                               const char *rel) {
    const cbm_gbuf_node_t *node = NULL;
    if (ch->enclosing_func_qn && ch->enclosing_func_qn[0]) {
        node = cbm_gbuf_find_by_qn(ctx->gbuf, ch->enclosing_func_qn);
    }
    if (!node) {
        char *file_qn = cbm_pipeline_fqn_compute(ctx->project_name, rel, "__file__");
        node = cbm_gbuf_find_by_qn(ctx->gbuf, file_qn);
        free(file_qn);
    }
    return node;
}

/* Create Channel nodes + EMITS/LISTENS_ON edges for one file. */
static void create_channel_edges(cbm_pipeline_ctx_t *ctx, const CBMFileResult *result,
                                 const char *rel) {
    for (int j = 0; j < result->channels.count; j++) {
        CBMChannel *ch = &result->channels.items[j];
        if (!ch->channel_name || !ch->channel_name[0]) {
            continue;
        }
        char channel_qn[CBM_SZ_512];
        snprintf(channel_qn, sizeof(channel_qn), "__channel__%s__%s",
                 ch->transport ? ch->transport : "unknown", ch->channel_name);
        char esc_cn[CBM_SZ_256];
        char esc_tr[CBM_SZ_64];
        cbm_json_escape(esc_cn, sizeof(esc_cn), ch->channel_name);
        cbm_json_escape(esc_tr, sizeof(esc_tr), ch->transport ? ch->transport : "unknown");
        char channel_props[CBM_SZ_512];
        int cn = snprintf(channel_props, sizeof(channel_props),
                          "{\"transport\":\"%s\",\"name\":\"%s\"}", esc_tr, esc_cn);
        int64_t channel_id =
            cbm_gbuf_upsert_node(ctx->gbuf, "Channel", ch->channel_name, channel_qn, "", 0, 0,
                                 cbm_json_props_checked(channel_props, cn, sizeof(channel_props)));
        const cbm_gbuf_node_t *src_node = find_channel_src(ctx, ch, rel);
        if (src_node && channel_id > 0) {
            const char *edge_type = ch->direction == CBM_CHANNEL_EMIT ? "EMITS" : "LISTENS_ON";
            char edge_props[CBM_SZ_128];
            int en = snprintf(edge_props, sizeof(edge_props), "{\"transport\":\"%s\"}", esc_tr);
            cbm_gbuf_insert_edge(ctx->gbuf, src_node->id, channel_id, edge_type,
                                 cbm_json_props_checked(edge_props, en, sizeof(edge_props)));
        }
    }
}

/* Create EnvVar nodes + CONFIGURES edges for one file's env accesses.
 * Mirrors create_env_configures_for_file in pass_definitions.cpp — the
 * sequential path runs that one; the parallel path (this file) runs this twin.
 * Keep the two in sync. */
static void create_env_configures(cbm_pipeline_ctx_t *ctx, const CBMFileResult *result,
                                  const char *rel) {
    char *file_qn = nullptr;
    const cbm_gbuf_node_t *file_node = nullptr;
    for (int j = 0; j < result->env_accesses.count; j++) {
        const CBMEnvAccess *ea = &result->env_accesses.items[j];
        if (!ea->env_key || !ea->env_key[0]) {
            continue;
        }
        char env_qn[CBM_SZ_512];
        snprintf(env_qn, sizeof(env_qn), "__env__%s", ea->env_key);
        char esc_key[CBM_SZ_256];
        cbm_json_escape(esc_key, sizeof(esc_key), ea->env_key);
        char env_props[CBM_SZ_512];
        int en = snprintf(env_props, sizeof(env_props), "{\"env_key\":\"%s\"}", esc_key);
        int64_t env_id =
            cbm_gbuf_upsert_node(ctx->gbuf, "EnvVar", ea->env_key, env_qn, "", 0, 0,
                                 cbm_json_props_checked(env_props, en, sizeof(env_props)));
        if (env_id <= 0) {
            continue;
        }
        const cbm_gbuf_node_t *src = nullptr;
        if (ea->enclosing_func_qn && ea->enclosing_func_qn[0]) {
            src = cbm_gbuf_find_by_qn(ctx->gbuf, ea->enclosing_func_qn);
            /* A class-level env access in a directory-module language carries
             * the DIRECTORY module QN, which hits the shared Folder/Project
             * node — attribute to this file's File node instead (#787, #842).
             * Fork note: this is the parallel twin of the sequential
             * create_env_configures_for_file (upstream has no twin, so its
             * #842 fix lands only on the sequential site); the guard must be
             * here too or the DEFAULT path keeps the Java/Go clobber. */
            if (cbm_pipeline_node_is_dir_container(src)) {
                src = nullptr;
            }
        }
        if (!src) {
            if (!file_qn) {
                file_qn = cbm_pipeline_fqn_compute(ctx->project_name, rel, "__file__");
                file_node = cbm_gbuf_find_by_qn(ctx->gbuf, file_qn);
            }
            src = file_node;
        }
        if (src && src->id != env_id) {
            cbm_gbuf_insert_edge(ctx->gbuf, src->id, env_id, "CONFIGURES",
                                 "{\"strategy\":\"env_access\"}");
        }
    }
    free(file_qn);
}

/* Add a file's own doc (Go package comment, Rust inner docs) to its File
 * node as "docstring". Twin of pass_definitions.cpp -- keep both in sync. */
static void pp_add_file_doc(const cbm_gbuf_node_t *file_node, const char *doc) {
    if (!file_node || !doc || !doc[0]) {
        return;
    }
    const char *old = file_node->properties_json ? file_node->properties_json : "{}";
    size_t olen = strlen(old);
    if (olen < PAIR_LEN || old[olen - SKIP_ONE] != '}') {
        return; /* not a JSON object -- leave it untouched */
    }
    size_t cap = olen + strlen("docstring") + pp_json_escaped_len(doc) + PP_JSON_FIELD_OVERHEAD +
                 PP_ESC_SPACE + SKIP_ONE;
    char *neu = (char *)malloc(cap);
    if (!neu) {
        return;
    }
    size_t pos = olen - SKIP_ONE; /* without the closing brace */
    memcpy(neu, old, pos);
    neu[pos] = '\0';
    append_json_string(neu, cap, &pos, "docstring", doc);
    if (olen == PAIR_LEN && pos > PAIR_LEN) { /* "{}": drop the leading comma */
        memmove(neu + SKIP_ONE, neu + PAIR_LEN, pos - SKIP_ONE);
        pos--;
    }
    neu[pos++] = '}';
    neu[pos] = '\0';
    (void)cbm_gbuf_node_set_properties_json((cbm_gbuf_node_t *)file_node, neu);
    free(neu);
}

int cbm_build_registry_from_cache(cbm_pipeline_ctx_t *ctx, const cbm_file_info_t *files,
                                  int file_count, CBMFileResult **result_cache) {
    cbm_log_info("parallel.registry.start", "files", itoa_log(file_count));

    int reg_entries = 0;
    int defines_edges = 0;
    int imports_edges = 0;

    /* Namespace/package → File-QN map for namespace imports (C# `using`,
     * Java/Kotlin `import`, PHP `use`). Built from the full result cache so
     * every declaring file is visible regardless of loop order. */
    CBMHashTable *namespace_map =
        cbm_pipeline_import_maps_build(ctx, files, result_cache, file_count);

    for (int i = 0; i < file_count; i++) {
        if (cbm_pipeline_check_cancel(ctx)) {
            cbm_pipeline_declared_names_free(ctx);
            cbm_pipeline_namespace_map_free(namespace_map);
            return CBM_NOT_FOUND;
        }

        CBMFileResult *result = result_cache[i];
        if (!result) {
            continue;
        }

        const char *rel = files[i].rel_path;
        cbm_gbuf_set_edge_writer(ctx->gbuf, NULL, rel);

        if (result->module_doc && result->module_doc[0]) {
            char *file_qn = cbm_pipeline_fqn_compute(ctx->project_name, rel, "__file__");
            pp_add_file_doc(cbm_gbuf_find_by_qn(ctx->gbuf, file_qn), result->module_doc);
            free(file_qn);
        }

        /* Register callable symbols + DEFINES/DEFINES_METHOD edges. Bounds the
         * function-local detection to this file (pass_definitions.cpp). */
        size_t py_prefix_len = files[i].language == CBM_LANG_PYTHON
                                   ? cbm_pipeline_fqn_symbol_prefix_len(ctx->project_name, rel)
                                   : 0;
        for (int d = 0; d < result->defs.count; d++) {
            defines_edges += register_and_link_def(ctx, &result->defs.items[d], rel,
                                                   files[i].language, py_prefix_len, &reg_entries);
        }

        /* #1186 vendor evidence for the resolve workers. MUST match
         * pass_definitions.cpp. */
        cbm_pipeline_php_classify_imports(ctx, result, rel, namespace_map);
        create_channel_edges(ctx, result, rel);
        create_env_configures(ctx, result, rel);
        cbm_gbuf_set_edge_writer(ctx->gbuf, NULL, NULL);
    }
    /* MUST match pass_definitions.cpp. */
    if (ctx->before_imports) {
        ctx->before_imports(ctx->before_imports_data);
    }
    int *order = cbm_pipeline_import_order(files, file_count);
    for (int k = 0; k < file_count; k++) {
        const int i = order ? order[k] : k;
        if (result_cache[i]) {
            cbm_gbuf_set_edge_writer(ctx->gbuf, NULL, files[i].rel_path);
            imports_edges +=
                create_imports_edges(ctx, result_cache[i], files[i].rel_path, namespace_map);
            cbm_gbuf_set_edge_writer(ctx->gbuf, NULL, NULL);
        }
    }
    free(order);
    cbm_pipeline_declared_names_free(ctx);
    imports_edges += cbm_pipeline_link_rust_reexports(ctx, files, file_count, result_cache);

    /* Publish instead of free: the call pass needs the same declared-package
     * set to tell an in-tree package path from a third-party one (#1355).
     * The pipeline owns it from here. Twin: cbm_pipeline_pass_definitions. */
    cbm_pipeline_clear_nsmap();
    cbm_pipeline_set_nsmap(namespace_map);

    cbm_log_info("parallel.registry.done", "entries", itoa_log(reg_entries), "defines",
                 itoa_log(defines_edges), "imports", itoa_log(imports_edges));
    return 0;
}

/* ── Phase 4: Parallel Resolution ────────────────────────────────── */

typedef struct __attribute__((aligned(CBM_CACHE_LINE))) {
    cbm_gbuf_t *local_edge_buf;
    int calls_resolved;
    int usages_resolved;
    int semantic_resolved;
    int errors;
    /* Subset of calls_resolved that were attributed via the LSP-override
     * path (cbm_pipeline_find_lsp_resolution hit) rather than the
     * registry's textual matcher. Surfaced in the parallel.resolve.done
     * log line so divergence between pipelines becomes observable. */
    int lsp_overrides;
    char _pad[CBM_CACHE_LINE - sizeof(cbm_gbuf_t *) - ((PP_RING + 1) * sizeof(int))];
} resolve_worker_state_t;

typedef struct {
    const cbm_file_info_t *files;
    int file_count;
    const char *project_name;
    const char *repo_path;

    resolve_worker_state_t *workers;
    int max_workers;

    CBMFileResult **result_cache;
    cbm::ResultStore *result_store;
    const cbm_gbuf_t *main_gbuf;    /* READ-ONLY during Phase 4 */
    const cbm_registry_t *registry; /* READ-ONLY during Phase 4 */
    std::atomic<int64_t> *shared_ids;
    std::atomic<int> *cancelled;
    std::atomic<int> next_file_idx;
    /* Visit order: file indexes by descending size, so the costliest files
     * (the cross-file LSP re-parse grows with size) start first and do not
     * run alone at the end of the phase. NULL = index order. */
    const int *order;

    /* Cross-file LSP inputs — pre-built once by the caller in pipeline.c
     * and shared read-only by usage across workers (typed non-const to
     * match the existing cbm_run_X_lsp_cross callee signatures the
     * worker forwards them to). NULL/0 → cross-LSP no-ops. */
    CBMLSPDef *all_defs;
    int def_count;
    char *const *def_modules; /* per-file module QN; def_modules[i] for files[i] */
    /* Optional inverted index for per-file def filtering (gopls pattern).
     * When non-NULL, the fused worker calls cbm_pxc_filter_defs_for_file
     * to shrink the def array passed to the LSP from O(all_defs) to
     * O(relevant_defs). NULL → each file sees the full all_defs[]. */
    struct CBMModuleDefIndex *module_def_index;
    /* Tier 2 full: pre-built per-language registries (project-wide,
     * finalized, READ-ONLY). When non-NULL for a lang, the worker uses
     * cbm_run_X_lsp_cross_with_registry — skip per-file build entirely.
     * Stored as CBMCrossLspRegistries* (typedef from pass_lsp_cross.h). */
    CBMCrossLspRegistries *cross_registries;

    /* F4: LAZILY-built shared Rust registry (built ONCE, on the first NULL-filter
     * rust file — the ~all_defs amplifier files). Not eager: repos whose rust files
     * all filter to subsets never pay the O(all_defs) build + multi-GB RSS. Built
     * under rust_shared_mu into rust_shared_arena, published via rust_shared_reg;
     * torn down after the worker dispatch. */
    std::atomic<CBMTypeRegistry *> rust_shared_reg;
    cbm_mutex_t rust_shared_mu;
    CBMArena rust_shared_arena;
    bool rust_shared_arena_live;
    const struct CBMCargoManifest *rust_manifest; /* the root Cargo.toml, or NULL */

    /* Counters for parallel.resolve.lsp_cross_done summary. */
    std::atomic<int> lsp_cross_processed;
    std::atomic<int> lsp_cross_skipped_no_source;
    /* Cross-LSP walks stopped by a memo or depth failure (#1527): one slot per
     * file, written only by the worker that owns the file; the coordinator
     * reports them after join without mutating the pipeline's error list
     * concurrently. NULL entry = no failure. */
    const char **lsp_failures;

    /* Per-sub-phase timing (ns aggregated across workers) — surfaces
     * exactly where parallel_resolve's wall time is spent so we stop
     * guessing about hot paths. Logged once at the end of
     * cbm_parallel_resolve. */
    std::atomic<uint64_t> time_ns_import_map;
    std::atomic<uint64_t> time_ns_cross_lsp;
    std::atomic<uint64_t> time_ns_calls;
    std::atomic<uint64_t> time_ns_usages;
    std::atomic<uint64_t> time_ns_throws;
    std::atomic<uint64_t> time_ns_rw;
    std::atomic<uint64_t> time_ns_semantic;
    /* Whole-iteration timer — captures everything from atomic file_idx
     * pickup through cleanup. If this >> sum of sub-phases, the
     * unmeasured cost is either in skip-eligibility checks, gbuf
     * setup, or — most likely — workers waiting on the
     * cbm_parallel_for synchronization barrier at the end. */
    std::atomic<uint64_t> time_ns_total_loop;
    std::atomic<int> total_files_visited;
    /* Sub-breakdowns inside resolve_file_calls — finds the 553µs-per-
     * iteration hot path that the high-level resolve_calls counter
     * doesn't pinpoint. */
    std::atomic<uint64_t> time_ns_rc_lsp_lookup; /* lsp_idx + fallback scan */
    std::atomic<uint64_t> time_ns_rc_resolve;    /* lsp_target_node OR registry_resolve */
    std::atomic<uint64_t> time_ns_rc_hint;       /* try_field_type_hint */
    std::atomic<uint64_t> time_ns_rc_target;     /* gbuf_find_by_qn for target */
    std::atomic<uint64_t> time_ns_rc_emit;       /* emit_service_edge */
    std::atomic<uint64_t> time_ns_rc_source;     /* find_source_node */
    /* Superlinearity probe — see foundation/profile.h. This is the pass that made
     * it necessary (cross-file LSP was 87% of a Java index upstream), so it is
     * the one that must never again grow superlinear without saying so. */
    cbm_scale_probe_t scale;
} resolve_ctx_t;

/* Minimum buffer space needed per arg JSON object */
#define CBM_ARG_JSON_GUARD CBM_SZ_32

/* Append arg data as JSON to edge properties: ,"args":[{"i":0,"e":"x","v":"val"},...]
 * Returns new position in buffer. */
/* Sanitize expression string for JSON (in-place). */
static void sanitize_expr(char *expr_buf, const char *expr) {
    if (expr) {
        snprintf(expr_buf, 128, "%.*s", 120, expr);
        /* The 120-byte cut can land inside a multibyte character; a torn
         * sequence persisted as invalid UTF-8 in edge properties. */
        cbm_utf8_trim_partial(expr_buf);
        for (char *p = expr_buf; *p; p++) {
            if (*p == '"') {
                *p = '\'';
            }
            if (*p == '\n' || *p == '\r') {
                *p = ' ';
            }
        }
    } else {
        expr_buf[0] = '\0';
    }
}

/* Format one call arg as JSON. Returns snprintf result. */
static int format_call_arg(char *buf, size_t bufsize, const CBMCallArg *a, const char *expr) {
    char esc_k[CBM_SZ_128];
    char esc_e[CBM_SZ_128];
    char esc_v[CBM_SZ_128];
    cbm_json_escape(esc_e, sizeof(esc_e), expr);
    if (a->keyword && a->value) {
        cbm_json_escape(esc_k, sizeof(esc_k), a->keyword);
        cbm_json_escape(esc_v, sizeof(esc_v), a->value);
        return snprintf(buf, bufsize, "{\"i\":%d,\"k\":\"%s\",\"e\":\"%s\",\"v\":\"%s\"}", a->index,
                        esc_k, esc_e, esc_v);
    }
    if (a->keyword) {
        cbm_json_escape(esc_k, sizeof(esc_k), a->keyword);
        return snprintf(buf, bufsize, "{\"i\":%d,\"k\":\"%s\",\"e\":\"%s\"}", a->index, esc_k,
                        esc_e);
    }
    if (a->value) {
        cbm_json_escape(esc_v, sizeof(esc_v), a->value);
        return snprintf(buf, bufsize, "{\"i\":%d,\"e\":\"%s\",\"v\":\"%s\"}", a->index, esc_e,
                        esc_v);
    }
    return snprintf(buf, bufsize, "{\"i\":%d,\"e\":\"%s\"}", a->index, esc_e);
}

static size_t append_args_json(char *buf, size_t bufsize, size_t pos, const CBMCall *call) {
    if (call->arg_count == 0 || pos >= bufsize - PP_ARGS_MARGIN) {
        return pos;
    }
    int n = snprintf(buf + pos, bufsize - pos, ",\"args\":[");
    if (n <= 0) {
        return pos;
    }
    pos += (size_t)n;
    for (int i = 0; i < call->arg_count && pos < bufsize - CBM_ARG_JSON_GUARD; i++) {
        const CBMCallArg *a = &call->args[i];
        size_t mark = pos; /* rollback point (before the separator) */
        if (i > 0 && pos < bufsize - SKIP_ONE) {
            buf[pos++] = ',';
        }
        char expr_buf[CBM_SZ_128];
        sanitize_expr(expr_buf, a->expr);
        n = format_call_arg(buf + pos, bufsize - pos, a, expr_buf);
        /* snprintf returns the UNtruncated length: if the arg did not fully
         * fit, advancing pos by n would push it past buf and the buf[pos]
         * writes below would overflow. Drop the arg whole (atomic field —
         * keeps the array valid) and stop appending. */
        if (n <= 0 || (size_t)n >= bufsize - pos) {
            pos = mark;
            break;
        }
        pos += (size_t)n;
    }
    if (pos < bufsize - SKIP_ONE) {
        buf[pos++] = ']';
    }
    buf[pos] = '\0';
    return pos;
}

/* Scan call args for a URL-like route path and handler reference. */
static bool is_path_keyword(const char *keyword) {
    static const char *path_keywords[] = {"prefix",     "path",     "route", "pattern",
                                          "url",        "endpoint", "rule",  "mount_path",
                                          "route_path", "url_path", NULL};
    for (const char **kw = path_keywords; *kw; kw++) {
        if (strcmp(keyword, *kw) == 0) {
            return true;
        }
    }
    return false;
}

/* A route path is one line that opens with a slash. A block or line comment
 * opens with a slash too, and an argument list that starts with one used to
 * hand the comment text to the Route pass (upstream: three Java block comments
 * became Route nodes on elasticsearch). */
static bool is_route_path_shaped(const char *val) {
    return val && val[0] == '/' && !cbm_service_pattern_is_comment_text(val);
}

const char *cbm_pipeline_mux_route_path(const CBMCall *call, CBMLanguage lang) {
    const char *arg = call->first_string_arg;
    if (lang != CBM_LANG_GO || !arg || cbm_service_pattern_is_comment_text(arg)) {
        return NULL;
    }
    return cbm_service_pattern_mux_route_path(call->callee_name, arg);
}

const char *cbm_pipeline_route_reg_method(const CBMCall *call, CBMLanguage lang, char *buf,
                                          size_t buf_sz) {
    const char *method = cbm_service_pattern_route_method(call->callee_name);
    if (method && strcmp(method, "ANY") != 0) {
        return method;
    }
    if (cbm_pipeline_mux_route_path(call, lang) &&
        cbm_service_pattern_mux_split(call->first_string_arg, buf, buf_sz) && buf[0] != '\0') {
        return buf;
    }
    return method;
}

static const char *find_route_path_in_args(const CBMCall *call, const char **out_handler,
                                           CBMLanguage lang) {
    *out_handler = NULL;
    /* 1. First string arg starting with / */
    if (is_route_path_shaped(call->first_string_arg)) {
        *out_handler = call->second_arg_name;
        return call->first_string_arg;
    }
    /* 1b. Go ServeMux pattern with a method or host before the path (upstream
     * #2537), read for Handle / HandleFunc only. MUST match pass_calls.cpp
     * route_reg_path. */
    const char *mux_path = cbm_pipeline_mux_route_path(call, lang);
    if (mux_path) {
        *out_handler = call->second_arg_name;
        return mux_path;
    }
    /* 2. Keyword args (prefix=, path=, route=, etc.) */
    const char *found = NULL;
    for (int ai = 0; ai < call->arg_count && !found; ai++) {
        const CBMCallArg *ca = &call->args[ai];
        const char *val = ca->value ? ca->value : ca->expr;
        if (!is_route_path_shaped(val)) {
            continue;
        }
        if ((ca->keyword && is_path_keyword(ca->keyword)) || (!ca->keyword && ca->index == 0)) {
            found = val;
        }
    }
    if (!found) {
        return NULL;
    }
    /* 3. Handler: first identifier arg that's not a path/keyword */
    for (int ai = 0; ai < call->arg_count; ai++) {
        const CBMCallArg *ca = &call->args[ai];
        if (!ca->expr || ca->expr[0] == '/' || ca->expr[0] == '"' || ca->expr[0] == '\'') {
            continue;
        }
        if (ca->expr[0] == '*' || strncmp(ca->expr, "...", 3) == 0) {
            continue; /* a spread argument names no function */
        }
        if (ca->keyword && (strcmp(ca->keyword, "prefix") == 0 ||
                            strcmp(ca->keyword, "name") == 0 || strcmp(ca->keyword, "tags") == 0)) {
            continue;
        }
        *out_handler = ca->expr;
        break;
    }
    return found;
}

/* Append the call's args (and, for CALLS, its line) to props and close the
 * brace. Shared with the sequential pass, whose service edges must carry the
 * same bytes (pass_calls.cpp emit_http_async_edge; upstream a7016270). */
bool cbm_pipeline_close_call_props(char *props, int n, const CBMCall *call, bool with_line) {
    if (n <= 0 || (size_t)n >= CBM_SZ_2K - PP_ESC_SPACE) {
        /* The base blob did not fit: it has no closing brace and may be cut
         * mid-string, so it is malformed JSON — never store it. */
        return false;
    }
    size_t pos = append_args_json(props, CBM_SZ_2K, (size_t)n, call);
    if (with_line && call->start_line > 0 && pos < CBM_SZ_2K - PP_LINE_MARGIN) {
        int ln = snprintf(props + pos, CBM_SZ_2K - pos, ",\"line\":%d", call->start_line);
        if (ln > 0) {
            pos += (size_t)ln;
        }
    }
    if (pos >= CBM_SZ_2K - SKIP_ONE) {
        return false;
    }
    props[pos] = '}';
    props[pos + SKIP_ONE] = '\0';
    return true;
}

/* Build props JSON, append args, close brace, emit edge. */
static void finalize_and_emit(cbm_gbuf_t *gbuf, int64_t src_id, int64_t tgt_id,
                              const char *edge_type, char *props, int n, const CBMCall *call) {
    bool closed = cbm_pipeline_close_call_props(props, n, call, strcmp(edge_type, "CALLS") == 0);
    cbm_gbuf_insert_edge(gbuf, src_id, tgt_id, edge_type, closed ? props : CBM_JSON_EMPTY_OBJECT);
}

/* Build Route node QN and properties for HTTP/async service edges. */
static int64_t build_service_route(cbm_gbuf_t *gbuf, const char *arg, const char *method,
                                   const char *broker, cbm_svc_kind_t svc) {
    char route_qn[CBM_ROUTE_QN_SIZE];
    const char *prefix;
    char cpath[CBM_SZ_256];
    const char *qpath = arg;
    if (svc == CBM_SVC_HTTP) {
        prefix = method ? method : "ANY";
        qpath = cbm_route_canon_path(arg, cpath, sizeof(cpath));
    } else {
        prefix = broker ? broker : "async";
    }
    snprintf(route_qn, sizeof(route_qn), "__route__%s__%s", prefix, qpath);
    char route_props[CBM_SZ_256];
    if (method) {
        snprintf(route_props, sizeof(route_props), "{\"method\":\"%s\"}", method);
    } else if (broker) {
        snprintf(route_props, sizeof(route_props), "{\"broker\":\"%s\"}", broker);
    } else {
        snprintf(route_props, sizeof(route_props), "{}");
    }
    return cbm_gbuf_upsert_node(gbuf, "Route", arg, route_qn, "", 0, 0, route_props);
}

/* Emit HTTP_CALLS or ASYNC_CALLS edge via Route node. */
static void emit_http_async_service_edge(cbm_gbuf_t *gbuf, const cbm_gbuf_node_t *source,
                                         const CBMCall *call, const cbm_resolution_t *res,
                                         cbm_svc_kind_t svc, const char *arg) {
    const char *edge_type = (svc == CBM_SVC_HTTP) ? "HTTP_CALLS" : "ASYNC_CALLS";
    const char *method =
        (svc == CBM_SVC_HTTP) ? cbm_service_pattern_http_method(call->callee_name) : NULL;
    if (svc == CBM_SVC_HTTP && !method && res && res->qualified_name) {
        /* `use reqwest::get; get(url)`: the verb is in the resolved name. */
        method = cbm_service_pattern_http_method(res->qualified_name);
    }
    const char *broker =
        (svc == CBM_SVC_ASYNC) ? cbm_service_pattern_broker(res->qualified_name) : NULL;

    int64_t route_id = build_service_route(gbuf, arg, method, broker, svc);

    char esc_c[CBM_SZ_256];
    char esc_a[CBM_SZ_256];
    cbm_json_escape(esc_c, sizeof(esc_c), call->callee_name);
    cbm_json_escape(esc_a, sizeof(esc_a), arg);
    char props[CBM_SZ_2K];
    int n = snprintf(props, sizeof(props), "{\"callee\":\"%s\",\"url_path\":\"%s\"", esc_c, esc_a);
    if (method) {
        n += snprintf(props + n, sizeof(props) - (size_t)n, ",\"method\":\"%s\"", method);
    }
    if (broker) {
        n += snprintf(props + n, sizeof(props) - (size_t)n, ",\"broker\":\"%s\"", broker);
    }
    finalize_and_emit(gbuf, source->id, route_id, edge_type, props, n, call);
}

/* Emit CONFIGURES edge. */
static void emit_config_edge(cbm_gbuf_t *gbuf, const cbm_gbuf_node_t *source,
                             const cbm_gbuf_node_t *target, const CBMCall *call,
                             const cbm_resolution_t *res, const char *arg) {
    /* emit_service_edge may be reached with target==NULL on the HTTP/ASYNC
     * external-client bypass (#523); a CONFIGURES edge needs a real target, so
     * never deref a NULL target here. */
    if (!target) {
        return;
    }
    char esc_c[CBM_SZ_256];
    char esc_k[CBM_SZ_256];
    cbm_json_escape(esc_c, sizeof(esc_c), call->callee_name);
    cbm_json_escape(esc_k, sizeof(esc_k), arg ? arg : "");
    char props[CBM_SZ_2K];
    int n = snprintf(props, sizeof(props), "{\"callee\":\"%s\",\"key\":\"%s\",\"confidence\":%.2f",
                     esc_c, esc_k, res->confidence);
    finalize_and_emit(gbuf, source->id, target->id, "CONFIGURES", props, n, call);
}

/* Emit normal CALLS edge. */
static void emit_normal_calls_edge(cbm_gbuf_t *gbuf, const cbm_gbuf_node_t *source,
                                   const cbm_gbuf_node_t *target, const CBMCall *call,
                                   const cbm_resolution_t *res) {
    /* A CALLS edge needs a real target; the HTTP/ASYNC external-client bypass
     * (#523) can reach emit_service_edge with target==NULL, so guard the deref. */
    if (!target) {
        return;
    }
    char esc_c[CBM_SZ_256];
    cbm_json_escape(esc_c, sizeof(esc_c), call->callee_name);
    char props[CBM_SZ_2K];
    int n = snprintf(props, sizeof(props),
                     "{\"callee\":\"%s\",\"confidence\":%.2f,\"strategy\":\"%s\",\"candidates\":%d",
                     esc_c, res->confidence, res->strategy ? res->strategy : "unknown",
                     res->candidate_count);
    finalize_and_emit(gbuf, source->id, target->id, "CALLS", props, n, call);
}

/* Classify a resolved call by library identity and emit the appropriate edge. */
/* Create Route node + CALLS + HANDLES edges for a route registration call. */
static void emit_route_registration(cbm_gbuf_t *gbuf, const cbm_gbuf_node_t *source,
                                    const CBMCall *call, const char *route_path,
                                    const char *handler_ref, const char *module_qn,
                                    const cbm_registry_t *registry, const cbm_gbuf_t *main_gbuf,
                                    const char **ik, const char **iv, int ic, CBMLanguage lang) {
    char mux_method[CBM_SZ_16];
    const char *method = cbm_pipeline_route_reg_method(call, lang, mux_method, sizeof(mux_method));
    char rqn[CBM_ROUTE_QN_SIZE];
    char cpath[CBM_SZ_256];
    snprintf(rqn, sizeof(rqn), "__route__%s__%s", method ? method : "ANY",
             cbm_route_canon_path(route_path, cpath, sizeof(cpath)));
    char rp[CBM_SZ_256];
    snprintf(rp, sizeof(rp), "{\"method\":\"%s\"}", method ? method : "ANY");
    int64_t rid = cbm_gbuf_upsert_node(gbuf, "Route", route_path, rqn, "", 0, 0, rp);
    char esc_cn[CBM_SZ_256]; /* sliced source text: escape quotes/newlines */
    char esc_rp[CBM_SZ_512];
    cbm_json_escape(esc_cn, sizeof(esc_cn), call->callee_name);
    cbm_json_escape(esc_rp, sizeof(esc_rp), route_path);
    char props[CBM_SZ_1K];
    snprintf(props, sizeof(props),
             "{\"callee\":\"%s\",\"url_path\":\"%s\",\"via\":\"route_registration\"}", esc_cn,
             esc_rp);
    cbm_gbuf_insert_edge(gbuf, source->id, rid, "CALLS", props);
    if (handler_ref && handler_ref[0] != '\0') {
        /* Python: a handler an app factory registers is usually its local def
         * (`app.add_url_rule("/", "index", index)` inside create_app); only the
         * lexical lookup sees a function's locals (#1548). MUST match
         * pass_calls.cpp. */
        cbm_resolution_t hres = {};
        if (cbm_pipeline_path_is_python(source->file_path)) {
            hres = cbm_registry_resolve_lexical(registry, handler_ref, call->enclosing_func_qn,
                                                module_qn);
        }
        if (!hres.qualified_name) {
            hres = cbm_registry_resolve(registry, handler_ref, module_qn, ik, iv, ic);
        }
        if (hres.qualified_name && hres.qualified_name[0] != '\0') {
            const cbm_gbuf_node_t *h = cbm_gbuf_find_by_qn(main_gbuf, hres.qualified_name);
            if (h) {
                char hp[CBM_SZ_1K]; /* must exceed escaped value + wrapper or snprintf cuts the
                                       closing brace */
                char esc_h2[CBM_SZ_512];
                cbm_json_escape(esc_h2, sizeof(esc_h2), hres.qualified_name);
                snprintf(hp, sizeof(hp), "{\"handler\":\"%s\"}", esc_h2);
                cbm_gbuf_insert_edge(gbuf, h->id, rid, "HANDLES", hp);
            }
        }
    }
}

/* Reject regex metacharacters, spaces, double-slashes in URL candidates. */
static bool is_junk_url(const char *s) {
    for (int i = 0; s[i]; i++) {
        char ch = s[i];
        if (ch == '\\' || ch == '^' || ch == '$' || ch == '*' || ch == '+' || ch == '(' ||
            ch == ')' || ch == '[' || ch == ']' || ch == '|' || ch == ' ') {
            return true;
        }
        if (ch == '/' && i > 0 && s[i - SKIP_ONE] == '/') {
            return true;
        }
    }
    return false;
}

/* Normalize a template literal URL and reject junk patterns.
 * Returns true if norm contains a valid API path. */
static bool normalize_url_arg(const char *url, char *norm, int norm_sz) {
    int ni = 0;
    const char *p = url;
    if (*p == '`' || *p == '"' || *p == '\'') {
        p++;
    }
    if (*p != '/') {
        return false;
    }
    while (*p && ni < norm_sz - PAIR_LEN) {
        if (*p == '$' && *(p + SKIP_ONE) == '{') {
            norm[ni++] = ':';
            p += PAIR_LEN;
            while (*p && *p != '}' && ni < norm_sz - PAIR_LEN) {
                norm[ni++] = *p++;
            }
            if (*p == '}') {
                p++;
            }
        } else if (*p == '`' || *p == '"' || *p == '\'' || *p == '?') {
            break;
        } else {
            norm[ni++] = *p++;
        }
    }
    norm[ni] = '\0';
    enum { MIN_URL_LEN = 4 };
    if (ni < MIN_URL_LEN || !strchr(norm + SKIP_ONE, '/')) {
        return false;
    }
    return !is_junk_url(norm);
}

/* Detect API paths in call arguments and create HTTP_CALLS edges. */
static void detect_url_in_args(cbm_gbuf_t *gbuf, const cbm_gbuf_node_t *source,
                               const CBMCall *call) {
    for (int ai = 0; ai < call->arg_count; ai++) {
        const CBMCallArg *ca = &call->args[ai];
        /* A slash-prefixed raw expression is not a URL string. In JS/TS this
         * is notably a regex literal (`/<table/i`); genuine string literals
         * and propagated constants are carried in `value`, while template
         * literals keep their leading backtick in `expr`. */
        if (!ca->value && ca->expr && ca->expr[0] == '/') {
            continue;
        }
        const char *url = ca->value ? ca->value : ca->expr;
        if (!url || (url[0] != '/' && url[0] != '`')) {
            continue;
        }
        char norm[CBM_SZ_256];
        if (!normalize_url_arg(url, norm, (int)sizeof(norm))) {
            continue;
        }
        if (!cbm_service_pattern_is_http_route_literal(norm, call->callee_name)) {
            continue;
        }
        /* A verb-suffix wrapper (`this.api.head('/x')`) names its HTTP method:
         * type the Route and the edge with it instead of ANY (#2768, upstream
         * c548d8e4, 6b6213e8). Parallel only: the sequential resolver has no
         * arg-URL heuristic at all (upstream #2848), so there is no twin. */
        const char *method = cbm_service_pattern_http_method(call->callee_name);
        char route_qn[CBM_ROUTE_QN_SIZE];
        char cpath[CBM_SZ_256];
        snprintf(route_qn, sizeof(route_qn), "__route__%s__%s", method ? method : "ANY",
                 cbm_route_canon_path(norm, cpath, sizeof(cpath)));
        char route_props[CBM_SZ_256];
        int rn = method ? snprintf(route_props, sizeof(route_props),
                                   "{\"source\":\"arg_url\",\"method\":\"%s\"}", method)
                        : snprintf(route_props, sizeof(route_props), "{\"source\":\"arg_url\"}");
        int64_t route_id =
            cbm_gbuf_upsert_node(gbuf, "Route", norm, route_qn, "", 0, 0,
                                 cbm_json_props_checked(route_props, rn, sizeof(route_props)));
        char esc_c[CBM_SZ_256];
        char esc_n[CBM_SZ_256];
        cbm_json_escape(esc_c, sizeof(esc_c), call->callee_name);
        cbm_json_escape(esc_n, sizeof(esc_n), norm);
        /* Two CBM_SZ_256 escapes + wrapper (+ verb) overflow CBM_SZ_512, and a
         * cut url_path is exactly what url_path_gen's json_extract chokes on. */
        char eprops[CBM_SZ_1K];
        int en = method ? snprintf(eprops, sizeof(eprops),
                                   "{\"callee\":\"%s\",\"url_path\":\"%s\",\"via\":\"arg_url\","
                                   "\"method\":\"%s\"}",
                                   esc_c, esc_n, method)
                        : snprintf(eprops, sizeof(eprops),
                                   "{\"callee\":\"%s\",\"url_path\":\"%s\",\"via\":\"arg_url\"}",
                                   esc_c, esc_n);
        cbm_gbuf_insert_edge(gbuf, source->id, route_id, "HTTP_CALLS",
                             cbm_json_props_checked(eprops, en, sizeof(eprops)));
        break;
    }
}

/* Extract gRPC service and method from a callee name.
 * Handles patterns like: pb.NewFooServiceClient(conn).GetBar → Foo/GetBar
 * Also: FooServiceGrpc.newBlockingStub(ch).getBar → FooService/getBar */
bool extract_grpc_service_method(const char *callee, char *service, size_t srv_sz, char *method,
                                 size_t meth_sz) {
    service[0] = '\0';
    method[0] = '\0';
    if (!callee) {
        return false;
    }
    /* Find last dot to split service.Method */
    const char *last_dot = strrchr(callee, '.');
    if (!last_dot || !last_dot[SKIP_ONE]) {
        return false;
    }
    snprintf(method, meth_sz, "%s", last_dot + SKIP_ONE);

    /* The service is the segment right before the method: a resolved QN carries
     * the project and package path in front of it, a callee its import alias
     * (upstream 35370fa8). */
    const char *s = last_dot;
    while (s > callee && s[-SKIP_ONE] != '.') {
        s--;
    }
    /* Strip the Go constructor prefix, but keep a name that starts with it
     * (NewCartServiceClient, not NewsServiceClient). */
    if (strncmp(s, "New", CBM_SZ_3) == 0 && s[CBM_SZ_3] >= 'A' && s[CBM_SZ_3] <= 'Z') {
        s += CBM_SZ_3;
    }

    /* Strip the generated-stub/client suffix, preserving the canonical
     * proto-declared service name. The proto service is `<X>Service`; the
     * generated client is `<X>ServiceClient` / `<X>ServiceGrpc`, so we strip
     * only the trailing stub/client token (Client/Stub/Grpc/…), NOT "Service"
     * itself — stripping "ServiceClient" yielded `<X>` and broke cross-repo
     * matching against the `<X>Service` declared name (#294). Longest tokens
     * first so e.g. BlockingStub wins over Stub.
     *
     * A match also serves as the gRPC stub-type signal: we ONLY emit a Route
     * when a recognized suffix is actually present. Without this gate the
     * fallback turned ordinary receiver vars (`_provider.GetGroup`,
     * `_builder.AddSomeService`) into phantom `__grpc__provider/...` Routes
     * that correspond to no .proto anywhere (#294). Python's Servicer is no
     * such suffix: it is the serving side, and what calls it is no client
     * (upstream d96fdba8). */
    snprintf(service, srv_sz, "%.*s", (int)(last_dot - s), s);
    size_t slen = strlen(service);
    static const char *const suffixes[] = {"BlockingStub", "FutureStub", "AsyncStub", "AsyncClient",
                                           "Client",       "Stub",       "Grpc",      NULL};
    bool stripped = false;
    for (const char *const *sfx = suffixes; *sfx; sfx++) {
        size_t flen = strlen(*sfx);
        if (slen > flen && strcmp(service + slen - flen, *sfx) == 0) {
            service[slen - flen] = '\0';
            stripped = true;
            break;
        }
    }

    return stripped && service[0] && method[0];
}

/* Emit GRPC_CALLS edge via gRPC Route node. `target_qn` is the resolved QN, or
 * NULL for a refused guess. False when neither name tells a client and its
 * method (the constructor NewCartServiceClient). */
static bool emit_grpc_edge(cbm_gbuf_t *gbuf, const cbm_gbuf_node_t *source, const CBMCall *call,
                           const cbm_resolution_t *res, const char *target_qn) {
    char service[CBM_SZ_256];
    char method[CBM_SZ_256];
    /* A language engine knows the client's type, and the type names the service:
     * h.cartClient.GetCart resolves to "...CartServiceClient.GetCart" (upstream
     * 3b653d31). A target found by its name alone may be another client's
     * method, so there the text of the call goes first (e.g.,
     * "pb.NewCartServiceClient.GetCart"). */
    bool typed = res->strategy && cbm_str_starts_with(res->strategy, "lsp_");
    const char *first = typed ? target_qn : call->callee_name;
    const char *second = typed ? call->callee_name : target_qn;
    bool named =
        extract_grpc_service_method(first, service, sizeof(service), method, sizeof(method));
    if (named && typed && service[0] >= 'a' && service[0] <= 'z') {
        /* Generated Go's one implementer of the client interface:
         * cartServiceClient for the service CartService. */
        service[0] = (char)(service[0] - 'a' + 'A');
    }
    if (!named &&
        !extract_grpc_service_method(second, service, sizeof(service), method, sizeof(method))) {
        return false;
    }

    char route_qn[CBM_SZ_512];
    snprintf(route_qn, sizeof(route_qn), "__grpc__%s/%s", service, method);

    char route_name[CBM_SZ_512];
    snprintf(route_name, sizeof(route_name), "%s/%s", service, method);

    /* A Route the graph holds already (an update's) may be the .proto's: it
     * keeps its file and lines. */
    const cbm_gbuf_node_t *known = cbm_gbuf_find_by_qn(gbuf, route_qn);
    int64_t route_id = known ? known->id
                             : cbm_gbuf_upsert_node(gbuf, "Route", route_name, route_qn, "", 0, 0,
                                                    "{\"source\":\"grpc\"}");

    /* service/method are sliced out of the callee name / resolved QN (a member
     * expression can carry quotes, e.g. clients["billing"].BillingServiceClient),
     * so both need escaping like the callee itself. */
    char esc_c[CBM_SZ_256];
    char esc_svc[CBM_SZ_512];
    char esc_m[CBM_SZ_512];
    cbm_json_escape(esc_c, sizeof(esc_c), call->callee_name);
    cbm_json_escape(esc_svc, sizeof(esc_svc), service);
    cbm_json_escape(esc_m, sizeof(esc_m), method);
    char props[CBM_SZ_2K];
    int n = snprintf(props, sizeof(props),
                     "{\"callee\":\"%s\",\"service\":\"%s\",\"method\":\"%s\",\"confidence\":%.2f}",
                     esc_c, esc_svc, esc_m, res->confidence);
    cbm_gbuf_insert_edge(gbuf, source->id, route_id, "GRPC_CALLS",
                         cbm_json_props_checked(props, n, sizeof(props)));
    return true;
}

/* Emit GRAPHQL_CALLS edge. Extract operation from first string arg if available. */
static void emit_graphql_edge(cbm_gbuf_t *gbuf, const cbm_gbuf_node_t *source, const CBMCall *call,
                              const cbm_resolution_t *res) {
    /* The Route is keyed by the operation NAME only (upstream 92cb0ec2, #598),
     * never by the operation text:
     *   named operation          -> __graphql__<Name>                  name "<Name>"
     *   anonymous query/mutation/ -> __graphql__<type>__anonymous       name "(anonymous <type>)"
     *   subscription (incl. the `{ ... }` query shorthand)
     *   no GraphQL document      -> __graphql__operation__anonymous    name "(anonymous operation)"
     *   (URL, variable, missing string argument)
     * Keys are bounded by the GraphQL Name grammar and deterministic. */
    const char *op_type = "operation";
    char op_name[CBM_SZ_128];
    bool named = cbm_service_pattern_graphql_operation(call->first_string_arg, &op_type, op_name,
                                                       sizeof(op_name));

    char route_name[CBM_SZ_256];
    char route_qn[CBM_SZ_256];
    if (named) {
        snprintf(route_name, sizeof(route_name), "%s", op_name);
        snprintf(route_qn, sizeof(route_qn), "__graphql__%s", op_name);
    } else {
        snprintf(route_name, sizeof(route_name), "(anonymous %s)", op_type);
        snprintf(route_qn, sizeof(route_qn), "__graphql__%s__anonymous", op_type);
    }

    int64_t route_id = cbm_gbuf_upsert_node(gbuf, "Route", route_name, route_qn, "", 0, 0,
                                            "{\"source\":\"graphql\"}");

    /* Names are GraphQL Name tokens and op_type is a fixed keyword, but the
     * callee is sliced source text: escape everything that is interpolated. */
    char esc_c[CBM_SZ_256];
    char esc_op[CBM_SZ_512];
    cbm_json_escape(esc_c, sizeof(esc_c), call->callee_name);
    cbm_json_escape(esc_op, sizeof(esc_op), route_name);
    char props[CBM_SZ_1K];
    int n = snprintf(props, sizeof(props),
                     "{\"callee\":\"%s\",\"operation\":\"%s\",\"operation_type\":\"%s\","
                     "\"confidence\":%.2f}",
                     esc_c, esc_op, op_type, res->confidence);
    cbm_gbuf_insert_edge(gbuf, source->id, route_id, "GRAPHQL_CALLS",
                         cbm_json_props_checked(props, n, sizeof(props)));
}

/* Emit TRPC_CALLS edge. Extract procedure path from callee chain. */
static void emit_trpc_edge(cbm_gbuf_t *gbuf, const cbm_gbuf_node_t *source, const CBMCall *call,
                           const cbm_resolution_t *res) {
    /* tRPC calls: trpc.user.getById.query() → extract "user.getById" */
    const char *callee = call->callee_name;
    if (!callee) {
        return;
    }
    /* Strip trailing .query/.mutate/.subscribe */
    char proc[CBM_SZ_256];
    snprintf(proc, sizeof(proc), "%s", callee);
    char *last_dot = strrchr(proc, '.');
    if (last_dot && (strcmp(last_dot, ".query") == 0 || strcmp(last_dot, ".mutate") == 0 ||
                     strcmp(last_dot, ".subscribe") == 0 || strcmp(last_dot, ".useQuery") == 0 ||
                     strcmp(last_dot, ".useMutation") == 0)) {
        *last_dot = '\0';
    }
    /* Strip leading trpc. */
    const char *p = proc;
    if (strncmp(p, "trpc.", CBM_SZ_5) == 0) {
        p += CBM_SZ_5;
    }

    char route_qn[CBM_SZ_512];
    snprintf(route_qn, sizeof(route_qn), "__trpc__%s", p);

    int64_t route_id =
        cbm_gbuf_upsert_node(gbuf, "Route", p, route_qn, "", 0, 0, "{\"source\":\"trpc\"}");

    /* The procedure path is sliced from the callee expression and can carry a
     * quoted subscript (trpc["user"].getById.query()). */
    char esc_c[CBM_SZ_256];
    char esc_p[CBM_SZ_512];
    cbm_json_escape(esc_c, sizeof(esc_c), call->callee_name);
    cbm_json_escape(esc_p, sizeof(esc_p), p);
    char props[CBM_SZ_1K];
    int n = snprintf(props, sizeof(props),
                     "{\"callee\":\"%s\",\"procedure\":\"%s\",\"confidence\":%.2f}", esc_c, esc_p,
                     res->confidence);
    cbm_gbuf_insert_edge(gbuf, source->id, route_id, "TRPC_CALLS",
                         cbm_json_props_checked(props, n, sizeof(props)));
}

/* Whether a generated handler calls the server it hands the rpc to:
 * srv.(CartServiceServer).GetCart. That is the serving side of the rpc, also
 * when only the client's method of the same name was found for it. */
static bool grpc_callee_is_server(const char *callee) {
    static const char server[] = "Server)";
    const char *dot = callee ? strrchr(callee, '.') : NULL;
    size_t len = sizeof(server) - SKIP_ONE;
    return dot && (size_t)(dot - callee) > len && strncmp(dot - len, server, len) == 0;
}

bool cbm_pipeline_emit_rpc_edge(cbm_gbuf_t *gbuf, const cbm_gbuf_node_t *source,
                                const CBMCall *call, const cbm_resolution_t *res,
                                cbm_svc_kind_t svc, bool refused_guess) {
    /* Detect gRPC stub method calls by resolved QN.
     * Go pattern: pb.NewCartServiceClient(conn).GetCart(ctx, req)
     * Tree-sitter extracts GetCart as the callee, which resolves to the
     * generated pb interface method (QN contains "ServiceClient"). */
    if (svc == CBM_SVC_NONE && res->qualified_name && !grpc_callee_is_server(call->callee_name) &&
        (strstr(res->qualified_name, "ServiceClient") != NULL ||
         strstr(res->qualified_name, "ServiceGrpc") != NULL)) {
        svc = CBM_SVC_GRPC;
    }
    if (svc == CBM_SVC_GRPC) {
        return emit_grpc_edge(gbuf, source, call, res, refused_guess ? NULL : res->qualified_name);
    }
    if (svc == CBM_SVC_GRAPHQL) {
        emit_graphql_edge(gbuf, source, call, res);
        return true;
    }
    if (svc == CBM_SVC_TRPC) {
        emit_trpc_edge(gbuf, source, call, res);
        return true;
    }
    return false;
}

/* When suppress_plain_calls is true (a TS/JS/TSX weak short-name member-call
 * match, #592/#606), every service classification below still runs — only the
 * plain CALLS fall-through (emit_normal_calls_edge) is skipped. detect_url_in_args
 * and the HTTP/ASYNC/gRPC/GraphQL/tRPC/CONFIG/route branches are unaffected, so
 * a verb-suffix HTTP client (api.patch('/x')), broker, or route registration
 * keeps its edge; only the fabricated project CALLS edge is dropped. */
static void emit_service_edge(cbm_gbuf_t *gbuf, const cbm_gbuf_node_t *source,
                              const cbm_gbuf_node_t *target, const CBMCall *call,
                              const cbm_resolution_t *res, const char *module_qn,
                              const char *project_name, const cbm_registry_t *registry,
                              const cbm_gbuf_t *main_gbuf, const char **imp_keys,
                              const char **imp_vals, int imp_count, bool suppress_plain_calls,
                              CBMLanguage lang) {
    /* An in-graph target's QN starts with the project name, which is not
     * library evidence (upstream cdb7a293). MUST match pass_calls.cpp's
     * emit_classified_edge. */
    cbm_svc_kind_t svc = cbm_service_pattern_match_in_project(
        res->qualified_name, target && target->qualified_name && res->qualified_name &&
                                     strcmp(target->qualified_name, res->qualified_name) == 0
                                 ? project_name
                                 : NULL);
    const char *arg = call->first_string_arg;

    /* Also detect route registration by callee name suffix alone (handles unresolved
     * local variables like app.include_router where QN resolution fails). */
    if (svc == CBM_SVC_NONE && cbm_service_pattern_route_method(call->callee_name) != NULL) {
        svc = CBM_SVC_ROUTE_REG;
    }

    if (svc == CBM_SVC_ROUTE_REG) {
        const char *handler_ref = NULL;
        const char *route_path = find_route_path_in_args(call, &handler_ref, lang);
        if (route_path) {
            emit_route_registration(gbuf, source, call, route_path, handler_ref, module_qn,
                                    registry, main_gbuf, imp_keys, imp_vals, imp_count, lang);
            return;
        }
        /* No path found — fall through to normal CALLS edge */
    }

    bool has_url = (arg && arg[0] != '\0' && (arg[0] == '/' || strstr(arg, "://") != NULL));
    bool has_topic = (arg && arg[0] != '\0' && svc == CBM_SVC_ASYNC && strlen(arg) > PP_ESC_SPACE);

    /* Set when this call already has its HTTP_CALLS edge from the service
     * patterns (typed with the verb its callee names). */
    bool http_edge_emitted = false;
    if ((svc == CBM_SVC_HTTP || svc == CBM_SVC_ASYNC) && (has_url || has_topic)) {
        emit_http_async_service_edge(gbuf, source, call, res, svc, arg);
        http_edge_emitted = svc == CBM_SVC_HTTP;
    } else if (svc == CBM_SVC_CONFIG) {
        emit_config_edge(gbuf, source, target, call, res, arg);
    } else if (!cbm_pipeline_emit_rpc_edge(gbuf, source, call, res, svc, suppress_plain_calls) &&
               !suppress_plain_calls) {
        emit_normal_calls_edge(gbuf, source, target, call, res);
    }

    /* The arg-URL heuristic is for calls no service pattern knows (a local
     * fetch wrapper). On a classified HTTP call it only minted a method-less
     * __route__ANY__ twin of the typed edge, which cross-repo matching then
     * bound to server handlers of any method (upstream 84248535). */
    if (!http_edge_emitted) {
        detect_url_in_args(gbuf, source, call);
    }
}

/* The #725 guard refuses a suffix_match binding across a language boundary,
 * which leaves the callee unresolved. An unresolved callee the route
 * classifier recognises is still a registration: `Route::get('/x', ...)`
 * beside a JS `get`, `app.get('/x', h)` beside a Python `get`. Emit exactly
 * the Route + CALLS + HANDLES that the unresolved-callee (callee_suffix)
 * fallback in resolve_file_calls emits for it, classified by callee name the
 * same way emit_service_edge classifies that fallback, and nothing else: no
 * CALLS edge to the refused target and no URL-argument scan (upstream
 * 124c5e29). Mirrors pass_calls.cpp. */
static void emit_xlang_refused_route(cbm_gbuf_t *gbuf, const cbm_gbuf_node_t *source,
                                     const CBMCall *call, const char *module_qn,
                                     const cbm_registry_t *registry, const cbm_gbuf_t *main_gbuf,
                                     const char **imp_keys, const char **imp_vals, int imp_count,
                                     CBMLanguage lang) {
    if (cbm_service_pattern_route_method(call->callee_name) == NULL) {
        return;
    }
    cbm_svc_kind_t svc = cbm_service_pattern_match(call->callee_name);
    if (svc != CBM_SVC_NONE && svc != CBM_SVC_ROUTE_REG) {
        return;
    }
    const char *handler_ref = NULL;
    const char *route_path = find_route_path_in_args(call, &handler_ref, lang);
    if (route_path) {
        emit_route_registration(gbuf, source, call, route_path, handler_ref, module_qn, registry,
                                main_gbuf, imp_keys, imp_vals, imp_count, lang);
    }
}

/* Find the source node for an edge: enclosing function or file node. */
static const cbm_gbuf_node_t *find_source_node(const cbm_gbuf_t *gbuf, const char *project,
                                               const char *rel, const char *enclosing_qn) {
    const cbm_gbuf_node_t *src = NULL;
    if (enclosing_qn) {
        src = cbm_gbuf_find_by_qn(gbuf, enclosing_qn);
        /* A class-level reference in a directory-module language carries the
         * DIRECTORY module QN, which hits the shared Folder/Project node —
         * attribute to this file's File node instead (#787). */
        if (cbm_pipeline_node_is_dir_container(src)) {
            src = NULL;
        }
    }
    if (!src) {
        char *file_qn = cbm_pipeline_fqn_compute(project, rel, "__file__");
        src = cbm_gbuf_find_by_qn(gbuf, file_qn);
        free(file_qn);
    }
    return src;
}

/* Field type hint resolution for obj.Method() with multiple candidates.
 * Strips C# field prefixes (_ / m_), capitalizes to get type name, and
 * checks if TypeName.Method or ITypeName.Method exists among candidates. */
/* #1927: the hint may only bind a candidate whose OWNING dot-segment (the
 * segment immediately before the method name) EQUALS the hinted type. The old
 * raw strstr() accepted the hinted name anywhere in the QN, so a single-letter
 * receiver (`w.Write()` -> hint "W") matched nearly every candidate (the
 * method name included) and rebound a call whose resolution had already
 * failed to an arbitrary project symbol at PP_FIELD_HINT_CONF. Segment
 * equality keeps the intended variable-named-after-its-type case
 * (`store.Put()` -> `Store.Put`) and picks the candidate whose owner actually
 * carries the name instead of whichever QN contains the letters. */
static bool fth_owner_segment_is(const char *candidate_qn, const char *type_name) {
    const char *last_dot = strrchr(candidate_qn, '.');
    if (!last_dot || last_dot == candidate_qn) {
        return false;
    }
    const char *seg_start = last_dot;
    while (seg_start > candidate_qn && seg_start[-1] != '.') {
        seg_start--;
    }
    size_t seg_len = (size_t)(last_dot - seg_start);
    return seg_len > 0 && strncmp(seg_start, type_name, seg_len) == 0 && type_name[seg_len] == '\0';
}

static void try_field_type_hint(resolve_ctx_t *rc, cbm_resolution_t *res, const char *callee_name,
                                int64_t source_id) {
    if (!res->qualified_name || res->candidate_count <= SKIP_ONE) {
        return;
    }
    const char *dot = strchr(callee_name, '.');
    if (!dot) {
        return;
    }
    size_t plen = (size_t)(dot - callee_name);
    char obj_name[CBM_SZ_256];
    if (plen >= sizeof(obj_name)) {
        return;
    }
    memcpy(obj_name, callee_name, plen);
    obj_name[plen] = '\0';

    const char *type_hint = obj_name;
    if (type_hint[0] == '_') {
        type_hint++;
    }
    if (type_hint[0] == 'm' && type_hint[SKIP_ONE] == '_') {
        type_hint += PP_CSHARP_M_PREFIX_LEN;
    }

    char type_name[CBM_SZ_256];
    snprintf(type_name, sizeof(type_name), "%s", type_hint);
    if (type_name[0] >= 'a' && type_name[0] <= 'z') {
        type_name[0] -= ('a' - 'A');
    }

    char iface_name[CBM_SZ_256];
    snprintf(iface_name, sizeof(iface_name), "I%s", type_name);

    const char *method = dot + SKIP_ONE;
    const char **cands = NULL;
    int cand_count = 0;
    cbm_registry_find_by_name(rc->registry, method, &cands, &cand_count);
    for (int ci = 0; ci < cand_count; ci++) {
        if (fth_owner_segment_is(cands[ci], type_name) ||
            fth_owner_segment_is(cands[ci], iface_name)) {
            const cbm_gbuf_node_t *better = cbm_gbuf_find_by_qn(rc->main_gbuf, cands[ci]);
            if (better && better->id != source_id) {
                res->qualified_name = cands[ci];
                res->confidence = PP_FIELD_HINT_CONF;
                res->strategy = "field_type_hint";
                return;
            }
        }
    }
}

/* Free a strdup'd key stored in the per-file lsp_idx hash table. */
static void lsp_idx_free_key(const char *key, void *value, void *ud) {
    (void)value;
    (void)ud;
    free((char *)key);
}

/* Insert one "caller_qn|name" entry into the per-file LSP index, keeping the
 * highest-confidence resolution per key (matches the linear scan's "best"
 * tie-break). Keys that don't fit the buffer are skipped — see the
 * idx_authoritative note in resolve_file_calls. */
static void lsp_idx_put(CBMHashTable *lsp_idx, const char *caller_qn, const char *name,
                        CBMResolvedCall *rc_e) {
    if (!name || !name[0]) {
        return;
    }
    char key[1024];
    int kn = cbm_pipeline_lsp_key(key, sizeof(key), caller_qn, name, rc_e->source_byte);
    if (kn <= 0 || kn >= (int)sizeof(key)) {
        return;
    }
    CBMResolvedCall *existing = (CBMResolvedCall *)cbm_ht_get(lsp_idx, key);
    if (!existing) {
        /* New entry — strdup so the key outlives the loop body. */
        char *kdup = strdup(key);
        if (kdup) {
            cbm_ht_set(lsp_idx, kdup, rc_e);
        }
    } else if (rc_e->confidence > existing->confidence) {
        /* Update value; reuse stored key pointer to avoid leak. */
        const char *skey = cbm_ht_get_key(lsp_idx, key);
        if (skey) {
            cbm_ht_set(lsp_idx, skey, rc_e);
        }
    }
}

/* One file's field-owner index, built on first use and shared by the
 * cross-LSP eligibility check and the call, usage and read/write resolvers.
 * Rebuilt when the cross-file pass has appended rows since. */
struct pp_field_index_t {
    cbm_pipeline_lsp_field_index_t index = {};
    const CBMResolvedCall *items = nullptr;
    int count = -1;
    bool ready = false;
    pp_field_index_t() = default;
    pp_field_index_t(const pp_field_index_t &) = delete;
    pp_field_index_t &operator=(const pp_field_index_t &) = delete;
    ~pp_field_index_t() {
        cbm_pipeline_lsp_field_index_free(&index);
    }
    /* NULL when the index could not be allocated: lookups scan the rows. */
    const cbm_pipeline_lsp_field_index_t *get(const CBMResolvedCallArray *arr) {
        if (count != arr->count || items != arr->items) {
            cbm_pipeline_lsp_field_index_free(&index);
            ready = cbm_pipeline_lsp_field_index_build(arr, &index);
            items = arr->items;
            count = arr->count;
        }
        return ready ? &index : nullptr;
    }
};

/* ── Go: calls on a type or package outside the project (upstream 87826359) ── */

enum { GO_SITE_SHIFT = 32 };

void cbm_pipeline_go_sites_free(cbm_pipeline_go_sites_t *sites) {
    free(sites->keys);
    *sites = {};
}

/* Without memory for it the index stays empty: no row speaks, every guess stays. */
static void go_sites_build(cbm_pipeline_go_sites_t *sites, const CBMResolvedCallArray *rows) {
    sites->built = true;
    if (rows->count <= 0) {
        return;
    }
    sites->keys = (uint64_t *)malloc((size_t)rows->count * sizeof(uint64_t));
    if (!sites->keys) {
        return;
    }
    for (int i = 0; i < rows->count; i++) {
        const CBMResolvedCall *row = &rows->items[i];
        if (row->source_byte && row->caller_qn && row->callee_qn && row->strategy) {
            sites->keys[sites->count++] =
                ((uint64_t)row->source_byte << GO_SITE_SHIFT) | (uint32_t)i;
        }
    }
    std::sort(sites->keys, sites->keys + sites->count);
}

/* Splits the package off the QN an LSP row gives the call: the callee without
 * its name, and for a method without the receiver type, left in `type`. False
 * for a row that names no package: an unknown receiver, or a type kept as
 * source text ("cache.Ref[T]", "func(a A) (*b.B"). */
static bool go_row_package(const CBMResolvedCall *row, char *package, size_t size,
                           const char **type) {
    bool unresolved = strcmp(row->strategy, "lsp_unresolved") == 0;
    const char *how = unresolved ? row->reason : row->strategy;
    if (!how) {
        return false;
    }
    /* An interface's method is as much an answer about the receiver's type as a
     * concrete one. */
    bool method = unresolved ? strcmp(how, "method_not_found") == 0
                             : strcmp(how, "lsp_type_dispatch") == 0 ||
                                   cbm_str_starts_with(how, "lsp_interface_");
    if ((!method && strcmp(how, unresolved ? "symbol_not_in_registry" : "lsp_direct") != 0) ||
        strlen(row->callee_qn) >= size || strpbrk(row->callee_qn, "[](){}* ")) {
        return false;
    }
    snprintf(package, size, "%s", row->callee_qn);
    *type = NULL;
    for (int cut = method ? PAIR_LEN : SKIP_ONE; cut > 0; cut--) {
        char *dot = strrchr(package, '.');
        if (!dot || strchr(dot, '/')) {
            return false;
        }
        *dot = '\0';
        *type = dot + SKIP_ONE;
    }
    return true;
}

/* Whether an import path ends in a directory of the project: without a go.mod
 * nothing else tells that "example.com/shop/lib/store" is its lib/store. */
static bool go_path_ends_in_project_dir(const char *path, const cbm_gbuf_t *gbuf,
                                        const char *project_name) {
    for (const char *slash = strchr(path, '/'); slash; slash = strchr(slash + SKIP_ONE, '/')) {
        char buf[CBM_SZ_1K];
        const char *qn =
            cbm_stem_marks_folder_qn(NULL, project_name, slash + SKIP_ONE, buf, sizeof(buf));
        if (qn && cbm_gbuf_find_by_qn(gbuf, qn)) {
            return true;
        }
    }
    return false;
}

/* Whether the package one row names is outside the project. */
static bool go_row_foreign(const CBMResolvedCall *row, const char *package, const char *type,
                           const CBMImportArray *imports, const char **imp_keys, int imp_count,
                           const cbm_registry_t *registry, const cbm_gbuf_t *gbuf,
                           const char *project_name) {
    size_t project_len = strlen(project_name);
    if (strncmp(package, project_name, project_len) == 0 &&
        (package[project_len] == '.' || package[project_len] == '\0')) {
        /* A type of this project, or one another file of it names through an
         * import, spelled "<that file's package>.<alias>.<Type>": the alias may
         * lead to a project package, so the type's name decides. */
        return !cbm_gbuf_find_by_qn(gbuf, package) && !cbm_registry_has_type_named(registry, type);
    }
    const char *path = cbm_go_external_import_path(package, imports, imp_keys, imp_count,
                                                   cbm_pipeline_get_pkgmap());
    if (path && !go_path_ends_in_project_dir(path, gbuf, project_name)) {
        return true;
    }
    /* Where the path does not tell, a method is still foreign when the project
     * has no type named like its receiver. */
    bool method = row->callee_qn[strlen(package) + SKIP_ONE + strlen(type)] == '.';
    return method && !cbm_registry_has_type_named(registry, type);
}

bool cbm_pipeline_go_name_guess_foreign(cbm_pipeline_go_sites_t *sites,
                                        const CBMResolvedCallArray *rows, const CBMCall *call,
                                        const char *strategy, const CBMImportArray *imports,
                                        const char **imp_keys, int imp_count,
                                        const cbm_registry_t *registry, const cbm_gbuf_t *gbuf,
                                        const char *project_name) {
    bool by_import = strategy && cbm_str_starts_with(strategy, "import_map");
    if (!strategy ||
        (!by_import && strcmp(strategy, "unique_name") != 0 &&
         strcmp(strategy, "same_module") != 0) ||
        !call->is_method || !call->enclosing_func_qn || !call->source_byte) {
        return false;
    }
    const char *leaf = cbm_pipeline_call_callee_leaf(call->callee_name);
    if (!leaf) {
        return false;
    }
    if (!sites->built) {
        go_sites_build(sites, rows);
    }
    uint64_t site = (uint64_t)call->source_byte << GO_SITE_SHIFT;
    const uint64_t *end = sites->keys + sites->count;
    bool foreign = false;
    for (const uint64_t *key = std::lower_bound((const uint64_t *)sites->keys, end, site);
         key != end && (*key >> GO_SITE_SHIFT) == call->source_byte; key++) {
        const CBMResolvedCall *row = &rows->items[(uint32_t)*key];
        char package[CBM_SZ_1K];
        const char *type = NULL;
        if (strcmp(row->caller_qn, call->enclosing_func_qn) != 0 ||
            strcmp(cbm_lsp_bare_segment(row->callee_qn), leaf) != 0) {
            continue;
        }
        if (by_import) {
            /* The operand is a local, not the import whose name it has. */
            if (!row->reason || strcmp(row->reason, "unknown_receiver_type") != 0) {
                return false;
            }
            foreign = true;
            continue;
        }
        if (!go_row_package(row, package, sizeof(package), &type)) {
            continue;
        }
        if (!go_row_foreign(row, package, type, imports, imp_keys, imp_count, registry, gbuf,
                            project_name)) {
            return false;
        }
        foreign = true;
    }
    return foreign;
}

/* Resolve calls for one file and emit CALLS/HTTP_CALLS/ASYNC_CALLS edges. */
static void resolve_file_calls(resolve_ctx_t *rc, resolve_worker_state_t *ws, CBMFileResult *result,
                               const char *rel, const char *module_qn, const char **imp_keys,
                               const char **imp_vals, int imp_count, CBMLanguage lang,
                               pp_field_index_t *fidx) {
    cbm_materialize_deferred_cpp_operators(result);
    /* Build a per-file hash index of resolved_calls keyed by
     * "caller_qn|callee_short" for O(1) lookup. cbm_pipeline_find_lsp_
     * resolution would otherwise do an O(N) linear scan over
     * resolved_calls for EACH of result->calls.count calls — the
     * dominant cost in parallel_resolve on kubernetes (~50s of pure
     * scanning). On insert, keep the highest-confidence entry per key
     * (matches the original "best" tie-break). Skip the build entirely
     * when there are no calls (nothing to look up) or no resolved
     * entries (lookups would all miss). */
    CBMHashTable *lsp_idx = NULL;
    if (result->calls.count > 0 && result->resolved_calls.count > 0) {
        /* x2 for the reason-alias keys below, so the table stays sparse. */
        lsp_idx = cbm_ht_create((uint32_t)result->resolved_calls.count * 4u + 16u);
        if (lsp_idx) {
            for (int i = 0; i < result->resolved_calls.count; i++) {
                CBMResolvedCall *rc_e = &result->resolved_calls.items[i];
                if (!rc_e->caller_qn || !rc_e->callee_qn ||
                    (rc_e->confidence < CBM_LSP_CONFIDENCE_FLOOR &&
                     !cbm_pipeline_rust_external_row(rc_e))) {
                    continue;
                }
                /* cbm_lsp_bare_segment, NOT strrchr('.'): the matcher splits on
                 * '.', '::' and '->', and the authoritative-index optimization
                 * requires the two to key identically (a C++ `Ns::f` callee_qn
                 * keyed on the whole string would never match the lookup's
                 * `f`). */
                const char *short_name = cbm_lsp_bare_segment(rc_e->callee_qn);
                lsp_idx_put(lsp_idx, rc_e->caller_qn, short_name, rc_e);
                /* Reason-gated strategies join on the TEXTUAL callee stashed in
                 * `reason`, not on the callee_qn tail (lsp_resolve.h,
                 * cbm_lsp_strategy_matches_on_reason). The lookup below keys on
                 * the call site's textual leaf, so index those entries under
                 * that name too — otherwise the lookup misses and, because the
                 * index is authoritative (no linear rescan), the resolution is
                 * dropped entirely. That silently lost every func-ptr /
                 * destructor / dict-dispatch / method-ref / php-dynamic /
                 * import-alias override on the parallel path. */
                if (rc_e->reason && cbm_lsp_strategy_matches_on_reason(rc_e->strategy)) {
                    const char *reason_leaf = cbm_lsp_bare_segment(rc_e->reason);
                    if (reason_leaf && strcmp(reason_leaf, short_name) != 0) {
                        lsp_idx_put(lsp_idx, rc_e->caller_qn, reason_leaf, rc_e);
                    }
                }
            }
        }
    }

    cbm_pipeline_go_sites_t go_sites = {};
    for (int c = 0; c < result->calls.count; c++) {
        CBMCall *call = &result->calls.items[c];
        if (!call->callee_name) {
            continue;
        }
        uint64_t _rc_t0 = extract_now_ns();
        const cbm_gbuf_node_t *source_node =
            find_source_node(rc->main_gbuf, rc->project_name, rel, call->enclosing_func_qn);
        atomic_fetch_add_explicit(&rc->time_ns_rc_source, extract_now_ns() - _rc_t0,
                                  memory_order_relaxed);
        if (!source_node) {
            continue;
        }

        /* LSP-resolved calls take precedence over registry textual matching.
         * Same helper + same CBM_LSP_CONFIDENCE_FLOOR as the sequential
         * pipeline (pass_calls.c) — both paths must admit the same set of
         * LSP overrides so a project doesn't get different attributions
         * depending on whether parallel mode kicked in. Unique-tail
         * fallbacks are JVM-only (see cbm_pipeline_lsp_allow_tail_match). */
        bool allow_tail = cbm_pipeline_lsp_allow_tail_match(lang);
        cbm_resolution_t res = {0};
        const CBMResolvedCall *lsp = NULL;
        bool idx_authoritative = false;
        _rc_t0 = extract_now_ns();
        if (lsp_idx && call->enclosing_func_qn) {
            const char *call_leaf = cbm_pipeline_call_callee_leaf(call->callee_name);
            char key[1024];
            int kn = call_leaf ? cbm_pipeline_lsp_key(key, sizeof(key), call->enclosing_func_qn,
                                                      call_leaf, call->source_byte)
                               : -1;
            if (kn > 0 && kn < (int)sizeof(key)) {
                lsp = (const CBMResolvedCall *)cbm_ht_get(lsp_idx, key);
                if (!lsp && call->source_byte) {
                    cbm_pipeline_lsp_key(key, sizeof(key), call->enclosing_func_qn, call_leaf, 0);
                    lsp = (const CBMResolvedCall *)cbm_ht_get(lsp_idx, key);
                }
                /* The index and the linear scan share the exact same match
                 * rule (caller_qn + callee short-name + confidence floor),
                 * and key equality implies equal key length — so any entry
                 * the build skipped for key overflow would make THIS key
                 * overflow too. A fitting key that misses the index misses
                 * the linear scan as well; skip it. The per-miss fallback
                 * scan was O(calls × resolved_calls) per file — the bulk of
                 * resolve_calls time on C++ repos (8s CPU on rocksdb). */
                // JVM source roots can produce different caller prefixes. An
                // exact-key miss cannot rule out the shared unique class/method
                // fallback used by the sequential resolver.
                idx_authoritative = !allow_tail;
            }
        }
        if (!lsp && !idx_authoritative) {
            /* Index unavailable (alloc failure) or the key overflowed —
             * fall back to the linear scan. Semantics identical. */
            lsp = cbm_pipeline_find_lsp_resolution(&result->resolved_calls, call, allow_tail);
        }
        atomic_fetch_add_explicit(&rc->time_ns_rc_lsp_lookup, extract_now_ns() - _rc_t0,
                                  memory_order_relaxed);
        _rc_t0 = extract_now_ns();
        const cbm_gbuf_node_t *lsp_target = NULL;
        if (lsp) {
            /* Canonicalise to the gbuf node's QN so res.qualified_name matches
             * the gbuf even when the cross-file fallback had to prefix the
             * project name. */
            lsp_target = cbm_pipeline_lsp_target_node(rc->main_gbuf, rc->project_name,
                                                      lsp->callee_qn, allow_tail);
            if (lsp_target) {
                res.qualified_name = lsp_target->qualified_name;
                res.strategy = lsp->strategy ? lsp->strategy : "lsp_override";
                res.confidence = (double)lsp->confidence;
                res.candidate_count = 1;
                ws->lsp_overrides++;
            }
        }
        /* #1085: fall back to the registry resolver whenever the LSP did not
         * yield a gbuf-resolvable target — whether no LSP resolution existed,
         * OR the LSP was confident but its callee_qn isn't a node in the gbuf
         * (the JSX-via-tsconfig-alias case: the TS LSP resolves the element
         * ref to an alias-path QN that never matches a def node, so lsp_target
         * is NULL). The old `else` ran the registry ONLY when lsp was null, so
         * an LSP-with-unresolvable-target dropped the edge outright — silently
         * losing every alias-imported JSX component edge on the parallel path
         * (~21% of a Next.js call graph) while the sequential pass, which falls
         * THROUGH to the registry here, kept them. This restores seq/parallel
         * parity via the import_map / unique_name resolution. */
        if (call->requires_typed_resolution && (!res.qualified_name || !res.qualified_name[0])) {
            continue;
        }
        /* #2053: a Rust call the LSP placed on an EXTERNAL symbol (std's
         * Path::join, a seeded crate API) is resolved — it just has no graph
         * node. The textual registry would bind it to a same-named project
         * method instead, so it must not run for such a row. Mirrors
         * pass_calls.cpp; the service fallbacks below still see the call. */
        bool rust_external = !lsp_target && cbm_pipeline_rust_external_call(
                                                lang, lsp, call, rc->main_gbuf, rc->project_name,
                                                rel, imp_keys, imp_count);
        bool external = rust_external ||
                        (lsp && cbm_pipeline_cpp_std_target(lang, lsp->strategy, lsp->callee_qn));
        /* #1186: a PHP call on a vendor type, and a Python request on an HTTP
         * library's client, takes the LSP result or no target. Mirrors
         * pass_calls.cpp. */
        bool external_receiver = !lsp_target && cbm_pipeline_lsp_external_receiver(lsp);
        bool vendor_call = (lang == CBM_LANG_PHP && cbm_pipeline_php_vendor_call(result, call)) ||
                           external_receiver;
        if ((!res.qualified_name || !res.qualified_name[0]) && !external && !vendor_call) {
            /* Python LEGB fallback first (#1548; MUST match pass_calls.cpp). */
            char tscope[CBM_SZ_1K];
            res = cbm_registry_resolve_call_site(
                rc->registry, call, &result->imports, rc->project_name, module_qn, imp_keys,
                imp_vals, imp_count, lang,
                cbm_pipeline_caller_test_scope(source_node, rc->project_name, rel, lang, tscope,
                                               sizeof(tscope)));
            if (cbm_pipeline_rust_own_crate_miss(lang, lsp, rc->project_name, res.qualified_name,
                                                 res.strategy)) {
                res = {};
            }
        }
        atomic_fetch_add_explicit(&rc->time_ns_rc_resolve, extract_now_ns() - _rc_t0,
                                  memory_order_relaxed);

        _rc_t0 = extract_now_ns();
        /* Not for Go (upstream e554a2ab): the hint matches the capitalized
         * receiver VARIABLE name against candidate QNs (`t.Run` -> any
         * `...T.Run`), with no type evidence. The sequential resolver has no
         * such step, so for Go it produced parallel-only edges (par/seq CALLS
         * diverged), and the Go selector guard could not see them as the weak
         * pick they are. A typed field call resolves through the Go LSP. Nor for
         * a receiver proven to be outside the project. */
        if (lang != CBM_LANG_GO && !external_receiver && !rust_external) {
            try_field_type_hint(rc, &res, call->callee_name, source_node->id);
        }
        atomic_fetch_add_explicit(&rc->time_ns_rc_hint, extract_now_ns() - _rc_t0,
                                  memory_order_relaxed);

        /* Perl call-graph noise guard (#476), mirroring the sequential pass
         * (pass_calls.c). Perl has no LSP resolver; for builtins (push/shift/
         * keys/...) and method calls ($obj->m, unresolved receiver), suppress
         * only WEAK cross-file short-name matches and keep the high-confidence
         * same_module / import_map strategies so a genuine same-file or
         * imported call to a builtin-named sub still resolves. Placed after the
         * field-type hint so a hint cannot re-introduce a suppressed edge.
         * Gated to Perl — other languages are unaffected. */
        if (cbm_perl_suppress_generic_match(lang == CBM_LANG_PERL, call->is_method,
                                            call->callee_name, res.strategy)) {
            continue;
        }

        /* Dynamic-language weak-member suppression (#592/#606/#1276). The
         * receiver-aware guard must NOT drop this call here: doing so would also
         * skip the #523 callee-name service bypass below, emit_service_edge's
         * route/gRPC/config branches, and its detect_url_in_args
         * (which classifies verb-suffix HTTP clients like api.patch('/x')).
         * Instead, defer to the emit path and suppress ONLY the plain-CALLS
         * fall-through (emit_normal_calls_edge), so every service edge stays
         * main-identical by construction. res.strategy may carry an lsp_* value
         * here (LSP-resolved calls keep res through this point); the helper's
         * EXPLICIT drop-list leaves lsp_ts_method / lsp_cross untouched.
         * cbm_suppress_weak_call owns the language set, shared with
         * pass_calls.cpp. */
        bool drop_plain_call =
            cbm_suppress_weak_call(lang, call, res.strategy) ||
            /* Go selector guard (#1906) -- see pass_calls.cpp. */
            cbm_go_suppress_weak_method_match(lang == CBM_LANG_GO, call->is_method, res.strategy,
                                              res.confidence) ||
            /* Go call on a foreign type or package -- MUST match
             * pass_calls.cpp exactly. */
            (lang == CBM_LANG_GO &&
             cbm_pipeline_go_name_guess_foreign(&go_sites, &result->resolved_calls, call,
                                                res.strategy, &result->imports, imp_keys, imp_count,
                                                rc->registry, rc->main_gbuf, rc->project_name)) ||
            /* Import-binding suppression (#2127) -- see pass_calls.cpp; this
             * gate MUST stay identical to the one there. */
            (lang == CBM_LANG_PYTHON &&
             cbm_suppress_weak_import_bound_call(true, true, res.strategy) &&
             cbm_python_import_binding_contradicts(&result->imports, call->callee_name,
                                                   res.qualified_name, rc->main_gbuf,
                                                   rc->project_name, rel)) ||
            /* External-import shadow (#1355) -- see pass_calls.cpp; this
             * gate MUST stay identical to the one there. */
            cbm_suppress_external_import_call(lang, call->callee_name, res.strategy,
                                              &result->imports, imp_keys, imp_count) ||
            /* Same-module bound-receiver suppression (#1128) -- see pass_calls.cpp;
             * the language list is inside the helper, so the two cannot drift. */
            cbm_suppress_same_module_bound_receiver(
                lang, call->is_method, call->callee_name, res.qualified_name, res.strategy,
                &result->imports, call->receiver_is_amd_dependency) ||
            /* PHP unindexed receiver class (#606) -- MUST match
             * pass_calls.cpp exactly. */
            (lang == CBM_LANG_PHP && cbm_suppress_weak_member_match(true, true, res.strategy) &&
             cbm_pipeline_php_receiver_type_unindexed(&result->resolved_calls, call, rc->registry));

        /* Service-pattern HTTP/ASYNC client call (`requests.get(url)`): the
         * service signal lives in the callee_name. The registry can mis-resolve
         * it to a spurious builtin short-name match (`requests.get` ->
         * `builtins.dict.get` via "get"), which is non-empty and not an HTTP
         * pattern, so the resolved-QN service checks below miss it and the call
         * is dropped. Detect it on the callee_name FIRST so the HTTP_CALLS/
         * ASYNC_CALLS edge is emitted regardless (target is a synthesized route
         * node, not the unindexed library). Mirrors pass_calls.c. (#523) */
        /* A PHP call on a proven vendor class is classified by that class
         * (#1186): it skipped the registry above, so the route-verb fallback
         * would otherwise mint a route registration for
         * `GuzzleClient::get('/x')`. MUST match pass_calls.cpp. */
        cbm_svc_kind_t csvc;
        const char *svc_name =
            cbm_pipeline_service_name(call, lsp_target ? NULL : lsp, rust_external, &csvc);
        if (csvc == CBM_SVC_HTTP || csvc == CBM_SVC_ASYNC) {
            const char *cu = call->first_string_arg;
            bool chas_url = cu && cu[0] != '\0' &&
                            (cu[0] == '/' || strstr(cu, "://") != NULL ||
                             (csvc == CBM_SVC_ASYNC && strlen(cu) > PP_ESC_SPACE));
            if (chas_url) {
                cbm_resolution_t svc_res = {.qualified_name = svc_name,
                                            .strategy = "service_pattern",
                                            .confidence = PP_HALF_CONF};
                emit_service_edge(ws->local_edge_buf, source_node, source_node, call, &svc_res,
                                  module_qn, rc->project_name, rc->registry, rc->main_gbuf,
                                  imp_keys, imp_vals, imp_count, false, lang);
                continue;
            }
        }

        if (!res.qualified_name || res.qualified_name[0] == '\0') {
            if (!lsp_target && cbm_pipeline_rust_not_a_route(lang, lsp, rc->project_name, csvc)) {
                /* A function of another crate that registers no route: a map's
                 * `get("/etc/hosts")` names neither a route nor a request. The
                 * URL of a proven client request may still sit in another
                 * argument. */
                if (csvc == CBM_SVC_HTTP) {
                    detect_url_in_args(ws->local_edge_buf, source_node, call);
                }
            } else if (cbm_service_pattern_route_method(call->callee_name) != NULL) {
                cbm_resolution_t fake_res = {.qualified_name = call->callee_name,
                                             .strategy = "callee_suffix",
                                             .confidence = PP_HALF_CONF};
                /* The target here is the SOURCE itself (nothing resolved), so
                 * the plain-CALLS fall-through for a route-verb call without a
                 * route path (`cache.get(key)`, `windows.Handle(h)`) would be
                 * a fabricated self-call. That holds for every such call, not
                 * only #2053's LSP-external Rust calls and #1186's PHP vendor
                 * calls, and the sequential pass never emits one: suppress it
                 * always; route / HTTP / service classification is unchanged
                 * (upstream 42a93202's hunk). */
                emit_service_edge(ws->local_edge_buf, source_node, source_node, call, &fake_res,
                                  module_qn, rc->project_name, rc->registry, rc->main_gbuf,
                                  imp_keys, imp_vals, imp_count, true, lang);
            } else if (cbm_service_pattern_is_global_fetch(call->callee_name)) {
                /* Native `fetch()` (#856): only the global API once resolution
                 * has failed to find a local/imported `fetch`. Call the low-level
                 * emitter directly — emit_service_edge re-derives its own kind
                 * from res->qualified_name via cbm_service_pattern_match, which
                 * "fetch" deliberately never matches (mirrors pass_calls.c). */
                const char *u = call->first_string_arg;
                if (u && u[0] != '\0' && (u[0] == '/' || strstr(u, "://") != NULL)) {
                    cbm_resolution_t fake_res = {.qualified_name = call->callee_name,
                                                 .strategy = "service_pattern",
                                                 .confidence = PP_HALF_CONF};
                    emit_http_async_service_edge(ws->local_edge_buf, source_node, call, &fake_res,
                                                 CBM_SVC_HTTP, u);
                }
            }
            continue;
        }
        /* Reuse lsp_target as target_node when LSP resolved — avoids a
         * second cbm_gbuf_find_by_qn lookup. try_field_type_hint may have
         * upgraded res.qualified_name to a different candidate, in which
         * case we must re-resolve. */
        _rc_t0 = extract_now_ns();
        const cbm_gbuf_node_t *target_node;
        if (lsp_target && res.qualified_name == lsp_target->qualified_name) {
            target_node = lsp_target;
        } else {
            target_node = cbm_gbuf_find_by_qn(rc->main_gbuf, res.qualified_name);
        }
        atomic_fetch_add_explicit(&rc->time_ns_rc_target, extract_now_ns() - _rc_t0,
                                  memory_order_relaxed);
        /* #725: same guard as the sequential twin in pass_calls.cpp — no
         * suffix_match CALLS edge across a language boundary, and no textual Go
         * match onto a struct Field node. Placed BEFORE the external-client
         * bypass below, which only fires when target_node is NULL and so cannot
         * reach this case (a self-edge target skips emission either way). */
        if (target_node && cbm_suppress_call_target(lang, target_node, res.strategy)) {
            /* A route registration behind a refused cross-language binding
             * still gets its Route (upstream 124c5e29). */
            if (source_node->id != target_node->id &&
                cbm_suppress_cross_language_suffix_match(lang, target_node->file_path,
                                                         res.strategy)) {
                emit_xlang_refused_route(ws->local_edge_buf, source_node, call, module_qn,
                                         rc->registry, rc->main_gbuf, imp_keys, imp_vals, imp_count,
                                         lang);
            }
            continue;
        }
        if (target_node && source_node->id != target_node->id &&
            cbm_go_suppress_bare_init_bind(lang == CBM_LANG_GO, call->is_method, call->callee_name,
                                           res.strategy, target_node->label)) {
            /* Same guard as pass_calls.cpp: a bare Go `init` is a local name,
             * never a package init or a method found by name alone. */
            continue;
        }
        if (target_node && source_node->id != target_node->id &&
            cbm_go_suppress_non_test_to_test(lang, rel, target_node->file_path, res.strategy)) {
            /* Same guard as pass_calls.cpp: no Go file outside the tests calls a
             * definition of a _test.go file. */
            emit_xlang_refused_route(ws->local_edge_buf, source_node, call, module_qn, rc->registry,
                                     rc->main_gbuf, imp_keys, imp_vals, imp_count, lang);
            continue;
        }
        /* Same guard as pass_calls.cpp: a C++ call whose name alone found a
         * member of a class the caller is provably no part of. */
        if (target_node && target_node != lsp_target && source_node->id != target_node->id &&
            cbm_cpp_suppress_foreign_member_call(rc->main_gbuf, lang, module_qn, call->callee_name,
                                                 source_node, target_node, res.strategy)) {
            continue;
        }
        /* A textual resolution that landed on a struct Field: refused across
         * languages and for a bare C call; a C/C++ member call takes the Field
         * its object's type names, and with an untyped object only a member
         * name the project holds exactly once. Twin of pass_calls.cpp
         * resolve_single_call, which runs this only after the LSP join missed,
         * hence the lsp_target guard. */
        if (target_node && target_node != lsp_target && source_node->id != target_node->id) {
            cbm_field_call_policy_t field_policy = cbm_call_onto_field_policy(
                lang, call->callee_name, target_node->label, target_node->file_path);
            if (field_policy == CBM_FIELD_CALL_DROP) {
                continue;
            }
            if (field_policy == CBM_FIELD_CALL_BY_OWNER) {
                bool typed = false;
                target_node = cbm_pipeline_c_member_call_field(
                    &result->field_refs, fidx->get(&result->field_refs), rc->main_gbuf,
                    rc->project_name, call->enclosing_func_qn, call->callee_name, &typed);
                if (!target_node && !typed) {
                    const char *only = cbm_registry_unique_field_qn(
                        rc->registry, cbm_lsp_bare_segment(call->callee_name));
                    target_node = only ? cbm_gbuf_find_by_qn(rc->main_gbuf, only) : NULL;
                }
                if (!target_node || source_node->id == target_node->id) {
                    continue;
                }
                res.qualified_name = target_node->qualified_name;
                res.strategy = typed ? "lsp_field_access" : "unique_name";
            }
        }
        if (target_node && source_node->id != target_node->id &&
            cbm_java_suppress_call_to_data_member(lang == CBM_LANG_JAVA, target_node->label)) {
            /* Same guard as pass_calls.cpp — a Java call never targets a
             * Variable or a Field, whether the LSP or the registry found it
             * (upstream f4c89711, 321dcb63). */
            continue;
        }
        if (!target_node || source_node->id == target_node->id) {
            /* HTTP/ASYNC calls to an EXTERNAL client library (`requests.get(url)`)
             * resolve to an unindexed QN (target_node == NULL), but their edge
             * target is a synthesized route node, not the library — emit them
             * anyway so cross-repo matching has an HTTP_CALLS edge to work with
             * (#523). Mirrors the sequential resolve_single_call bypass. */
            cbm_svc_kind_t psvc = cbm_service_pattern_match(res.qualified_name);
            if ((psvc == CBM_SVC_HTTP || psvc == CBM_SVC_ASYNC) && !target_node) {
                const char *u = call->first_string_arg;
                bool url_or_topic = u && u[0] != '\0' &&
                                    (u[0] == '/' || strstr(u, "://") != NULL ||
                                     (psvc == CBM_SVC_ASYNC && strlen(u) > PP_ESC_SPACE));
                if (url_or_topic) {
                    emit_service_edge(ws->local_edge_buf, source_node, NULL, call, &res, module_qn,
                                      rc->project_name, rc->registry, rc->main_gbuf, imp_keys,
                                      imp_vals, imp_count, false, lang);
                    ws->calls_resolved++;
                }
            }
            continue;
        }
        _rc_t0 = extract_now_ns();
        emit_service_edge(ws->local_edge_buf, source_node, target_node, call, &res, module_qn,
                          rc->project_name, rc->registry, rc->main_gbuf, imp_keys, imp_vals,
                          imp_count, drop_plain_call, lang);
        atomic_fetch_add_explicit(&rc->time_ns_rc_emit, extract_now_ns() - _rc_t0,
                                  memory_order_relaxed);
        ws->calls_resolved++;
    }
    cbm_pipeline_go_sites_free(&go_sites);
    if (lsp_idx) {
        cbm_ht_foreach(lsp_idx, lsp_idx_free_key, NULL);
        cbm_ht_free(lsp_idx);
    }
}

/* Resolve usages for one file. */
static void resolve_file_usages(resolve_ctx_t *rc, resolve_worker_state_t *ws,
                                CBMFileResult *result, const char *rel, const char *module_qn,
                                const char **imp_keys, const char **imp_vals, int imp_count,
                                CBMLanguage lang, pp_field_index_t *fidx) {
    cbm_lang_memo_t lang_memo = {};
    const cbm_pipeline_lsp_field_index_t *field_index =
        result->field_refs.count > 0 ? fidx->get(&result->field_refs) : nullptr;
    for (int u = 0; u < result->usages.count; u++) {
        CBMUsage *usage = &result->usages.items[u];
        if (!usage->ref_name) {
            continue;
        }
        const cbm_gbuf_node_t *src =
            find_source_node(rc->main_gbuf, rc->project_name, rel, usage->enclosing_func_qn);
        if (!src) {
            continue;
        }
        /* A C member name binds through the type of its object, published by
         * the C LSP as field-owner rows (result->field_refs); an object the LSP
         * could not type binds only a member name the project holds exactly
         * once. The bare member name must never reach the short-name registry
         * below. Twin of pass_usages.cpp resolve_usage_edges. */
        if (cbm_c_member_binds_by_owner(lang == CBM_LANG_C, usage->is_member_access)) {
            cbm_pipeline_lsp_field_cursor_t owners = cbm_pipeline_lsp_field_cursor(
                &result->field_refs, field_index, usage->enclosing_func_qn, usage->ref_name);
            char member_esc[CBM_SZ_256];
            cbm_json_escape(member_esc, sizeof(member_esc), usage->ref_name);
            char member_props[CBM_SZ_512];
            int mn =
                snprintf(member_props, sizeof(member_props), "{\"callee\":\"%s\"}", member_esc);
            const char *mprops = cbm_json_props_checked(member_props, mn, sizeof(member_props));
            const CBMResolvedCall *owner;
            bool typed = false;
            while ((owner = cbm_pipeline_lsp_field_next(&owners)) != NULL) {
                typed = true;
                const cbm_gbuf_node_t *field =
                    cbm_pipeline_lsp_field_node(rc->main_gbuf, rc->project_name, owner);
                if (!field || field->id == src->id) {
                    continue;
                }
                cbm_gbuf_insert_edge(ws->local_edge_buf, src->id, field->id, "USAGE", mprops);
                ws->usages_resolved++;
            }
            if (!typed) {
                const char *only = cbm_registry_unique_field_qn(rc->registry, usage->ref_name);
                const cbm_gbuf_node_t *field =
                    only ? cbm_gbuf_find_by_qn(rc->main_gbuf, only) : NULL;
                if (field && field->id != src->id &&
                    !cbm_suppress_cross_language_ref(lang, field->file_path)) {
                    cbm_gbuf_insert_edge(ws->local_edge_buf, src->id, field->id, "USAGE", mprops);
                    ws->usages_resolved++;
                }
            }
            continue;
        }
        /* SQL usages are FROM/JOIN LINEAGE refs and may bind Table/View targets
         * (cbm_registry_resolve_lineage); every other language resolves through
         * the default variant, whose central relation veto keeps same-named
         * code identifiers out of the lineage layer.
         * MUST mirror the sequential twin in pass_usages.cpp exactly. */
        /* #1186: a PHP name imported from a vendor namespace is not the
         * same-named project symbol. Mirrors pass_usages.cpp. */
        if (lang == CBM_LANG_PHP && cbm_pipeline_php_vendor_ref(result, usage->ref_name)) {
            continue;
        }
        char tscope[CBM_SZ_1K];
        cbm_resolution_t res =
            (lang == CBM_LANG_SQL)
                ? cbm_registry_resolve_lineage(rc->registry, usage->ref_name, module_qn, imp_keys,
                                               imp_vals, imp_count)
                : cbm_registry_resolve_ref_site(
                      rc->registry, usage->ref_name, usage->is_member_access, &result->imports,
                      rc->project_name, module_qn, imp_keys, imp_vals, imp_count, lang,
                      usage->enclosing_func_qn, false,
                      cbm_pipeline_caller_test_scope(src, rc->project_name, rel, lang, tscope,
                                                     sizeof(tscope)));
        if (!res.qualified_name || res.qualified_name[0] == '\0') {
            continue;
        }
        const cbm_gbuf_node_t *tgt = cbm_gbuf_find_by_qn(rc->main_gbuf, res.qualified_name);
        if (!tgt || src->id == tgt->id) {
            continue;
        }
        /* #1928 / #1942 / #1962 / #2666: the registry answer is a bare-name guess --
         * never bind a reference across a language boundary, nor a bare Go
         * or C reference to a struct field. Shared with pass_usages.cpp. */
        if (cbm_suppress_ref_edge(lang, usage->is_member_access, tgt, &lang_memo) ||
            cbm_go_suppress_unexported_ref(lang, rel, tgt)) {
            continue;
        }
        /* A bare Go `init` names a local (cbm_go_suppress_bare_init_bind).
         * Mirrors the sequential twin (pass_usages.cpp). */
        if (cbm_go_suppress_bare_init_bind(lang == CBM_LANG_GO, usage->is_member_access,
                                           usage->ref_name, res.strategy, tgt->label)) {
            continue;
        }
        /* uprops must exceed the escaped value + wrapper (the sequential twin in
         * pass_usages.cpp already uses CBM_SZ_512): at CBM_SZ_256 a long
         * reference name cut the blob before its closing quote+brace. */
        char uprops[CBM_SZ_512];
        char esc_ref[CBM_SZ_256]; /* sliced source text: escape quotes/newlines */
        cbm_json_escape(esc_ref, sizeof(esc_ref), usage->ref_name);
        int un = snprintf(uprops, sizeof(uprops), "{\"callee\":\"%s\"}", esc_ref);
        cbm_gbuf_insert_edge(ws->local_edge_buf, src->id, tgt->id, "USAGE",
                             cbm_json_props_checked(uprops, un, sizeof(uprops)));
        ws->usages_resolved++;
    }
}

/* Resolve throws/raises for one file. */
static void resolve_file_throws(resolve_ctx_t *rc, resolve_worker_state_t *ws,
                                CBMFileResult *result, const char *rel, const char *module_qn,
                                const char **imp_keys, const char **imp_vals, int imp_count,
                                CBMLanguage lang) {
    for (int t = 0; t < result->throws.count; t++) {
        CBMThrow *thr = &result->throws.items[t];
        if (!thr->exception_name || !thr->enclosing_func_qn) {
            continue;
        }
        /* find_source_node falls back to the per-file File node when the
         * lookup lands on a shared Folder/Project node (#787, #842) — same
         * guard resolve_file_calls/usages/rw already use. */
        const cbm_gbuf_node_t *src =
            find_source_node(rc->main_gbuf, rc->project_name, rel, thr->enclosing_func_qn);
        if (!src) {
            continue;
        }
        const char *edge_type = is_checked_exception(thr->exception_name) ? "THROWS" : "RAISES";
        cbm_resolution_t res = cbm_registry_resolve_lang(
            rc->registry, thr->exception_name, module_qn, imp_keys, imp_vals, imp_count, lang);
        if (!res.qualified_name || res.qualified_name[0] == '\0') {
            continue;
        }
        const cbm_gbuf_node_t *tgt = cbm_gbuf_find_by_qn(rc->main_gbuf, res.qualified_name);
        if (!tgt || src->id == tgt->id) {
            continue;
        }
        cbm_gbuf_insert_edge(ws->local_edge_buf, src->id, tgt->id, edge_type, "{}");
    }
}

/* Resolve reads/writes for one file. */
static void resolve_file_rw(resolve_ctx_t *rc, resolve_worker_state_t *ws, CBMFileResult *result,
                            const char *rel, const char *module_qn, const char **imp_keys,
                            const char **imp_vals, int imp_count, CBMLanguage lang,
                            pp_field_index_t *fidx) {
    cbm_lang_memo_t lang_memo = {};
    const cbm_pipeline_lsp_field_index_t *field_index =
        result->field_refs.count > 0 ? fidx->get(&result->field_refs) : nullptr;
    for (int r = 0; r < result->rw.count; r++) {
        CBMReadWrite *rw = &result->rw.items[r];
        if (!rw->var_name) {
            continue;
        }
        const cbm_gbuf_node_t *src =
            find_source_node(rc->main_gbuf, rc->project_name, rel, rw->enclosing_func_qn);
        if (!src) {
            continue;
        }
        /* C member read/write: same owner join as resolve_file_usages. Twin of
         * pass_usages.cpp resolve_rw_edges. */
        if (cbm_c_member_binds_by_owner(lang == CBM_LANG_C, rw->is_member_access)) {
            cbm_pipeline_lsp_field_cursor_t owners = cbm_pipeline_lsp_field_cursor(
                &result->field_refs, field_index, rw->enclosing_func_qn, rw->var_name);
            const char *member_edge = rw->is_write ? "WRITES" : "READS";
            const CBMResolvedCall *owner;
            bool typed = false;
            while ((owner = cbm_pipeline_lsp_field_next(&owners)) != NULL) {
                typed = true;
                const cbm_gbuf_node_t *field =
                    cbm_pipeline_lsp_field_node(rc->main_gbuf, rc->project_name, owner);
                if (!field || field->id == src->id) {
                    continue;
                }
                cbm_gbuf_insert_edge(ws->local_edge_buf, src->id, field->id, member_edge, "{}");
            }
            if (!typed) {
                const char *only = cbm_registry_unique_field_qn(rc->registry, rw->var_name);
                const cbm_gbuf_node_t *field =
                    only ? cbm_gbuf_find_by_qn(rc->main_gbuf, only) : NULL;
                if (field && field->id != src->id &&
                    !cbm_suppress_cross_language_ref(lang, field->file_path)) {
                    cbm_gbuf_insert_edge(ws->local_edge_buf, src->id, field->id, member_edge, "{}");
                }
            }
            continue;
        }
        char tscope[CBM_SZ_1K];
        cbm_resolution_t res = cbm_registry_resolve_ref_site(
            rc->registry, rw->var_name, rw->is_member_access, &result->imports, rc->project_name,
            module_qn, imp_keys, imp_vals, imp_count, lang, rw->enclosing_func_qn, rw->is_write,
            cbm_pipeline_caller_test_scope(src, rc->project_name, rel, lang, tscope,
                                           sizeof(tscope)));
        if (!res.qualified_name || res.qualified_name[0] == '\0') {
            continue;
        }
        const cbm_gbuf_node_t *tgt = cbm_gbuf_find_by_qn(rc->main_gbuf, res.qualified_name);
        if (!tgt || src->id == tgt->id) {
            continue;
        }
        /* #1928 / #1942 / #1962 / #2666: bare-name registry guess -- never cross a
         * language boundary; a bare Go or C reference never binds a struct field,
         * though a selector-LHS write (`t.err = x`) may. Shared with
         * pass_usages.cpp resolve_rw_edges. */
        if (cbm_suppress_ref_edge(lang, rw->is_member_access, tgt, &lang_memo) ||
            cbm_go_suppress_unexported_ref(lang, rel, tgt)) {
            continue;
        }
        /* A bare Go `init` names a local (cbm_go_suppress_bare_init_bind).
         * Mirrors the sequential twin (pass_usages.cpp). */
        if (cbm_go_suppress_bare_init_bind(lang == CBM_LANG_GO, rw->is_member_access, rw->var_name,
                                           res.strategy, tgt->label)) {
            continue;
        }
        const char *etype = rw->is_write ? "WRITES" : "READS";
        cbm_gbuf_insert_edge(ws->local_edge_buf, src->id, tgt->id, etype, "{}");
    }
}

/* The per-file facts the base-class gate needs beyond the import map. */
typedef struct {
    const CBMImportArray *imports;
    const char *rel;
    CBMLanguage lang;
} pp_file_scope_t;

/* Resolve base_classes → INHERITS edges for one definition. */
static void resolve_def_inherits(resolve_ctx_t *rc, resolve_worker_state_t *ws,
                                 const CBMFileResult *result, const CBMDefinition *def,
                                 const cbm_gbuf_node_t *node, const pp_file_scope_t *fs,
                                 const char *mq, const char **ik, const char **iv, int ic) {
    if (!def->base_classes) {
        return;
    }
    for (int b = 0; def->base_classes[b]; b++) {
        /* #1186: `extends Request` with `use Saloon\Http\Request` names the
         * vendor class, never a same-named project class. Mirrors
         * pass_semantic.cpp. */
        if (cbm_pipeline_php_vendor_ref(result, def->base_classes[b])) {
            continue;
        }
        /* A namespaced PHP base by its full name. Mirrors pass_semantic.cpp. */
        const cbm_gbuf_node_t *php_base = NULL;
        if (cbm_pipeline_php_base_type(rc->main_gbuf, rc->project_name, def, b, &php_base)) {
            if (php_base && node->id != php_base->id) {
                cbm_gbuf_insert_edge(ws->local_edge_buf, node->id, php_base->id,
                                     cbm_semantic_base_edge_type(php_base), "{}");
                ws->semantic_resolved++;
            }
            continue;
        }
        /* Same order as the sequential semantic pass: an earlier sibling of
         * the class body first (no external-base gate), then the registry. */
        const char *bqn = cbm_registry_resolve_python_class_body_base(
            rc->registry, rc->main_gbuf, def->qualified_name, def->base_classes[b], fs->lang);
        if (!bqn) {
            bqn = resolve_as_class(rc->registry, def->base_classes[b], mq, ik, iv, ic, fs->lang,
                                   def->qualified_name);
            /* Same external-base gate as the sequential semantic pass. */
            if (!bqn || cbm_python_external_base_contradicts(
                            fs->lang, fs->imports, def->base_classes[b], bqn, rc->main_gbuf,
                            rc->project_name, fs->rel)) {
                continue;
            }
        }
        const cbm_gbuf_node_t *bn = cbm_gbuf_find_by_qn(rc->main_gbuf, bqn);
        if (bn && node->id != bn->id) {
            /* Same Interface-label split as the sequential semantic pass —
             * hardcoding INHERITS here demoted every explicit `implements`
             * on large (parallel-path) corpora. */
            cbm_gbuf_insert_edge(ws->local_edge_buf, node->id, bn->id,
                                 cbm_semantic_base_edge_type(bn), "{}");
            ws->semantic_resolved++;
        }
    }
}

/* Resolve decorators → DECORATES edges for one definition. */
static void resolve_def_decorators(resolve_ctx_t *rc, resolve_worker_state_t *ws,
                                   const CBMDefinition *def, const cbm_gbuf_node_t *node,
                                   const char *mq, const char **ik, const char **iv, int ic,
                                   CBMLanguage lang) {
    if (!def->decorators) {
        return;
    }
    for (int dc = 0; def->decorators[dc]; dc++) {
        char fn[CBM_SZ_256];
        extract_decorator_func(def->decorators[dc], fn, sizeof(fn));
        if (fn[0] == '\0') {
            continue;
        }
        cbm_resolution_t res = cbm_registry_resolve_lang(rc->registry, fn, mq, ik, iv, ic, lang);
        if ((!res.qualified_name || res.qualified_name[0] == '\0') && !strchr(fn, '.')) {
            /* C# attributes are referenced by their short name (`[Log]`) but
             * declared with an `Attribute` suffix (`class LogAttribute`). */
            char with_suffix[CBM_SZ_256];
            int wn = snprintf(with_suffix, sizeof(with_suffix), "%sAttribute", fn);
            if (wn > 0 && (size_t)wn < sizeof(with_suffix)) {
                res = cbm_registry_resolve_lang(rc->registry, with_suffix, mq, ik, iv, ic, lang);
            }
        }
        const cbm_gbuf_node_t *dn = NULL;
        if (res.qualified_name && res.qualified_name[0] != '\0') {
            dn = cbm_gbuf_find_by_qn(rc->main_gbuf, res.qualified_name);
        }
        int64_t dn_id = 0;
        if (dn) {
            dn_id = dn->id;
        } else {
            /* External/stdlib decorator (Rust `#[derive(Debug)]`, Swift
             * `@discardableResult`, Scala `@deprecated`, Python `@cache`,
             * Java `@Override`, ...): no local symbol resolves.  Materialise a
             * synthetic "Decorator" node so the DECORATES relation is recorded.
             * The node is created in the per-worker local_edge_buf (shared-ID
             * gbuf); the sequential merge dedupes by QN across workers, so all
             * uses of the same decorator name collapse to one node project-wide
             * and the edge target IDs are remapped consistently. */
            char syn_qn[CBM_SZ_512];
            snprintf(syn_qn, sizeof(syn_qn), "<decorator:%s>", fn);
            dn_id =
                cbm_gbuf_upsert_node(ws->local_edge_buf, "Decorator", fn, syn_qn, "", 0, 0, "{}");
        }
        if (dn_id != 0 && node->id != dn_id) {
            /* Decorator SOURCE TEXT can contain quotes and raw newlines
             * (e.g. @register.tag("block"), multi-line @override_settings) —
             * interpolating it raw produced malformed properties JSON that
             * aborts every json_extract consumer (django: 3826 such edges). */
            char esc_dec[CBM_SZ_256];
            cbm_json_escape(esc_dec, sizeof(esc_dec), def->decorators[dc]);
            char dp[CBM_SZ_512];
            int dpn = snprintf(dp, sizeof(dp), "{\"decorator\":\"%s\"}", esc_dec);
            cbm_gbuf_insert_edge(ws->local_edge_buf, node->id, dn_id, "DECORATES",
                                 cbm_json_props_checked(dp, dpn, sizeof(dp)));
            /* Ensure a reference-style edge exists so the decorator appears in queries
             * without being misclassified as a real call by downstream passes. */
            cbm_gbuf_insert_edge(ws->local_edge_buf, node->id, dn_id, "USAGE", "{}");
            ws->semantic_resolved++;
        }
    }
}

/* Resolve INHERITS + DECORATES + IMPLEMENTS for one file. */
static void resolve_file_semantic(resolve_ctx_t *rc, resolve_worker_state_t *ws,
                                  CBMFileResult *result, const char *rel, CBMLanguage lang,
                                  const char *module_qn, const char **imp_keys,
                                  const char **imp_vals, int imp_count) {
    const pp_file_scope_t fs = {&result->imports, rel, lang};
    for (int d = 0; d < result->defs.count; d++) {
        CBMDefinition *def = &result->defs.items[d];
        if (!def->qualified_name) {
            continue;
        }
        const cbm_gbuf_node_t *node = cbm_gbuf_find_by_qn(rc->main_gbuf, def->qualified_name);
        if (!node) {
            continue;
        }
        resolve_def_inherits(rc, ws, result, def, node, &fs, module_qn, imp_keys, imp_vals,
                             imp_count);
        resolve_def_decorators(rc, ws, def, node, module_qn, imp_keys, imp_vals, imp_count, lang);
    }
    for (int t = 0; t < result->impl_traits.count; t++) {
        CBMImplTrait *it = &result->impl_traits.items[t];
        if (!it->trait_name || !it->struct_name) {
            continue;
        }
        const char *tqn = resolve_as_class(rc->registry, it->trait_name, module_qn, imp_keys,
                                           imp_vals, imp_count, lang, NULL);
        const char *sqn = resolve_as_class(rc->registry, it->struct_name, module_qn, imp_keys,
                                           imp_vals, imp_count, lang, NULL);
        if (!tqn || !sqn) {
            continue;
        }
        const cbm_gbuf_node_t *tn = cbm_gbuf_find_by_qn(rc->main_gbuf, tqn);
        const cbm_gbuf_node_t *sn = cbm_gbuf_find_by_qn(rc->main_gbuf, sqn);
        if (tn && sn && tn->id != sn->id) {
            cbm_gbuf_insert_edge(ws->local_edge_buf, sn->id, tn->id, "IMPLEMENTS", "{}");
            ws->semantic_resolved++;
        }
    }
}

/* F4: get (or lazily build ONCE) the shared all_defs Rust registry. Called by the
 * first worker that hits a NULL-filter rust file; later null-files reuse it. Fast
 * path is a lock-free atomic load; the build happens under rust_shared_mu into the
 * dedicated rust_shared_arena (never a shared pipeline arena from a worker thread).
 * Returns NULL if there are no defs (caller falls back to the per-file build). */
static CBMTypeRegistry *pp_rust_shared_registry(resolve_ctx_t *rc) {
    CBMTypeRegistry *p = atomic_load_explicit(&rc->rust_shared_reg, memory_order_acquire);
    if (p)
        return p;
    if (!rc->all_defs || rc->def_count <= 0)
        return NULL;
    cbm_mutex_lock(&rc->rust_shared_mu);
    p = atomic_load_explicit(&rc->rust_shared_reg, memory_order_relaxed);
    if (!p) {
        cbm_arena_init(&rc->rust_shared_arena);
        rc->rust_shared_arena_live = true;
        p = cbm_rust_build_cross_registry(&rc->rust_shared_arena, rc->all_defs, rc->def_count);
        if (p) {
            char sb[96];
            snprintf(sb, sizeof(sb), "types=%d funcs=%d", p->type_count, p->func_count);
            cbm_log_info("cross_lsp.rust_registry", "scale", sb);
        }
        atomic_store_explicit(&rc->rust_shared_reg, p, memory_order_release);
    }
    cbm_mutex_unlock(&rc->rust_shared_mu);
    return p;
}

/* void*-typed adapter so the shared dispatch helper (pass_lsp_cross.c) can
 * borrow the lazily-built shared Rust registry without knowing resolve_ctx_t. */
static CBMTypeRegistry *pp_rust_shared_registry_get(void *ctx) {
    return pp_rust_shared_registry((resolve_ctx_t *)ctx);
}

// Count is not a coverage proof: unresolved diagnostics and duplicate
// successes share resolved_calls. Prove coverage by exact caller/leaf/offset.
// Larger inputs conservatively retain cross-LSP; the primitive fast path is
// checked by the caller before this bounded proof is attempted.
/* Per-file LSP rows that actually resolve a call: an lsp_unresolved diagnostic
 * row (confidence 0) or a below-floor guess is a request for the cross-file
 * pass, not an answer. Counting every row let a TS file whose only call went
 * through an import (per-file stage: raw `./lib` specifier, so the row is
 * unresolved) look fully resolved, so the cross-file LSP never ran on the
 * parallel path while the sequential pass ran it on every file. Same rule as
 * upstream's pp_qualified_lsp_site_count. */
static int pp_confident_lsp_row_count(const CBMFileResult *result) {
    int count = 0;
    for (int i = 0; i < result->resolved_calls.count; i++) {
        const CBMResolvedCall *rc = &result->resolved_calls.items[i];
        if (rc->caller_qn && rc->callee_qn && rc->confidence >= CBM_LSP_CONFIDENCE_FLOOR) {
            count++;
        }
    }
    return count;
}

/* Python: a per-file lsp_constructor row on a class outside this file's module
 * (an imported class) is provisional. The per-file pass cannot see that
 * class's own __init__, so only the cross-file pass can bind the call to it
 * (lsp_constructor_init, #1642). The entry-count gate below would otherwise
 * count the row as resolved and skip the cross pass, which the sequential
 * driver always runs. */
static bool pp_py_constructor_rows_need_cross(const CBMFileResult *result) {
    const char *mod = result->module_qn;
    size_t mod_len = mod ? strlen(mod) : 0;
    for (int i = 0; i < result->resolved_calls.count; i++) {
        const CBMResolvedCall *rc = &result->resolved_calls.items[i];
        if (!rc->strategy || !rc->callee_qn || strcmp(rc->strategy, "lsp_constructor") != 0) {
            continue;
        }
        if (mod_len == 0 || strncmp(rc->callee_qn, mod, mod_len) != 0 ||
            rc->callee_qn[mod_len] != '.') {
            return true;
        }
    }
    return false;
}

static bool pp_cpp_sites_need_cross(const CBMFileResult *result) {
    if (result->pending_cpp_operator_count > 0 || result->calls.count > 4096 ||
        result->resolved_calls.count > 8192)
        return true;
    std::unordered_set<std::string> covered;
    char key[1024];
    for (int i = 0; i < result->resolved_calls.count; ++i) {
        const auto &resolved = result->resolved_calls.items[i];
        if (resolved.strategy && strcmp(resolved.strategy, "lsp_unresolved") == 0)
            return true;
        if (!resolved.source_byte || !resolved.caller_qn || !resolved.callee_qn ||
            resolved.confidence < CBM_LSP_CONFIDENCE_FLOOR)
            continue;
        const char *name = cbm_lsp_strategy_matches_on_reason(resolved.strategy) && resolved.reason
                               ? resolved.reason
                               : resolved.callee_qn;
        int size = cbm_pipeline_lsp_key(key, sizeof(key), resolved.caller_qn,
                                        cbm_lsp_bare_segment(name), resolved.source_byte);
        if (size < 0 || (size_t)size >= sizeof(key))
            return true;
        covered.emplace(key);
    }
    for (int i = 0; i < result->calls.count; ++i) {
        const auto &call = result->calls.items[i];
        if (!call.source_byte || !call.enclosing_func_qn || !call.callee_name)
            return true;
        int size = cbm_pipeline_lsp_key(key, sizeof(key), call.enclosing_func_qn,
                                        cbm_lsp_bare_segment(call.callee_name), call.source_byte);
        if (size < 0 || (size_t)size >= sizeof(key) || !covered.count(key))
            return true;
    }
    return false;
}

#ifdef CBM_ENABLE_TEST_SEAMS
extern "C" bool cbm_test_cpp_sites_need_cross(const CBMFileResult *result) {
    return pp_cpp_sites_need_cross(result);
}
#endif

/* A C member access binds only through a field-owner row. The per-file walk
 * publishes owners for the structs its own file declares; a struct from a
 * header is known only to the cross-file pass. A member access that still has
 * no owner is therefore a request for that pass, exactly like an unqualified
 * call site -- without it a file with no pending call would keep none of its
 * edges onto header-declared fields. Only a member name two or more project
 * Fields carry needs the owner: with one, the untyped fallback binds that
 * Field (cbm_registry_unique_field_qn); with none, nothing binds either way. */
static bool pp_unowned_member_needs_cross(const cbm_registry_t *reg,
                                          const cbm_pipeline_lsp_field_index_t *index,
                                          const CBMFileResult *result, const char *func_qn,
                                          const char *member) {
    cbm_pipeline_lsp_field_cursor_t owners =
        cbm_pipeline_lsp_field_cursor(&result->field_refs, index, func_qn, member);
    return cbm_pipeline_lsp_field_next(&owners) == NULL &&
           cbm_registry_field_name_ambiguous(reg, member);
}

static bool pp_has_unowned_c_member(const cbm_registry_t *reg, const CBMFileResult *result,
                                    CBMLanguage lang, pp_field_index_t *fidx) {
    if (lang != CBM_LANG_C) {
        return false;
    }
    const cbm_pipeline_lsp_field_index_t *field_index = fidx->get(&result->field_refs);
    bool unowned = false;
    for (int i = 0; i < result->usages.count && !unowned; i++) {
        const CBMUsage *usage = &result->usages.items[i];
        if (!usage->is_member_access || !usage->ref_name) {
            continue;
        }
        unowned = pp_unowned_member_needs_cross(reg, field_index, result, usage->enclosing_func_qn,
                                                usage->ref_name);
    }
    for (int i = 0; i < result->rw.count && !unowned; i++) {
        const CBMReadWrite *rw = &result->rw.items[i];
        if (!rw->is_member_access || !rw->var_name) {
            continue;
        }
        unowned = pp_unowned_member_needs_cross(reg, field_index, result, rw->enclosing_func_qn,
                                                rw->var_name);
    }
    for (int i = 0; i < result->calls.count && !unowned; i++) {
        const CBMCall *call = &result->calls.items[i];
        if (!call->callee_name ||
            (!strchr(call->callee_name, '.') && !strstr(call->callee_name, "->"))) {
            continue;
        }
        unowned = pp_unowned_member_needs_cross(reg, field_index, result, call->enclosing_func_qn,
                                                cbm_lsp_bare_segment(call->callee_name));
    }
    return unowned;
}

static void resolve_worker(int worker_id, void *ctx_ptr) {
    resolve_ctx_t *rc = (resolve_ctx_t *)ctx_ptr;
    resolve_worker_state_t *ws = &rc->workers[worker_id];

    if (!ws->local_edge_buf) {
        /* Worker buffer: see extract_worker. This one is read back by QN
         * (find_source_node) but never by id, label, name or edge type. */
        ws->local_edge_buf = cbm_gbuf_new_worker(rc->project_name, rc->repo_path, rc->shared_ids);
    }

    /* Per-worker service-pattern result cache. The same resolved QN
     * (e.g. "fmt.Errorf", "context.Context.Done") appears in many
     * call edges across many files within a project — caching turns
     * cbm_service_pattern_match's 6 × 30 × strstr scan into one hash
     * lookup after the first miss for each QN. Scoped to the worker's
     * lifetime in the parallel_resolve phase. */
    cbm_service_pattern_cache_begin();

    while (SKIP_ONE) {
        int pos = atomic_fetch_add_explicit(&rc->next_file_idx, SKIP_ONE, memory_order_relaxed);
        if (pos >= rc->file_count) {
            break;
        }
        int file_idx = rc->order ? rc->order[pos] : pos;
        cbm_scale_tick(&rc->scale, pos);
        if (atomic_load_explicit(rc->cancelled, memory_order_relaxed)) {
            break;
        }

        uint64_t _loop_t0 = extract_now_ns();

        CBMFileResult *result = rc->result_cache[file_idx];
        if (!result) {
            atomic_fetch_add_explicit(&rc->time_ns_total_loop, extract_now_ns() - _loop_t0,
                                      memory_order_relaxed);
            continue;
        }
        cbm::ResultStore::Lease stored_result;
        pp_field_index_t fidx; /* this file's field-owner index, freed per file */
        if (rc->result_store) {
            std::string error;
            stored_result = rc->result_store->acquire(file_idx, error);
            if (!stored_result) {
                cbm_log_error("result_store.load_failed", "path", rc->files[file_idx].rel_path,
                              "reason", error.c_str());
                atomic_store(rc->cancelled, 1);
                break;
            }
            // collect_all_defs can infer a JVM namespace in the retained summary.
            // Preserve that update when resolving the original stored record.
            stored_result.get()->namespace_name = result->namespace_name;
            // The registry phase records PHP vendor evidence (#1186) on the
            // retained summary; its arena outlives the resolve.
            stored_result.get()->php_vendor_names = result->php_vendor_names;
            stored_result.get()->php_vendor_qns = result->php_vendor_qns;
            stored_result.get()->php_vendor_count = result->php_vendor_count;
            result = stored_result.get();
        }
        atomic_fetch_add_explicit(&rc->total_files_visited, 1, memory_order_relaxed);

        CBMLanguage lang = rc->files[file_idx].language;
        const char *rel = rc->files[file_idx].rel_path;

        /* Skip cross-LSP for machine-generated files — they're huge (10k-
         * 70k lines for k8s protobuf/openapi), have low semantic value for
         * graph navigation (boilerplate getters/setters/marshal), and
         * dominate the cross-LSP wall time when they have even one
         * unresolved call (tree-sitter parse on a 70k-line file is ~1-2s).
         * The per-file LSP during extract still indexes their defs/calls
         * normally — only the cross-file resolution refinement is skipped. */
        bool is_generated = false;
        if (rel) {
            is_generated =
                (strstr(rel, ".pb.go") != NULL) || (strstr(rel, "zz_generated") != NULL) ||
                (strstr(rel, "_generated.go") != NULL) || (strstr(rel, ".gen.go") != NULL) ||
                (strstr(rel, "/applyconfigurations/") != NULL) ||
                (strstr(rel, "_pb2.py") != NULL) || (strstr(rel, "_pb2_grpc.py") != NULL) ||
                (strstr(rel, ".pb.cc") != NULL) || (strstr(rel, ".pb.h") != NULL) ||
                (strstr(rel, ".pb-c.c") != NULL) || (strstr(rel, ".pb-c.h") != NULL);
        }

        /* Cross-file LSP is a per-file tree-sitter re-parse + AST walk +
         * registry lookups — ~50-150ms per file. It can ONLY find calls
         * that exist in the AST. Count deferred binary operators as pending
         * calls even when no textual call records were retained. If the
         * per-file extract found zero calls and zero pending operators,
         * cross-LSP will too: the AST is the same. C++ uses the bounded
         * call-site coverage proof below; unresolved records or duplicate
         * successes cannot establish completeness. Other non-JVM languages
         * keep a count gate over QUALIFYING rows only (an lsp_unresolved row
         * answers nothing). Java/Kotlin per-file LSP can fill the
         * count with constructors or same-file calls while a mixed-source-root
         * Java↔Kotlin call remains unresolved, so JVM callers run whenever
         * calls exist. */
        bool jvm_cross_lsp = (lang == CBM_LANG_JAVA || lang == CBM_LANG_KOTLIN);
        int64_t pending_calls = (int64_t)result->calls.count + result->deferred_cpp_operator_count;
        bool cpp_cross_lsp = (lang == CBM_LANG_CPP || lang == CBM_LANG_CUDA);
        bool primitive_complete = cpp_cross_lsp && cbm_pipeline_cpp_primitives_complete(result);
        bool cpp_sites_pending =
            cpp_cross_lsp && !primitive_complete && pp_cpp_sites_need_cross(result);
        /* A C member access with no field-owner row yet asks for the cross
         * pass too: only it knows the structs headers declare. */
        bool calls_need_cross =
            pending_calls > 0 &&
            (jvm_cross_lsp ||
             (cpp_cross_lsp ? cpp_sites_pending
                            : pp_confident_lsp_row_count(result) < pending_calls) ||
             (lang == CBM_LANG_PYTHON && pp_py_constructor_rows_need_cross(result)));
        bool cross_lsp_eligible =
            rc->all_defs && rc->def_count > 0 && cbm_pxc_has_cross_lsp(lang) && !is_generated &&
            !primitive_complete &&
            (calls_need_cross || pp_has_unowned_c_member(rc->registry, result, lang, &fidx));

        /* Skip files with nothing else to resolve and no cross-LSP work. */
        if (result->calls.count == 0 && result->usages.count == 0 && result->throws.count == 0 &&
            result->rw.count == 0 && result->defs.count == 0 && result->impl_traits.count == 0 &&
            !cross_lsp_eligible) {
            continue;
        }

        /* Build import map ONCE (read-only access to main_gbuf). The
         * same imp_keys/imp_vals feed both the fused cross-file LSP
         * step below AND the resolve_file_* chain — no duplicate build. */
        const char **imp_keys = NULL;
        const char **imp_vals = NULL;
        int imp_count = 0;
        uint64_t _imp_t0 = extract_now_ns();
        build_import_map(rc->main_gbuf, rc->project_name, rel, lang, result, false, &imp_keys,
                         &imp_vals, &imp_count);
        atomic_fetch_add_explicit(&rc->time_ns_import_map, extract_now_ns() - _imp_t0,
                                  memory_order_relaxed);

        /* Per-file is_import_reachable memoization. Spans all 5 resolve
         * sub-passes (calls/usages/throws/rw/semantic) which all flow
         * through cbm_registry_resolve. Same callee_name appears in
         * many call sites — first eval pays the strstr cost, repeats
         * are O(1) hash. Imports are constant within a file so the
         * cache is sound; invalidated at file exit. */
        cbm_registry_reach_cache_begin(result->calls.count + result->usages.count + 64);

        /* Per-file import-map prefix → module-qn hash. resolve_import_map
         * was doing O(imports) linear strcmp per call; with this it
         * becomes O(1). Keys/values borrowed from imp_keys/imp_vals
         * which outlive this scope. */
        cbm_registry_import_map_cache_begin(imp_keys, imp_vals, imp_count);

        /* THE BIG ONE: per-file cache of cbm_registry_resolve results.
         * Same callee_name in multiple call sites resolves identically
         * within a file (module_qn is fixed) — first call walks the
         * strategy chain, repeats are O(1). On K8s this targets the
         * 98.7% hot spot in resolve_file_calls (881 of 893s CPU). */
        cbm_registry_resolve_cache_begin(result->calls.count + result->usages.count + 64);

        /* C/C++: the receiver gate's include evidence. MUST match pass_calls.cpp. */
        if (lang == CBM_LANG_C || lang == CBM_LANG_CPP) {
            char *file_qn = cbm_pipeline_fqn_compute(rc->project_name, rel, "__file__");
            cbm_registry_include_scope_begin(rc->main_gbuf,
                                             cbm_gbuf_find_by_qn(rc->main_gbuf, file_qn));
            free(file_qn);
        }

        cbm_registry_index_file_begin(rc->main_gbuf, rel);

        char *module_qn =
            cbm_pipeline_fqn_module_dir(rc->project_name, rel, pp_module_is_dir(lang));

        /* ── Cross-file LSP (FUSED) ─────────────────────────────
         * Runs BEFORE resolve_file_calls so its additions to
         * result->resolved_calls are picked up by
         * cbm_pipeline_find_lsp_resolution when calls become CALLS
         * edges. Prefers source bytes retained in result->arena during
         * extract; when the low-RAM retention cap dropped this file
         * (result->source==NULL) it FALLS BACK to a bounded per-file
         * read from disk, freed immediately after the LSP call. This is
         * the correctness guarantee: lowering the retention cap trades
         * retained RAM for a bounded re-read, it NEVER drops a cross-file
         * edge. Only a genuine read failure (deleted/unreadable/oversized)
         * leaves source NULL and is counted as skipped_no_source; defs/calls
         * already in the extract are unaffected either way.
         *
         * Slab reclaim afterward: the LSP re-parses via tree-sitter,
         * which allocates through this worker's TLS slab. Reclaiming
         * here keeps the slab high-water bounded as the resolve phase
         * walks across thousands of files in a single worker thread. */
        if (cross_lsp_eligible) {
            char *lsp_source_owned = NULL;
            const char *lsp_source = result->source;
            int lsp_source_len = result->source_len;
            if ((!lsp_source || lsp_source_len <= 0) && rc->files[file_idx].path) {
                /* Retention cap skipped this file — re-read on demand (bounded
                 * by read_file's cbm_max_file_bytes cap), freed below. */
                lsp_source_owned = read_file(rc->files[file_idx].path, &lsp_source_len, NULL, NULL);
                lsp_source = lsp_source_owned;
            }
            if (lsp_source && lsp_source_len > 0) {
                const char *def_module = rc->def_modules ? rc->def_modules[file_idx] : module_qn;

                uint64_t lsp_t0 = extract_now_ns();

                /* Shared per-file dispatch (pass_lsp_cross.c): module-def
                 * filter → shared prebuilt registry (overlay pattern) →
                 * filtered per-file fallback. The SAME helper drives the
                 * sequential pass — one path, one semantics. Journal the
                 * file around the resolve so a hang HERE is attributed to
                 * this file, not to a stale extraction marker. */
                cbm_index_mark_start(rel);
                bool was_skipped = result->lsp_skipped;
                /* The LSP map also binds annotation-only imports (#1277);
                 * and that of a Java or Kotlin file spells the declarations as
                 * its engine registers them. Only those files need their own
                 * map, every other one passes the CALLS map unchanged. MUST match the
                 * sequential dispatch in pass_lsp_cross.cpp. */
                const char **lsp_keys = NULL;
                const char **lsp_vals = NULL;
                int lsp_count = 0;
                bool own_lsp_map = cbm_imports_have_type_only(&result->imports) ||
                                   cbm_import_names_declaration(lang);
                if (own_lsp_map) {
                    build_import_map(rc->main_gbuf, rc->project_name, rel, lang, result, true,
                                     &lsp_keys, &lsp_vals, &lsp_count);
                }
                cbm_pxc_set_rust_manifest(rc->rust_manifest);
                cbm_pxc_dispatch_file(
                    lang, result, lsp_source, lsp_source_len, rel, def_module, rc->cross_registries,
                    rc->module_def_index, rc->all_defs, rc->def_count,
                    own_lsp_map ? lsp_keys : imp_keys, own_lsp_map ? lsp_vals : imp_vals,
                    own_lsp_map ? lsp_count : imp_count, pp_rust_shared_registry_get, rc);
                cbm_pxc_set_rust_manifest(NULL);
                if (own_lsp_map) {
                    free_import_map(lsp_keys, lsp_vals, lsp_count);
                }
                cbm_index_mark_done(rel);
                if (!was_skipped && result->lsp_skipped && rc->lsp_failures) {
                    rc->lsp_failures[file_idx] = cbm_lsp_skip_reason_name(result->lsp_skip_reason);
                }
                /* Free the on-demand re-read (no-op when source was retained). */
                free_source(lsp_source_owned);
                /* Contract: cbm_slab_reclaim() requires the thread parser to be
                 * destroyed first; otherwise its lexer holds slab pointers
                 * (lexer.included_ranges) that get freed underneath it, causing
                 * a heap-use-after-free on the next ts_lexer_goto. The next
                 * cbm_extract_file on this thread will recreate the parser. */
                cbm_destroy_thread_parser();
                cbm_slab_reclaim();
                uint64_t lsp_elapsed_ns = extract_now_ns() - lsp_t0;
                atomic_fetch_add_explicit(&rc->time_ns_cross_lsp, lsp_elapsed_ns,
                                          memory_order_relaxed);
                uint64_t lsp_elapsed_ms = lsp_elapsed_ns / PP_USEC_PER_MS;
                if (lsp_elapsed_ms > PP_TIMER_THRESH) {
                    cbm_log_info("parallel.resolve.lsp_cross.slow", "elapsed_ms",
                                 itoa_log((int)lsp_elapsed_ms), "path", rel);
                }
                atomic_fetch_add_explicit(&rc->lsp_cross_processed, SKIP_ONE, memory_order_relaxed);
            } else {
                /* Source unavailable even after the re-read fallback (file
                 * deleted / unreadable / oversized) → the cross-file LSP
                 * refinement no-ops for this file. This is a bounded skip, NOT
                 * a file failure: defs/calls were already extracted and are
                 * unaffected. Deliberately NOT recorded as a cbm_file_error —
                 * doing so would flood skipped[] with false positives (itself a
                 * false-guard bug). The "cross_lsp" phase string is reserved for
                 * Track C's real crash-attribution signal; leave it unwired. */
                atomic_fetch_add_explicit(&rc->lsp_cross_skipped_no_source, SKIP_ONE,
                                          memory_order_relaxed);
            }
        }

        cbm_gbuf_set_edge_writer(ws->local_edge_buf, rc->main_gbuf, rel);

        /* Per-sub-phase wall-clock so we can attribute the dominant cost. */
        uint64_t _ph_t0;

        /* ── CALLS resolution ──────────────────────────────────── */
        _ph_t0 = extract_now_ns();
        resolve_file_calls(rc, ws, result, rel, module_qn, imp_keys, imp_vals, imp_count, lang,
                           &fidx);
        atomic_fetch_add_explicit(&rc->time_ns_calls, extract_now_ns() - _ph_t0,
                                  memory_order_relaxed);

        /* ── USAGE resolution ──────────────────────────────────── */
        _ph_t0 = extract_now_ns();
        resolve_file_usages(rc, ws, result, rel, module_qn, imp_keys, imp_vals, imp_count, lang,
                            &fidx);
        atomic_fetch_add_explicit(&rc->time_ns_usages, extract_now_ns() - _ph_t0,
                                  memory_order_relaxed);

        /* ── THROWS / RAISES ───────────────────────────────────── */
        _ph_t0 = extract_now_ns();
        resolve_file_throws(rc, ws, result, rel, module_qn, imp_keys, imp_vals, imp_count, lang);
        atomic_fetch_add_explicit(&rc->time_ns_throws, extract_now_ns() - _ph_t0,
                                  memory_order_relaxed);

        /* ── READS / WRITES ────────────────────────────────────── */
        _ph_t0 = extract_now_ns();
        resolve_file_rw(rc, ws, result, rel, module_qn, imp_keys, imp_vals, imp_count, lang, &fidx);
        atomic_fetch_add_explicit(&rc->time_ns_rw, extract_now_ns() - _ph_t0, memory_order_relaxed);

        /* ── INHERITS + DECORATES + IMPLEMENTS ──────────────────── */
        _ph_t0 = extract_now_ns();
        resolve_file_semantic(rc, ws, result, rel, lang, module_qn, imp_keys, imp_vals, imp_count);
        atomic_fetch_add_explicit(&rc->time_ns_semantic, extract_now_ns() - _ph_t0,
                                  memory_order_relaxed);

        cbm_gbuf_set_edge_writer(ws->local_edge_buf, rc->main_gbuf, NULL);
        cbm_registry_reach_cache_end();
        cbm_registry_import_map_cache_end();
        cbm_registry_resolve_cache_end();
        cbm_registry_include_scope_end();
        cbm_registry_index_file_end();

        free(module_qn);
        free_import_map(imp_keys, imp_vals, imp_count);

        atomic_fetch_add_explicit(&rc->time_ns_total_loop, extract_now_ns() - _loop_t0,
                                  memory_order_relaxed);
    }

    /* Tear down this worker's thread-local parser + slab state, mirroring
     * extract_worker. Without this, resolve-worker pages keep an owner pointer
     * into dead TLS and are never retired, so a later cross-thread free can
     * never bring their refcount to zero (leak). Retiring them here releases
     * each page as its final chunk returns. */
    cbm_destroy_thread_parser();
    cbm_kind_in_set_free_cache(); /* the cross-file LSP walks fill it on this thread */
    cbm_slab_destroy_thread();
    cbm_service_pattern_cache_end();
}

int cbm_parallel_resolve(cbm_pipeline_ctx_t *ctx, const cbm_file_info_t *files, int file_count,
                         CBMFileResult **result_cache, std::atomic<int64_t> *shared_ids,
                         int worker_count, CBMLSPDef *all_defs, int def_count,
                         char *const *def_modules, struct CBMModuleDefIndex *module_def_index,
                         void *cross_registries_v) {
    /* See header: typed as void* across the TU boundary; cast back here. */
    CBMCrossLspRegistries *cross_registries = (CBMCrossLspRegistries *)cross_registries_v;
    if (file_count == 0) {
        return 0;
    }

    cbm_log_info("parallel.resolve.start", "files", itoa_log(file_count), "workers",
                 itoa_log(worker_count));

    resolve_worker_state_t *workers = NULL;
    if (cbm_aligned_alloc((void **)&workers, CBM_CACHE_LINE,
                          (size_t)worker_count * sizeof(resolve_worker_state_t)) != 0) {
        return CBM_NOT_FOUND;
    }
    memset(workers, 0, (size_t)worker_count * sizeof(resolve_worker_state_t));
    const char **lsp_failures =
        static_cast<const char **>(calloc((size_t)file_count, sizeof(*lsp_failures)));
    if (!lsp_failures) {
        cbm_aligned_free(workers);
        return CBM_NOT_FOUND;
    }

    resolve_ctx_t rc = {
        .files = files,
        .file_count = file_count,
        .project_name = ctx->project_name,
        .repo_path = ctx->repo_path,
        .workers = workers,
        .max_workers = worker_count,
        .result_cache = result_cache,
        .result_store = static_cast<cbm::ResultStore *>(ctx->result_store),
        .main_gbuf = ctx->gbuf,
        .registry = ctx->registry,
        .shared_ids = shared_ids,
        .cancelled = ctx->cancelled,
        .all_defs = all_defs,
        .def_count = def_count,
        .def_modules = def_modules,
        .module_def_index = module_def_index,
        .cross_registries = cross_registries,
    };
    rc.lsp_failures = lsp_failures;
    /* Largest first; without memory for the order, index order. */
    int *order = static_cast<int *>(malloc((size_t)file_count * sizeof(int)));
    if (order) {
        for (int i = 0; i < file_count; i++) {
            order[i] = i;
        }
        std::stable_sort(order, order + file_count,
                         [files](int a, int b) { return files[a].size > files[b].size; });
    }
    rc.order = order;
    atomic_init(&rc.next_file_idx, 0);
    atomic_init(&rc.lsp_cross_processed, 0);
    atomic_init(&rc.lsp_cross_skipped_no_source, 0);
    /* F4 lazy shared Rust registry: mutex up before workers spawn. */
    atomic_init(&rc.rust_shared_reg, (CBMTypeRegistry *)nullptr);
    cbm_mutex_init(&rc.rust_shared_mu);
    rc.rust_shared_arena_live = false;
    /* The workers see the manifest the sequential driver sees. */
    CBMArena cargo_arena;
    cbm_arena_init(&cargo_arena);
    const bool have_rust = std::any_of(files, files + file_count, [](const cbm_file_info_t &f) {
        return f.language == CBM_LANG_RUST;
    });
    rc.rust_manifest = have_rust ? cbm_pxc_rust_manifest(ctx, &cargo_arena) : NULL;
    cbm_scale_begin(&rc.scale, "parallel_resolve", (long)file_count);

    /* Sub-phase: Dispatch resolve workers (per-file call/usage resolution, PARALLEL) */
    CBM_PROF_START(t_resolve_dispatch);
    cbm_parallel_for_opts_t opts = {.max_workers = worker_count, .force_pthreads = false};
    cbm_parallel_for(worker_count, resolve_worker, &rc, opts);
    CBM_PROF_END_N("parallel_resolve", "1_dispatch_workers_parallel", t_resolve_dispatch,
                   file_count);
    cbm_scale_end(&rc.scale);
    for (int i = 0; i < file_count; i++) {
        if (lsp_failures[i] && ctx->pipeline) {
            cbm_pipeline_add_file_error(ctx->pipeline, files[i].rel_path, lsp_failures[i],
                                        "lsp_skipped");
        }
    }
    free(lsp_failures);
    free(order);
    /* Workers joined: the shared Rust registry (if built) is no longer read.
     * Free its dedicated arena + the lock (registry was self-contained: it strdup'd
     * all QNs, so freeing all_defs afterward is safe). */
    if (rc.rust_shared_arena_live) {
        cbm_arena_destroy(&rc.rust_shared_arena);
        rc.rust_shared_arena_live = false;
    }
    cbm_mutex_destroy(&rc.rust_shared_mu);
    cbm_arena_destroy(&cargo_arena);

    /* Sub-phase: Merge all local edge bufs into main gbuf (SEQUENTIAL) */
    CBM_PROF_START(t_resolve_merge);
    int total_calls = 0;
    int total_usages = 0;
    int total_semantic = 0;
    int total_lsp_overrides = 0;
    for (int i = 0; i < worker_count; i++) {
        if (workers[i].local_edge_buf) {
            cbm_gbuf_merge(ctx->gbuf, workers[i].local_edge_buf);
            total_calls += workers[i].calls_resolved;
            total_usages += workers[i].usages_resolved;
            total_semantic += workers[i].semantic_resolved;
            total_lsp_overrides += workers[i].lsp_overrides;
            cbm_gbuf_free(workers[i].local_edge_buf);
        }
    }
    CBM_PROF_END_N("parallel_resolve", "2_merge_edge_bufs_seq", t_resolve_merge,
                   total_calls + total_usages);

    /* Same as the extract merge: resolve workers contribute nodes (service
     * Routes) and edges in scheduling order — re-canonicalize before the
     * serial full-graph tail below and the post-passes after it. */
    cbm_gbuf_canonicalize(ctx->gbuf);

    cbm_aligned_free(workers);

    /* Go-style implicit interface satisfaction (needs full graph, serial) */
    int go_impl = cbm_pipeline_implements_go(ctx);

    /* Explicit-language override detection (same serial full-graph tail the
     * sequential pipeline runs — the two venues must emit identical graphs). */
    total_lsp_overrides += cbm_pipeline_override_explicit(ctx);

    if (atomic_load(ctx->cancelled)) {
        return CBM_NOT_FOUND;
    }

    /* Summary metric that replaces the removed `pass.timing pass=lsp_cross`
     * log line — surfaces how many files the fused cross-file LSP step
     * actually processed vs skipped (e.g. because their source bytes
     * were not retained at extract time due to the per-file/total cap). */
    cbm_log_info(
        "parallel.resolve.lsp_cross_done", "files_processed",
        itoa_log(atomic_load_explicit(&rc.lsp_cross_processed, memory_order_relaxed)),
        "files_skipped_no_source",
        itoa_log(atomic_load_explicit(&rc.lsp_cross_skipped_no_source, memory_order_relaxed)),
        "defs_total", itoa_log(def_count));

    /* Cross-LSP cost, NORMALISED. Wall time alone cannot distinguish "big repo"
     * from "superlinear pass"; us_per_file can. For a pass that is linear in
     * file count this number is roughly CONSTANT across repo sizes. When
     * cross-file LSP rebuilds its registry from a corpus-scaled def set,
     * per-file cost tracks defs_total instead — upstream measured 35ms/file at
     * 5.8k files and 209ms/file at 46k on the same tree, the O(n^2) that cost a
     * 6x Java regression and took an 11-corpus two-binary A/B to find. Emitted
     * next to defs_total so one grep on two differently sized repos answers it.
     *
     * us_per_file_per_kdef is the tie-breaker: per-file cost RISING while
     * per-kdef stays flat is the fingerprint of work proportional to the whole
     * corpus (files x defs), which the in-run scaling probe cannot see. */
    int cross_files = atomic_load_explicit(&rc.lsp_cross_processed, memory_order_relaxed);
    uint64_t cross_us = atomic_load_explicit(&rc.time_ns_cross_lsp, memory_order_relaxed) / 1000ULL;
    if (cross_files > 0) {
        char cf_buf[CBM_SZ_32];
        char nf_buf[CBM_SZ_32];
        char cu_buf[CBM_SZ_32];
        char pk_buf[CBM_SZ_32];
        snprintf(cf_buf, sizeof(cf_buf), "%llu",
                 (unsigned long long)(cross_us / (uint64_t)cross_files));
        snprintf(nf_buf, sizeof(nf_buf), "%d", cross_files);
        snprintf(cu_buf, sizeof(cu_buf), "%llu", (unsigned long long)(cross_us / 1000ULL));
        snprintf(pk_buf, sizeof(pk_buf), "%llu",
                 (unsigned long long)(def_count > 0
                                          ? (cross_us * 1000ULL) /
                                                ((uint64_t)cross_files * (uint64_t)def_count)
                                          : 0ULL));
        cbm_log_info("parallel.resolve.cross_lsp_cost", "cross_lsp_ms", cu_buf, "files", nf_buf,
                     "us_per_file", cf_buf, "defs_total", itoa_log(def_count),
                     "us_per_file_per_kdef", pk_buf);
    }

    /* What the PER-FILE registry build actually cost, for the languages that
     * still take that path. defs_per_file is the lever: if it tracks defs_total
     * rather than the file's own module plus imports, the module filter is not
     * containing the work. */
    uint64_t reg_defs = 0;
    uint64_t reg_files = 0;
    uint64_t flt_files = 0;
    uint64_t flt_failed = 0;
    cbm_pxc_filter_stats(&reg_defs, &reg_files, &flt_files, &flt_failed);
    if (reg_files > 0) {
        char rd_buf[CBM_SZ_32];
        char ff_buf[CBM_SZ_32];
        char fp_buf[CBM_SZ_32];
        snprintf(rd_buf, sizeof(rd_buf), "%llu", (unsigned long long)(reg_defs / reg_files));
        snprintf(ff_buf, sizeof(ff_buf), "%llu", (unsigned long long)flt_failed);
        snprintf(fp_buf, sizeof(fp_buf), "%llu", (unsigned long long)flt_files);
        cbm_log_info("parallel.resolve.perfile_registry", "defs_per_file", rd_buf, "defs_total",
                     itoa_log(def_count), "filtered_files", fp_buf, "filter_failed", ff_buf);
    }

    cbm_log_info("parallel.resolve.done", "calls", itoa_log(total_calls), "usages",
                 itoa_log(total_usages), "semantic", itoa_log(total_semantic + go_impl),
                 "lsp_overrides", itoa_log(total_lsp_overrides));

    /* Per-sub-phase breakdown so we stop guessing about hot paths.
     * Numbers are summed across workers (total CPU-ms, not wall-time).
     * Split into multiple log lines because itoa_log uses a 4-slot TLS
     * ring buffer — more than 4 values per log_info call would alias
     * each other (we hit that bug in the first profiling run). */
    char loop_buf[32], visits_buf[32];
    snprintf(
        loop_buf, sizeof(loop_buf), "%llu",
        (unsigned long long)(atomic_load_explicit(&rc.time_ns_total_loop, memory_order_relaxed) /
                             1000000ULL));
    snprintf(visits_buf, sizeof(visits_buf), "%d",
             atomic_load_explicit(&rc.total_files_visited, memory_order_relaxed));
    cbm_log_info("parallel.resolve.phase_summary", "total_loop_cpu_ms", loop_buf, "files_visited",
                 visits_buf);

    char imp_buf[32], xls_buf[32], cal_buf[32];
    snprintf(
        imp_buf, sizeof(imp_buf), "%llu",
        (unsigned long long)(atomic_load_explicit(&rc.time_ns_import_map, memory_order_relaxed) /
                             1000000ULL));
    snprintf(
        xls_buf, sizeof(xls_buf), "%llu",
        (unsigned long long)(atomic_load_explicit(&rc.time_ns_cross_lsp, memory_order_relaxed) /
                             1000000ULL));
    snprintf(cal_buf, sizeof(cal_buf), "%llu",
             (unsigned long long)(atomic_load_explicit(&rc.time_ns_calls, memory_order_relaxed) /
                                  1000000ULL));
    cbm_log_info("parallel.resolve.phase_ms_a", "import_map", imp_buf, "cross_lsp", xls_buf,
                 "resolve_calls", cal_buf);

    char use_buf[32], thr_buf[32], rw_buf[32], sem_buf[32];
    snprintf(use_buf, sizeof(use_buf), "%llu",
             (unsigned long long)(atomic_load_explicit(&rc.time_ns_usages, memory_order_relaxed) /
                                  1000000ULL));
    snprintf(thr_buf, sizeof(thr_buf), "%llu",
             (unsigned long long)(atomic_load_explicit(&rc.time_ns_throws, memory_order_relaxed) /
                                  1000000ULL));
    snprintf(rw_buf, sizeof(rw_buf), "%llu",
             (unsigned long long)(atomic_load_explicit(&rc.time_ns_rw, memory_order_relaxed) /
                                  1000000ULL));
    snprintf(sem_buf, sizeof(sem_buf), "%llu",
             (unsigned long long)(atomic_load_explicit(&rc.time_ns_semantic, memory_order_relaxed) /
                                  1000000ULL));
    cbm_log_info("parallel.resolve.phase_ms_b", "resolve_usages", use_buf, "resolve_throws",
                 thr_buf, "resolve_rw", rw_buf, "resolve_semantic", sem_buf);

    char src_buf[32], lsp_buf[32], rsv_buf[32], hnt_buf[32], tgt_buf[32], emt_buf[32];
    snprintf(
        src_buf, sizeof(src_buf), "%llu",
        (unsigned long long)(atomic_load_explicit(&rc.time_ns_rc_source, memory_order_relaxed) /
                             1000000ULL));
    snprintf(
        lsp_buf, sizeof(lsp_buf), "%llu",
        (unsigned long long)(atomic_load_explicit(&rc.time_ns_rc_lsp_lookup, memory_order_relaxed) /
                             1000000ULL));
    snprintf(
        rsv_buf, sizeof(rsv_buf), "%llu",
        (unsigned long long)(atomic_load_explicit(&rc.time_ns_rc_resolve, memory_order_relaxed) /
                             1000000ULL));
    snprintf(hnt_buf, sizeof(hnt_buf), "%llu",
             (unsigned long long)(atomic_load_explicit(&rc.time_ns_rc_hint, memory_order_relaxed) /
                                  1000000ULL));
    snprintf(
        tgt_buf, sizeof(tgt_buf), "%llu",
        (unsigned long long)(atomic_load_explicit(&rc.time_ns_rc_target, memory_order_relaxed) /
                             1000000ULL));
    snprintf(emt_buf, sizeof(emt_buf), "%llu",
             (unsigned long long)(atomic_load_explicit(&rc.time_ns_rc_emit, memory_order_relaxed) /
                                  1000000ULL));
    cbm_log_info("parallel.resolve.calls_breakdown", "find_source", src_buf, "lsp_lookup", lsp_buf,
                 "resolve", rsv_buf);
    cbm_log_info("parallel.resolve.calls_breakdown2", "field_hint", hnt_buf, "find_target", tgt_buf,
                 "emit_edge", emt_buf);
    return 0;
}
