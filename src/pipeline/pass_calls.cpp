/*
 * pass_calls.c — Resolve function/method calls into CALLS edges.
 *
 * For each discovered file:
 *   1. Re-extract calls (cbm_extract_file)
 *   2. Build per-file import map from IMPORTS edges in graph buffer
 *   3. Resolve each call via registry (import_map → same_module → unique → suffix)
 *   4. Create CALLS edges in graph buffer with confidence/strategy properties
 *
 * Depends on: pass_definitions having populated the registry and graph buffer
 */
#include "foundation/constants.h"

enum {
    PC_RING = 4,
    PC_RING_MASK = 3,
    PC_SIG_SCAN = 15,
    PC_REGEX_GRP = 2,
    SLEN_ARGS_OPEN = 9, /* strlen(",\"args\":[") */
};
/* Confidence for a service-pattern HTTP/ASYNC edge emitted when registry
 * resolution is empty (external, unindexed client library) — see #523. */
#define PC_SVC_PATTERN_CONF 0.5
#include "pipeline/pipeline.h"
#include <stdint.h>
#include "pipeline/pipeline_internal.h"
#include "pipeline/pass_lsp_cross.h"
#include "pipeline/lsp_resolve.h"
#include "graph_buffer/graph_buffer.h"
#include "foundation/log.h"
#include "foundation/compat.h"
#include "foundation/compat_fs.h"
#include "foundation/limits.h"
#include "foundation/str_util.h"
#include "cbm.h"
#include "service_patterns.h"
#include "pipeline/result_store.h"

#include "foundation/compat_regex.h"

#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* True for languages whose module QN derives from the CONTAINING DIRECTORY
 * (Java/Go package). MUST match cbm_lang_module_is_dir() (internal/cbm/helpers.c)
 * so same-module callee resolution keys against the directory-based def-node
 * QNs in the registry. */
static bool pc_module_is_dir(CBMLanguage lang) {
    return lang == CBM_LANG_JAVA || lang == CBM_LANG_GO;
}

/* Read entire file into heap-allocated buffer. Caller must free(). */
static char *read_file(const char *path, int *out_len) {
    FILE *f = cbm_fopen(path, "rb");
    if (!f) {
        return NULL;
    }

    (void)fseek(f, 0, SEEK_END);
    long size = ftell(f);
    (void)fseek(f, 0, SEEK_SET);

    if (size <= 0 || size > cbm_max_file_bytes()) { /* generous, env-configurable cap (B4) */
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

    size_t nread = fread(buf, SKIP_ONE, size, f);
    (void)fclose(f);

    if (nread > (size_t)size) {
        nread = (size_t)size;
    }
    memset(buf + nread, 0, CBM_TS_LOOKAHEAD_PAD);
    *out_len = (int)nread;
    return buf;
}

/* Format int for logging. Thread-safe via TLS. */
static const char *itoa_log(int val) {
    static CBM_TLS char bufs[PC_RING][CBM_SZ_32];
    static CBM_TLS int idx = 0;
    int i = idx;
    idx = (idx + SKIP_ONE) & PC_RING_MASK;
    snprintf(bufs[i], sizeof(bufs[i]), "%d", val);
    return bufs[i];
}

/* Build per-file import map from cached extraction result or graph buffer edges.
 * Returns parallel arrays of (local_name, module_qn) pairs. Caller frees. */
/* Parse "local_name":"value" from JSON properties string. Returns strdup'd key or NULL. */
static char *extract_local_name_from_json(const char *props_json) {
    if (!props_json) {
        return NULL;
    }
    const char *start = strstr(props_json, "\"local_name\":\"");
    if (!start) {
        return NULL;
    }
    start += strlen("\"local_name\":\"");
    const char *end = strchr(start, '"');
    if (!end || end <= start) {
        return NULL;
    }
    return cbm_strndup(start, end - start);
}

static int build_import_map(cbm_pipeline_ctx_t *ctx, const char *rel_path, CBMLanguage lang,
                            const CBMFileResult *result, const char ***out_keys,
                            const char ***out_vals, int *out_count) {
    *out_keys = NULL;
    *out_vals = NULL;
    *out_count = 0;

    /* The declaration a Java or Kotlin import names was found when the IMPORTS
     * edges were made; the package map is gone by now, and a guess by name is
     * no substitute. The same map as the parallel route's. */
    if (cbm_import_names_declaration(lang)) {
        return cbm_pxc_build_import_map(ctx->gbuf, ctx->project_name, rel_path, lang,
                                        result ? &result->imports : NULL, NULL, out_keys, out_vals,
                                        out_count);
    }

    /* Fast path: build from cached extraction via the SAME resolver that emits
     * the IMPORTS edges. Do NOT use cbm_pipeline_fqn_module(module_path):
     * Python from-imports store "pkg.symbol" (and aliases) in module_path,
     * which is not a filesystem rel-path, so the lookup missed the def node
     * entirely and `from M import f as g` + `g()` emitted no CALLS at all.
     *
     * The parallel twin (pass_parallel.cpp build_import_map) never had this
     * defect — it reads the already-resolved IMPORTS edges out of the graph
     * buffer, so it inherits resolve_import_node's answer by construction. */
    if (result && result->imports.count > 0) {
        const char **keys =
            (const char **)calloc((size_t)result->imports.count, sizeof(const char *));
        const char **vals =
            (const char **)calloc((size_t)result->imports.count, sizeof(const char *));
        int count = 0;
        char *file_qn = cbm_pipeline_fqn_compute(ctx->project_name, rel_path, "__file__");

        for (int i = 0; i < result->imports.count; i++) {
            const CBMImport *imp = &result->imports.items[i];
            if (!imp->local_name || !imp->local_name[0] || !imp->module_path ||
                !cbm_import_binds_runtime_name(imp)) {
                continue; /* annotation-only import (#1277): no CALLS binding */
            }
            const cbm_gbuf_node_t *target =
                cbm_pipeline_resolve_import_node(ctx, rel_path, file_qn, imp, NULL);
            if (!target) {
                target = cbm_pipeline_rust_reexport(ctx, rel_path, imp);
            }
            if (!target) {
                continue;
            }
            keys[count] =
                strdup(imp->local_name_synthesized ? CBM_IMPORT_KEY_STAND_IN : imp->local_name);
            vals[count] = target->qualified_name; /* borrowed from gbuf */
            count++;
        }
        free(file_qn);

        if (count > 0) {
            *out_keys = keys;
            *out_vals = vals;
            *out_count = count;
            return 0;
        }
        free((void *)keys);
        free((void *)vals);
        /* Fall through to the IMPORTS-edge scan when no extraction path
         * resolved — rare now that resolve_import_node is used, but a file
         * whose imports all point outside the project must still pick up any
         * edge the definitions pass managed to emit. */
    }

    /* Slow path: scan graph buffer IMPORTS edges + parse JSON properties */
    char *file_qn = cbm_pipeline_fqn_compute(ctx->project_name, rel_path, "__file__");
    const cbm_gbuf_node_t *file_node = cbm_gbuf_find_by_qn(ctx->gbuf, file_qn);
    free(file_qn);
    if (!file_node) {
        return 0;
    }

    const cbm_gbuf_edge_t **edges = NULL;
    int edge_count = 0;
    int rc = cbm_gbuf_find_edges_by_source_type(ctx->gbuf, file_node->id, "IMPORTS", &edges,
                                                &edge_count);
    if (rc != 0 || edge_count == 0) {
        return 0;
    }

    const char **keys = (const char **)calloc(edge_count, sizeof(const char *));
    const char **vals = (const char **)calloc(edge_count, sizeof(const char *));
    int count = 0;

    for (int i = 0; i < edge_count; i++) {
        const cbm_gbuf_edge_t *e = edges[i];
        const cbm_gbuf_node_t *target = cbm_gbuf_find_by_id(ctx->gbuf, e->target_id);
        if (!target) {
            continue;
        }
        bool stand_in =
            e->properties_json && strstr(e->properties_json, CBM_IMPORT_PROP_STAND_IN) != NULL;
        char *key = stand_in ? strdup(CBM_IMPORT_KEY_STAND_IN)
                             : extract_local_name_from_json(e->properties_json);
        if (key && !stand_in &&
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

/* An unresolved callee the route classifier recognises by name
 * (`Route::get`, `$router->get`, `app.get`) with a path-shaped first argument
 * is a registration (upstream #952 fallback, mirrors the parallel path's
 * callee_suffix fallback; a callee another service family claims is not). */
/* The path a route registration's first argument names: the argument itself
 * when it opens with a slash (and is no comment), or in Go the path of a
 * ServeMux pattern that names a method or host first ("POST /v1/x", upstream
 * #2537; Handle / HandleFunc only). NULL when it names no path. MUST match
 * pass_parallel.cpp find_route_path_in_args. */
static const char *route_reg_path(const CBMCall *call, CBMLanguage lang) {
    const char *arg = call->first_string_arg;
    if (!arg) {
        return NULL;
    }
    if (arg[0] == '/') {
        return cbm_service_pattern_is_comment_text(arg) ? NULL : arg;
    }
    return cbm_pipeline_mux_route_path(call, lang);
}

static bool unresolved_route_registration(const CBMCall *call, CBMLanguage lang) {
    if (cbm_service_pattern_route_method(call->callee_name) == NULL ||
        route_reg_path(call, lang) == NULL) {
        return false;
    }
    cbm_svc_kind_t svc = cbm_service_pattern_match(call->callee_name);
    return svc == CBM_SVC_NONE || svc == CBM_SVC_ROUTE_REG;
}

/* Handle a route registration call: create Route node + HANDLES edge. */
static void handle_route_registration(cbm_pipeline_ctx_t *ctx, const CBMCall *call,
                                      const cbm_gbuf_node_t *source_node, const char *module_qn,
                                      const char **imp_keys, const char **imp_vals, int imp_count,
                                      CBMLanguage lang) {
    char mux_method[CBM_SZ_16];
    const char *method = cbm_pipeline_route_reg_method(call, lang, mux_method, sizeof(mux_method));
    const char *path = route_reg_path(call, lang);
    if (!path) {
        path = call->first_string_arg;
    }
    char route_qn[CBM_ROUTE_QN_SIZE];
    char cpath[CBM_SZ_256];
    snprintf(route_qn, sizeof(route_qn), "__route__%s__%s", method ? method : "ANY",
             cbm_route_canon_path(path, cpath, sizeof(cpath)));
    char route_props[CBM_SZ_256];
    snprintf(route_props, sizeof(route_props), "{\"method\":\"%s\"}", method ? method : "ANY");
    int64_t route_id =
        cbm_gbuf_upsert_node(ctx->gbuf, "Route", path, route_qn, "", 0, 0, route_props);
    char esc_cn[CBM_SZ_256]; /* sliced source text: escape quotes/newlines */
    char esc_fa[CBM_SZ_256];
    cbm_json_escape(esc_cn, sizeof(esc_cn), call->callee_name);
    cbm_json_escape(esc_fa, sizeof(esc_fa), path);
    /* Must exceed both escaped values + wrapper (2 * CBM_SZ_256 + 54) or a long
     * callee/URL pair cuts the blob mid-string — the parallel twin
     * (emit_route_registration) already sizes this at CBM_SZ_1K. */
    char props[CBM_SZ_1K];
    int pn = snprintf(props, sizeof(props),
                      "{\"callee\":\"%s\",\"url_path\":\"%s\",\"via\":\"route_registration\"}",
                      esc_cn, esc_fa);
    cbm_gbuf_insert_edge(ctx->gbuf, source_node->id, route_id, "CALLS",
                         cbm_json_props_checked(props, pn, sizeof(props)));
    if (call->second_arg_name != NULL && call->second_arg_name[0] != '\0') {
        /* Python: an app factory registers its local defs
         * (`app.add_url_rule("/", "index", index)` inside create_app); only the
         * lexical lookup sees a function's locals (#1548). MUST match
         * pass_parallel.cpp. */
        cbm_resolution_t hres = {};
        if (cbm_pipeline_path_is_python(source_node->file_path)) {
            hres = cbm_registry_resolve_lexical(ctx->registry, call->second_arg_name,
                                                call->enclosing_func_qn, module_qn);
        }
        if (!hres.qualified_name) {
            hres = cbm_registry_resolve(ctx->registry, call->second_arg_name, module_qn, imp_keys,
                                        imp_vals, imp_count);
        }
        if (hres.qualified_name != NULL && hres.qualified_name[0] != '\0') {
            const cbm_gbuf_node_t *handler = cbm_gbuf_find_by_qn(ctx->gbuf, hres.qualified_name);
            if (handler != NULL) {
                char hprops[CBM_SZ_1K]; /* must exceed escaped value + wrapper or snprintf cuts the
                                           closing brace */
                char esc_h[CBM_SZ_512];
                cbm_json_escape(esc_h, sizeof(esc_h), hres.qualified_name);
                int hn = snprintf(hprops, sizeof(hprops), "{\"handler\":\"%s\"}", esc_h);
                cbm_gbuf_insert_edge(ctx->gbuf, handler->id, route_id, "HANDLES",
                                     cbm_json_props_checked(hprops, hn, sizeof(hprops)));
            }
        }
    }
}

/* Emit an HTTP/async route edge for a service call. */
/* Build route QN and upsert Route node for HTTP/async edge. */
static int64_t create_svc_route_node(cbm_pipeline_ctx_t *ctx, const char *url, cbm_svc_kind_t svc,
                                     const char *method, const char *broker) {
    char route_qn[CBM_ROUTE_QN_SIZE];
    const char *prefix;
    char cpath[CBM_SZ_256];
    const char *qpath = url;
    if (svc == CBM_SVC_HTTP) {
        prefix = method ? method : "ANY";
        qpath = cbm_route_canon_path(url, cpath, sizeof(cpath));
    } else {
        prefix = broker ? broker : "async";
    }
    snprintf(route_qn, sizeof(route_qn), "__route__%s__%s", prefix, qpath);
    /* Valid-JSON route properties, byte-identical to the parallel path's
     * build_service_route. This used to store the RAW method/broker string
     * (literally `celery`), which is not JSON — it breaks json_extract, the
     * edges table's generated columns, and PRAGMA quick_check on every cache
     * that contains one (#898). */
    char route_props[CBM_SZ_256];
    if (method) {
        snprintf(route_props, sizeof(route_props), "{\"method\":\"%s\"}", method);
    } else if (broker) {
        snprintf(route_props, sizeof(route_props), "{\"broker\":\"%s\"}", broker);
    } else {
        snprintf(route_props, sizeof(route_props), "{}");
    }
    return cbm_gbuf_upsert_node(ctx->gbuf, "Route", url, route_qn, "", 0, 0, route_props);
}

/* Insert an edge, splicing the call-site line (,"line":N) in before the closing
 * brace when one was captured. Mirrors finalize_and_emit() on the parallel path
 * so CALLS edges carry their source line regardless of resolution path. Restricted
 * to CALLS: route/config edge props feed full-only predump passes
 * (create_route_nodes/create_data_flows), so altering them desyncs full vs
 * incremental indexing. */
/* Append a ,"args":[{"i":0,"e":"<expr>","v":"<value>"},...] field onto a CALLS
 * edge's JSON props (the props buffer ends in '}'). The sequential pass omitted
 * this, so data_flow mode had no argument expressions to surface for small
 * (< 50 file) repos that take the sequential path (#514). Mirrors the parallel
 * path's append_args_json shape so both pipelines agree. */
static void calls_append_args(char *props, size_t cap, const CBMCall *call) {
    if (!call || call->arg_count <= 0) {
        return;
    }
    size_t len = strlen(props);
    if (len < SKIP_ONE || props[len - SKIP_ONE] != '}') {
        return;
    }
    /* Overwrite the trailing '}' and rebuild it after the args array. The open
     * bracket is only written when the closing "]}" + NUL is already guaranteed
     * to fit, so this never leaves the blob on a ,"args":[ that no branch below
     * can close. */
    size_t pos = len - SKIP_ONE;
    const size_t open_len = SLEN_ARGS_OPEN;
    if (pos + open_len + PAIR_LEN + SKIP_ONE > cap) {
        return; /* props keeps its trailing '}' — still valid JSON */
    }
    memcpy(props + pos, ",\"args\":[", open_len);
    pos += open_len;
    for (int i = 0; i < call->arg_count; i++) {
        const CBMCallArg *a = &call->args[i];
        char esc_e[CBM_SZ_256];
        cbm_json_escape(esc_e, sizeof(esc_e), a->expr ? a->expr : "");
        /* ,"k":"<keyword>" as on the parallel path: without it f(b=1, a=x) reads
         * as positional and the first parameter seems to receive 1. */
        char key[CBM_SZ_128 + CBM_SZ_16] = "";
        if (a->keyword) {
            char esc_k[CBM_SZ_128];
            cbm_json_escape(esc_k, sizeof(esc_k), a->keyword);
            snprintf(key, sizeof(key), "\"k\":\"%s\",", esc_k);
        }
        char one[CBM_SZ_1K];
        int n;
        if (a->value) {
            char esc_v[CBM_SZ_256];
            cbm_json_escape(esc_v, sizeof(esc_v), a->value);
            n = snprintf(one, sizeof(one), "%s{\"i\":%d,%s\"e\":\"%s\",\"v\":\"%s\"}",
                         i > 0 ? "," : "", a->index, key, esc_e, esc_v);
        } else {
            n = snprintf(one, sizeof(one), "%s{\"i\":%d,%s\"e\":\"%s\"}", i > 0 ? "," : "",
                         a->index, key, esc_e);
        }
        /* snprintf returns the UNtruncated length: a longer item was cut, so
         * copying n bytes would read past `one` — drop the item whole. */
        if (n >= (int)sizeof(one)) {
            break;
        }
        /* Room for the item AND the closing "]}" + NUL. Computed as an addition
         * so a nearly-full buffer cannot underflow the unsigned subtraction
         * cap - pos - PAIR_LEN into a huge value that admits an overflowing
         * memcpy. */
        if (n <= 0 || pos + (size_t)n + PAIR_LEN + SKIP_ONE > cap) {
            break; /* not enough room — close the array with what fits */
        }
        memcpy(props + pos, one, (size_t)n);
        pos += (size_t)n;
    }
    /* The break guard above keeps PAIR_LEN + NUL bytes in reserve, so the array
     * always closes; an unclosed ,"args":[ would be malformed JSON. */
    props[pos++] = ']';
    props[pos++] = '}';
    props[pos] = '\0';
}

/* n is the snprintf return value for the base blob in props: when it signals a
 * truncation the blob is unterminated, so nothing may be spliced onto it and it
 * must never reach the store. */
static void calls_emit_edge(cbm_gbuf_t *gbuf, int64_t src, int64_t tgt, const char *type,
                            char *props, size_t cap, int n, const CBMCall *call) {
    if (n <= 0 || (size_t)n >= cap) {
        cbm_gbuf_insert_edge(gbuf, src, tgt, type, CBM_JSON_EMPTY_OBJECT);
        return;
    }
    if (call && call->start_line > 0 && strcmp(type, "CALLS") == 0) {
        size_t len = strlen(props);
        if (len >= SKIP_ONE && props[len - SKIP_ONE] == '}' && len + CBM_SZ_32 < cap) {
            snprintf(props + len - SKIP_ONE, cap - (len - SKIP_ONE), ",\"line\":%d}",
                     call->start_line);
        }
    }
    if (call && strcmp(type, "CALLS") == 0) {
        calls_append_args(props, cap, call);
    }
    cbm_gbuf_insert_edge(gbuf, src, tgt, type, props);
}

static void emit_http_async_edge(cbm_pipeline_ctx_t *ctx, const CBMCall *call,
                                 const cbm_gbuf_node_t *source, const cbm_gbuf_node_t *target,
                                 const cbm_resolution_t *res, cbm_svc_kind_t svc,
                                 bool suppress_plain_calls) {
    const char *url_or_topic = call->first_string_arg;
    bool is_url = (url_or_topic && url_or_topic[0] != '\0' &&
                   (url_or_topic[0] == '/' || strstr(url_or_topic, "://") != NULL));
    bool is_topic = (url_or_topic && url_or_topic[0] != '\0' && svc == CBM_SVC_ASYNC &&
                     strlen(url_or_topic) > PAIR_LEN);
    if (!is_url && !is_topic) {
        /* No URL/topic → this is not a real service call; the svc kind was a
         * substring coincidence in the resolved QN (e.g. "SalesforceRestClient"
         * matches the "RestClient" HTTP lib). Emit a plain CALLS edge — unless a
         * weak TS/JS member-call match should be suppressed (#592/#606). */
        /* !target: the service-pattern call sites pass NULL (the route node is
         * synthesized below) behind a hand-duplicated copy of the is_url/
         * is_topic predicate above. While the copies agree this branch is
         * unreachable for them — but a drift between the two would turn
         * target->id into a null dereference (clang-analyzer traced exactly
         * that), and with no callee node there is nothing to emit anyway. */
        if (suppress_plain_calls || !target) {
            return;
        }
        char esc_callee[CBM_SZ_256];
        cbm_json_escape(esc_callee, sizeof(esc_callee), call->callee_name);
        char props[CBM_SZ_512];
        int n = snprintf(props, sizeof(props),
                         "{\"callee\":\"%s\",\"confidence\":%.2f,\"strategy\":\"%s\","
                         "\"candidates\":%d}",
                         esc_callee, res->confidence, res->strategy ? res->strategy : "unknown",
                         res->candidate_count);
        calls_emit_edge(ctx->gbuf, source->id, target->id, "CALLS", props, sizeof(props), n, call);
        return;
    }
    const char *edge_type = (svc == CBM_SVC_HTTP) ? "HTTP_CALLS" : "ASYNC_CALLS";
    const char *method =
        (svc == CBM_SVC_HTTP) ? cbm_service_pattern_http_method(call->callee_name) : NULL;
    if (svc == CBM_SVC_HTTP && !method && res && res->qualified_name) {
        /* `use reqwest::get; get(url)`: the verb is in the resolved name. */
        method = cbm_service_pattern_http_method(res->qualified_name);
    }
    const char *broker =
        (svc == CBM_SVC_ASYNC) ? cbm_service_pattern_broker(res->qualified_name) : NULL;
    int64_t route_id = create_svc_route_node(ctx, url_or_topic, svc, method, broker);
    char esc_callee[CBM_SZ_256];
    char esc_url[CBM_SZ_256];
    cbm_json_escape(esc_callee, sizeof(esc_callee), call->callee_name);
    cbm_json_escape(esc_url, sizeof(esc_url), url_or_topic);
    /* Incremental build mirroring the parallel path's
     * emit_http_async_service_edge: the old single format string closed the
     * method value's quote but not the broker's, emitting
     * "broker":"celery} on EVERY brokered ASYNC_CALLS edge — and its fixup
     * only handled truncation (it tested for a MISSING '}', which the format
     * string always supplies), so it never fired in the normal case (#898). */
    /* Sized to hold BOTH escaped values plus the wrapper (2 * CBM_SZ_256 + 26 +
     * method/broker); at CBM_SZ_512 a long callee/URL pair truncated the blob and
     * every branch below then declined to close it, storing an unterminated
     * "url_path" string on an edge whose url_path_gen generated column makes
     * json_extract — and PRAGMA quick_check — fail.
     * The call's args and the closing brace come from the parallel path's own
     * formatter (cbm_pipeline_close_call_props, upstream a7016270), so a
     * service edge is byte-identical whichever pass emits it. */
    char props[CBM_SZ_2K];
    int n = snprintf(props, sizeof(props), "{\"callee\":\"%s\",\"url_path\":\"%s\"", esc_callee,
                     esc_url);
    if (method && n > 0 && (size_t)n < sizeof(props)) {
        n += snprintf(props + n, sizeof(props) - (size_t)n, ",\"method\":\"%s\"", method);
    }
    if (broker && n > 0 && (size_t)n < sizeof(props)) {
        n += snprintf(props + n, sizeof(props) - (size_t)n, ",\"broker\":\"%s\"", broker);
    }
    bool closed = cbm_pipeline_close_call_props(props, n, call, false);
    cbm_gbuf_insert_edge(ctx->gbuf, source->id, route_id, edge_type,
                         closed ? props : CBM_JSON_EMPTY_OBJECT);
}

/* Classify a resolved call and emit the appropriate edge. */
/* When suppress_plain_calls is true (a TS/JS/TSX weak short-name member-call
 * match, #592/#606), the route/HTTP/ASYNC/CONFIG/RPC service classifications below
 * still run — only the plain CALLS fall-through is skipped, so a fabricated
 * project edge is dropped while every service edge stays main-identical. */
static void emit_classified_edge(cbm_pipeline_ctx_t *ctx, const CBMCall *call,
                                 const cbm_gbuf_node_t *source, const cbm_gbuf_node_t *target,
                                 const cbm_resolution_t *res, const char *module_qn,
                                 const char **imp_keys, const char **imp_vals, int imp_count,
                                 bool suppress_plain_calls, CBMLanguage lang) {
    /* An in-graph target's QN starts with the project name, which is not
     * library evidence (upstream cdb7a293): a project named "Dio" made every
     * call into it an HTTP client call. MUST match pass_parallel.cpp's
     * emit_service_edge. */
    cbm_svc_kind_t svc = cbm_service_pattern_match_in_project(
        res->qualified_name, target && target->qualified_name && res->qualified_name &&
                                     strcmp(target->qualified_name, res->qualified_name) == 0
                                 ? ctx->project_name
                                 : NULL);
    /* A comment also opens with a slash; it is not a route path (mirrors
     * pass_parallel.cpp's is_route_path_shaped). route_reg_path also reads a
     * Go ServeMux pattern (upstream #2537). */
    if (svc == CBM_SVC_ROUTE_REG && route_reg_path(call, lang) != NULL) {
        handle_route_registration(ctx, call, source, module_qn, imp_keys, imp_vals, imp_count,
                                  lang);
        return;
    }
    if (svc == CBM_SVC_HTTP || svc == CBM_SVC_ASYNC) {
        emit_http_async_edge(ctx, call, source, target, res, svc, suppress_plain_calls);
        return;
    }
    if (svc == CBM_SVC_CONFIG) {
        char esc_c[CBM_SZ_256];
        char esc_k[CBM_SZ_256];
        cbm_json_escape(esc_c, sizeof(esc_c), call->callee_name);
        cbm_json_escape(esc_k, sizeof(esc_k), call->first_string_arg ? call->first_string_arg : "");
        /* Two CBM_SZ_256 escapes + wrapper overflow CBM_SZ_512. */
        char props[CBM_SZ_1K];
        int n =
            snprintf(props, sizeof(props), "{\"callee\":\"%s\",\"key\":\"%s\",\"confidence\":%.2f}",
                     esc_c, esc_k, res->confidence);
        calls_emit_edge(ctx->gbuf, source->id, target->id, "CONFIGURES", props, sizeof(props), n,
                        call);
        return;
    }
    if (cbm_pipeline_emit_rpc_edge(ctx->gbuf, source, call, res, svc, suppress_plain_calls)) {
        return;
    }
    if (suppress_plain_calls) {
        return; /* weak TS/JS member-call match with an unresolved receiver (#606) */
    }
    char esc_c2[CBM_SZ_256];
    cbm_json_escape(esc_c2, sizeof(esc_c2), call->callee_name);
    char props[CBM_SZ_512];
    int n = snprintf(
        props, sizeof(props),
        "{\"callee\":\"%s\",\"confidence\":%.2f,\"strategy\":\"%s\",\"candidates\":%d}", esc_c2,
        res->confidence, res->strategy ? res->strategy : "unknown", res->candidate_count);
    calls_emit_edge(ctx->gbuf, source->id, target->id, "CALLS", props, sizeof(props), n, call);
}

/* Find source node for a call: enclosing function or file node. */
static const cbm_gbuf_node_t *calls_find_source(cbm_pipeline_ctx_t *ctx, const char *rel,
                                                const char *enclosing_qn) {
    const cbm_gbuf_node_t *src = NULL;
    if (enclosing_qn) {
        src = cbm_gbuf_find_by_qn(ctx->gbuf, enclosing_qn);
        /* A class-level call in a directory-module language carries the
         * DIRECTORY module QN, which hits the shared Folder/Project node —
         * attribute to this file's File node instead (#787). */
        if (cbm_pipeline_node_is_dir_container(src)) {
            src = NULL;
        }
    }
    if (!src) {
        char *fqn = cbm_pipeline_fqn_compute(ctx->project_name, rel, "__file__");
        src = cbm_gbuf_find_by_qn(ctx->gbuf, fqn);
        free(fqn);
    }
    return src;
}

/* Per-file LSP join index, the sequential twin of resolve_file_calls'
 * lsp_idx (pass_parallel.cpp): "caller_qn|leaf" -> best resolution, built
 * once per file. Without it every call scanned every resolved row, which is
 * O(calls x resolved) per file -- 32,000 calls in one generated function
 * cost minutes once the #1527 port stopped truncating the LSP output. */
static void seq_lsp_idx_free_key(const char *key, void *value, void *ud) {
    (void)value;
    (void)ud;
    free((char *)key);
}

static void seq_lsp_idx_put(CBMHashTable *idx, const char *caller_qn, const char *name,
                            const CBMResolvedCall *rc_e) {
    if (!name || !name[0]) {
        return;
    }
    char key[CBM_SZ_1K];
    int kn = cbm_pipeline_lsp_key(key, sizeof(key), caller_qn, name, rc_e->source_byte);
    if (kn <= 0 || kn >= (int)sizeof(key)) {
        return;
    }
    const auto *existing = (const CBMResolvedCall *)cbm_ht_get(idx, key);
    if (!existing) {
        char *kdup = strdup(key);
        if (kdup) {
            cbm_ht_set(idx, kdup, (void *)rc_e);
        }
    } else if (rc_e->confidence > existing->confidence) {
        const char *skey = cbm_ht_get_key(idx, key);
        if (skey) {
            cbm_ht_set(idx, skey, (void *)rc_e);
        }
    }
}

static CBMHashTable *seq_lsp_idx_build(const CBMFileResult *result) {
    if (result->calls.count <= 0 || result->resolved_calls.count <= 0) {
        return NULL;
    }
    CBMHashTable *idx = cbm_ht_create((uint32_t)result->resolved_calls.count * 4u + 16u);
    if (!idx) {
        return NULL;
    }
    for (int i = 0; i < result->resolved_calls.count; i++) {
        const CBMResolvedCall *rc_e = &result->resolved_calls.items[i];
        if (!rc_e->caller_qn || !rc_e->callee_qn ||
            (rc_e->confidence < CBM_LSP_CONFIDENCE_FLOOR &&
             !cbm_pipeline_rust_external_row(rc_e))) {
            continue;
        }
        const char *short_name = cbm_lsp_bare_segment(rc_e->callee_qn);
        seq_lsp_idx_put(idx, rc_e->caller_qn, short_name, rc_e);
        if (rc_e->reason && cbm_lsp_strategy_matches_on_reason(rc_e->strategy)) {
            const char *reason_leaf = cbm_lsp_bare_segment(rc_e->reason);
            if (reason_leaf && strcmp(reason_leaf, short_name) != 0) {
                seq_lsp_idx_put(idx, rc_e->caller_qn, reason_leaf, rc_e);
            }
        }
    }
    return idx;
}

static void seq_lsp_idx_free(CBMHashTable *idx) {
    if (idx) {
        cbm_ht_foreach(idx, seq_lsp_idx_free_key, NULL);
        cbm_ht_free(idx);
    }
}

/* Same lookup as the parallel driver: the index is authoritative for a
 * fitting key unless JVM tail matching is allowed; otherwise scan. */
static const CBMResolvedCall *seq_lsp_lookup(const CBMHashTable *idx,
                                             const CBMResolvedCallArray *lsp_calls,
                                             const CBMCall *call, bool allow_tail) {
    if (idx && call->enclosing_func_qn) {
        const char *call_leaf = cbm_pipeline_call_callee_leaf(call->callee_name);
        char key[CBM_SZ_1K];
        int kn = call_leaf ? cbm_pipeline_lsp_key(key, sizeof(key), call->enclosing_func_qn,
                                                  call_leaf, call->source_byte)
                           : -1;
        if (kn > 0 && kn < (int)sizeof(key)) {
            const auto *hit = (const CBMResolvedCall *)cbm_ht_get(idx, key);
            if (!hit && call->source_byte) {
                cbm_pipeline_lsp_key(key, sizeof(key), call->enclosing_func_qn, call_leaf, 0);
                hit = (const CBMResolvedCall *)cbm_ht_get(idx, key);
            }
            if (hit || !allow_tail) {
                return hit;
            }
        }
    }
    return cbm_pipeline_find_lsp_resolution(lsp_calls, call, allow_tail);
}

/* Resolve one call and emit the appropriate edge. Returns 1 if resolved, 0 if not. */
static int resolve_single_call(cbm_pipeline_ctx_t *ctx, CBMCall *call, const CBMFileResult *result,
                               const CBMResolvedCallArray *lsp_calls, const CBMHashTable *lsp_idx,
                               const char *rel, const char *module_qn, const char **imp_keys,
                               const char **imp_vals, int imp_count, CBMLanguage lang,
                               const CBMImportArray *imports, cbm_pipeline_go_sites_t *go_sites) {
    const cbm_gbuf_node_t *source_node = calls_find_source(ctx, rel, call->enclosing_func_qn);
    if (!source_node) {
        return 0;
    }

    /* LSP-resolved calls take precedence over registry-textual matching.
     * Unique-tail fallbacks are JVM-only (see cbm_pipeline_lsp_allow_tail_match). */
    bool allow_tail = cbm_pipeline_lsp_allow_tail_match(lang);
    const CBMResolvedCall *lsp = seq_lsp_lookup(lsp_idx, lsp_calls, call, allow_tail);
    if (lsp) {
        const cbm_gbuf_node_t *target_node =
            cbm_pipeline_lsp_target_node(ctx->gbuf, ctx->project_name, lsp->callee_qn, allow_tail);
        if (target_node && source_node->id != target_node->id) {
            /* LSP textual fallbacks can also name data (a static import of a
             * field, `activeCount()`): a Java call never targets a Variable or
             * a Field (upstream 321dcb63). The parallel twin applies the same
             * guard to its LSP target in resolve_file_calls. */
            if (cbm_java_suppress_call_to_data_member(lang == CBM_LANG_JAVA, target_node->label)) {
                return 0;
            }
            cbm_resolution_t res = {0};
            /* Use the gbuf node's QN so downstream edge props show the canonical
             * project-qualified form even when fallback prefixed the project. */
            res.qualified_name = target_node->qualified_name;
            res.confidence = lsp->confidence;
            res.strategy = lsp->strategy;
            res.candidate_count = 1;
            emit_classified_edge(ctx, call, source_node, target_node, &res, module_qn, imp_keys,
                                 imp_vals, imp_count, false, lang);
            return SKIP_ONE;
        }
    }

    if (call->requires_typed_resolution)
        return 0;

    /* Service-pattern HTTP/ASYNC client call (`requests.get(url)`): the service
     * signal lives in the callee_name. The registry can mis-resolve such a call
     * to a spurious builtin short-name match (e.g. `requests.get` ->
     * `builtins.dict.get` via "get", strategy unique_name), which is non-empty
     * and not an HTTP pattern, so BOTH the empty-resolution and resolved-QN
     * service checks below miss it and the call is dropped. Detect it on the
     * callee_name FIRST so the HTTP_CALLS/ASYNC_CALLS edge is emitted regardless
     * (target is a synthesized route node, not the unindexed library). (#523) */
    /* #2053: a Rust call the LSP placed on an EXTERNAL symbol (std's
     * Path::join, a seeded crate API) is resolved — it just has no graph node.
     * The textual registry would bind it to a same-named project method
     * instead, so the registry is skipped and the empty-resolution service
     * fallbacks below classify the call. MUST match pass_parallel.cpp. */
    bool rust_external = cbm_pipeline_rust_external_call(
        lang, lsp, call, ctx->gbuf, ctx->project_name, rel, imp_keys, imp_count);
    bool external =
        rust_external || (lsp && cbm_pipeline_cpp_std_target(lang, lsp->strategy, lsp->callee_qn));
    /* A PHP call on a proven vendor class is classified by that class
     * (#1186): it skips the registry below, so the route-verb fallback would
     * otherwise mint a route registration for `GuzzleClient::get('/x')`. An
     * LSP row with a graph target returned above. MUST match pass_parallel.cpp. */
    cbm_svc_kind_t csvc;
    const char *svc_name = cbm_pipeline_service_name(call, lsp, rust_external, &csvc);
    if (csvc == CBM_SVC_HTTP || csvc == CBM_SVC_ASYNC) {
        const char *cu = call->first_string_arg;
        bool chas_url = cu && cu[0] != '\0' &&
                        (cu[0] == '/' || strstr(cu, "://") != NULL ||
                         (csvc == CBM_SVC_ASYNC && strlen(cu) > PAIR_LEN));
        if (chas_url) {
            cbm_resolution_t svc_res = {.qualified_name = svc_name,
                                        .strategy = "service_pattern",
                                        .confidence = PC_SVC_PATTERN_CONF,
                                        .candidate_count = 0};
            emit_http_async_edge(ctx, call, source_node, NULL, &svc_res, csvc, false);
            return SKIP_ONE;
        }
    }

    /* #1186: a PHP call on a vendor type (`new Request`, `Request::make`, or a
     * receiver the LSP typed as an imported vendor class) takes the LSP result
     * or no target: a same-named project symbol found by name alone is never
     * the vendor's. So does a Python request on an HTTP library's client.
     * Service classification below still runs. Mirrors pass_parallel.cpp. */
    bool vendor_call = (lang == CBM_LANG_PHP && cbm_pipeline_php_vendor_call(result, call)) ||
                       cbm_pipeline_lsp_external_receiver(lsp);
    cbm_resolution_t res = {0};
    if (!external && !vendor_call) {
        /* Python LEGB fallback first (#1548; MUST match pass_parallel.cpp). */
        char tscope[CBM_SZ_1K];
        res = cbm_registry_resolve_call_site(
            ctx->registry, call, result ? &result->imports : NULL, ctx->project_name, module_qn,
            imp_keys, imp_vals, imp_count, lang,
            cbm_pipeline_caller_test_scope(source_node, ctx->project_name, rel, lang, tscope,
                                           sizeof(tscope)));
        if (cbm_pipeline_rust_own_crate_miss(lang, lsp, ctx->project_name, res.qualified_name,
                                             res.strategy)) {
            res = {};
        }
    }
    if (!res.qualified_name || res.qualified_name[0] == '\0') {
        /* Resolution is empty when the callee belongs to an EXTERNAL client
         * library whose source is not in the indexed tree (e.g. `requests.get`,
         * `httpx.post`) — the import map skips it (no node) and no project symbol
         * matches. The service-pattern signal lives in the RAW callee_name
         * ("requests.get" contains "requests"), so classify on that and emit the
         * HTTP_CALLS/ASYNC_CALLS edge directly (target is a synthesized route
         * node, not the absent library). Without this the call is dropped and
         * cross-repo matching finds no edge to match (#523). The parallel path
         * has the equivalent empty-resolution fallback in resolve_file_calls.
         *
         * Native `fetch()` (#856) belongs here too, not in the substring
         * tables above: it only counts as the global API once resolution has
         * already failed to find a local/imported `fetch` definition. */
        /* Route registration on an unresolvable callee (upstream #952):
         * facade-style Laravel (`Route::get('/x', ...)`) — the facade class
         * lives in vendor/ and is never indexed, so resolution is ALWAYS empty
         * in real apps. Classify by callee suffix + path-shaped first arg like
         * the parallel path's callee_suffix fallback. */
        if (!cbm_pipeline_rust_not_a_route(lang, lsp, ctx->project_name, csvc) &&
            unresolved_route_registration(call, lang)) {
            handle_route_registration(ctx, call, source_node, module_qn, imp_keys, imp_vals,
                                      imp_count, lang);
            return SKIP_ONE;
        }
        cbm_svc_kind_t esvc = cbm_service_pattern_match(call->callee_name);
        if (esvc == CBM_SVC_NONE && cbm_service_pattern_is_global_fetch(call->callee_name)) {
            esvc = CBM_SVC_HTTP;
        }
        if (esvc == CBM_SVC_HTTP || esvc == CBM_SVC_ASYNC) {
            const char *u = call->first_string_arg;
            bool has_url_or_topic = u && u[0] != '\0' &&
                                    (u[0] == '/' || strstr(u, "://") != NULL ||
                                     (esvc == CBM_SVC_ASYNC && strlen(u) > PAIR_LEN));
            if (has_url_or_topic) {
                cbm_resolution_t svc_res = {.qualified_name = call->callee_name,
                                            .strategy = "service_pattern",
                                            .confidence = PC_SVC_PATTERN_CONF,
                                            .candidate_count = 0};
                emit_http_async_edge(ctx, call, source_node, NULL, &svc_res, esvc, false);
                return SKIP_ONE;
            }
        }
        return 0;
    }

    /* Perl call-graph noise guard (#476). Perl has no LSP resolver, so the
     * generic registry chain is the only resolver; for builtins (push/shift/
     * keys/...) and method calls ($obj->m with an unresolved receiver), a *weak*
     * cross-file short-name match to a project sub sharing the name is almost
     * always a false positive. Suppress only those weak matches; KEEP the
     * high-confidence same_module / import_map strategies so a genuine
     * same-file or imported call to a builtin-named sub still resolves. Gated
     * to Perl — other languages are unaffected. */
    if (cbm_perl_suppress_generic_match(lang == CBM_LANG_PERL, call->is_method, call->callee_name,
                                        res.strategy)) {
        return 0;
    }

    /* Dynamic-language weak-member suppression (#592/#606/#1276). A member call
     * x.foo() only reaches the registry when the language's LSP could not
     * resolve the receiver type (the LSP block above already returned for
     * type-resolved calls, including the "resolved but target out of gbuf"
     * fall-through). Binding such a call by a weak short-name strategy
     * fabricates an edge (`re.test()` -> a project `test`,
     * `accelerator.print()` -> MockAccelerator.print). Rather than drop it here
     * — which would also skip the service bypasses below and
     * emit_classified_edge's route/HTTP/CONFIG branches — defer to
     * emit_classified_edge and suppress ONLY the plain-CALLS fall-through, so
     * every service edge stays main-identical. res.strategy may be lsp_* here;
     * the helper's explicit drop-list leaves lsp_* untouched.
     *
     * Bare-call local-binding suppression rides the same flag: a bare `run()`
     * has no receiver for the member guard to reason about, but when `run` is a
     * parameter of an enclosing scope it cannot be the module-level `run`.
     * cbm_suppress_weak_call owns the language set for both guards. */
    bool drop_plain_call =
        cbm_suppress_weak_call(lang, call, res.strategy) ||
        /* Go selector guard (#1906): its own predicate (an unpenalized
         * unique_name is kept, unlike the shared gate) -- MUST match
         * pass_parallel.cpp exactly. */
        cbm_go_suppress_weak_method_match(lang == CBM_LANG_GO, call->is_method, res.strategy,
                                          res.confidence) ||
        /* A Go call on a type or package the LSP places outside the project is
         * no namesake of this project's. MUST match pass_parallel.cpp. */
        (lang == CBM_LANG_GO && cbm_pipeline_go_name_guess_foreign(
                                    go_sites, lsp_calls, call, res.strategy, imports, imp_keys,
                                    imp_count, ctx->registry, ctx->gbuf, ctx->project_name)) ||
        /* Import-binding suppression (#2127): an external `from m import f`
         * binds `f` for the whole module, so a weak short-name match onto a
         * project `X.f` outside m is fabricated. Python-only (the import
         * paths are module chains) -- MUST match pass_parallel.cpp exactly. */
        (lang == CBM_LANG_PYTHON && cbm_suppress_weak_import_bound_call(true, true, res.strategy) &&
         cbm_python_import_binding_contradicts(imports, call->callee_name, res.qualified_name,
                                               ctx->gbuf, ctx->project_name, rel)) ||
        /* External-import shadow (#1355): `import { eq } from "drizzle-orm"`
         * binds `eq` to a package outside the tree, so a project-wide
         * same-name guess must not become a CALLS edge to an unrelated
         * project `eq`. Joined here, not returned early, so a route
         * registration through a package import still mints its Route.
         * MUST match pass_parallel.cpp exactly. */
        cbm_suppress_external_import_call(lang, call->callee_name, res.strategy, imports, imp_keys,
                                          imp_count) ||
        /* Same-module bound-receiver suppression (#1128): `axios.get()` with
         * axios imported must not bind the `get` this file happens to define.
         * The language list is inside the helper -- MUST match pass_parallel.cpp. */
        cbm_suppress_same_module_bound_receiver(lang, call->is_method, call->callee_name,
                                                res.qualified_name, res.strategy, imports,
                                                call->receiver_is_amd_dependency) ||
        /* PHP receiver typed as an unindexed class (#606, upstream 5fd9e4f3):
         * the sub-floor php_method_typed_unindexed row vetoes a weak name
         * guess. MUST match pass_parallel.cpp exactly. */
        (lang == CBM_LANG_PHP && cbm_suppress_weak_member_match(true, true, res.strategy) &&
         cbm_pipeline_php_receiver_type_unindexed(lsp_calls, call, ctx->registry));

    /* Service-pattern HTTP/ASYNC calls to an EXTERNAL client library (e.g.
     * `requests.get("/api/orders/{id}")`) resolve to a QN containing the library
     * name ("requests"), but that library is not in the indexed tree so
     * cbm_gbuf_find_by_qn returns NULL. The edge target for such calls is a
     * SYNTHESIZED route node (create_svc_route_node), not the library node, so
     * the missing target must NOT drop the call — otherwise no HTTP_CALLS edge
     * is written and cross-repo matching finds nothing (#523). Emit directly
     * when the call carries a URL/topic first argument. */
    const cbm_gbuf_node_t *target_node = cbm_gbuf_find_by_qn(ctx->gbuf, res.qualified_name);
    /* An in-graph QN carries the project name, which is not library evidence
     * (upstream cdb7a293). */
    cbm_svc_kind_t svc = cbm_service_pattern_match_in_project(
        res.qualified_name, target_node ? ctx->project_name : NULL);
    if (svc == CBM_SVC_HTTP || svc == CBM_SVC_ASYNC) {
        const char *u = call->first_string_arg;
        bool has_url_or_topic = u && u[0] != '\0' &&
                                (u[0] == '/' || strstr(u, "://") != NULL ||
                                 (svc == CBM_SVC_ASYNC && strlen(u) > PAIR_LEN));
        if (has_url_or_topic) {
            emit_http_async_edge(ctx, call, source_node, NULL, &res, svc, false);
            return SKIP_ONE;
        }
    }

    if (!target_node || source_node->id == target_node->id) {
        return 0;
    }
    /* A C++ call whose name alone found a member of a class the caller is
     * provably no part of. MUST match pass_parallel.cpp exactly. */
    if (cbm_cpp_suppress_foreign_member_call(ctx->gbuf, lang, module_qn, call->callee_name,
                                             source_node, target_node, res.strategy)) {
        return 0;
    }
    /* A call that resolved onto a struct Field: refused across languages and
     * for a bare C call; a C/C++ member call takes the Field its object's type
     * names instead of the one the member name happened to find, and with an
     * untyped object only a member name the project holds exactly once.
     * Twin of pass_parallel.cpp resolve_file_calls. */
    switch (cbm_call_onto_field_policy(lang, call->callee_name, target_node->label,
                                       target_node->file_path)) {
    case CBM_FIELD_CALL_DROP:
        return 0;
    case CBM_FIELD_CALL_BY_OWNER: {
        bool typed = false;
        target_node = cbm_pipeline_c_member_call_field(&result->field_refs, NULL, ctx->gbuf,
                                                       ctx->project_name, call->enclosing_func_qn,
                                                       call->callee_name, &typed);
        if (!target_node && !typed) {
            const char *only = cbm_registry_unique_field_qn(
                ctx->registry, cbm_lsp_bare_segment(call->callee_name));
            target_node = only ? cbm_gbuf_find_by_qn(ctx->gbuf, only) : NULL;
        }
        if (!target_node || source_node->id == target_node->id) {
            return 0;
        }
        res.qualified_name = target_node->qualified_name;
        res.strategy = typed ? "lsp_field_access" : "unique_name";
        break;
    }
    case CBM_FIELD_CALL_KEEP:
        break;
    }
    /* #725: suffix_match is language-agnostic and will attach a Python
     * Store.commit() call to a JS function named commit (or a Bash main to a
     * Python main); a textual Go call match never binds a struct Field node. */
    if (cbm_suppress_call_target(lang, target_node, res.strategy)) {
        /* Refusing a cross-language binding leaves the callee unresolved, and
         * an unresolved route-registration callee is still a registration:
         * `Route::get('/x', ...)` beside a JS `get`, `app.get('/x', h)` beside
         * a Python `get`. Give it the same Route the unresolved-callee
         * fallback above mints, and nothing else. Dropping the whole call lost
         * every GET registration in a mixed-language repo while POST (no
         * `post` to collide with) survived (upstream 124c5e29). */
        if (cbm_suppress_cross_language_suffix_match(lang, target_node->file_path, res.strategy) &&
            unresolved_route_registration(call, lang)) {
            handle_route_registration(ctx, call, source_node, module_qn, imp_keys, imp_vals,
                                      imp_count, lang);
            return SKIP_ONE;
        }
        return 0;
    }
    /* A bare Go `init(...)` calls a local closure or parameter: never a
     * package init (unreferable in Go) and never a same-named method found by
     * name alone -- see cbm_go_suppress_bare_init_bind. MUST match
     * pass_parallel.cpp exactly. */
    if (cbm_go_suppress_bare_init_bind(lang == CBM_LANG_GO, call->is_method, call->callee_name,
                                       res.strategy, target_node->label)) {
        return 0;
    }
    /* No Go file outside the tests calls a definition of a _test.go file
     * (upstream 059d64a0). A route registration whose verb is also the name of a
     * test helper still gets its Route. MUST match pass_parallel.cpp exactly. */
    if (cbm_go_suppress_non_test_to_test(lang, rel, target_node->file_path, res.strategy)) {
        if (unresolved_route_registration(call, lang)) {
            handle_route_registration(ctx, call, source_node, module_qn, imp_keys, imp_vals,
                                      imp_count, lang);
            return SKIP_ONE;
        }
        return 0;
    }
    /* A Java call never targets data — see cbm_java_suppress_call_to_data_member
     * (upstream f4c89711). The language gate lives here, as with the guards
     * above, and MUST match pass_parallel.cpp exactly or the two resolvers
     * diverge. */
    if (cbm_java_suppress_call_to_data_member(lang == CBM_LANG_JAVA, target_node->label)) {
        return 0;
    }
    emit_classified_edge(ctx, call, source_node, target_node, &res, module_qn, imp_keys, imp_vals,
                         imp_count, drop_plain_call, lang);
    return SKIP_ONE;
}

static CBMFileResult *calls_get_or_extract(cbm_pipeline_ctx_t *ctx, int idx,
                                           const cbm_file_info_t *fi, bool *owned) {
    *owned = false;
    if (ctx->result_cache && ctx->result_cache[idx]) {
        return ctx->result_cache[idx];
    }
    int slen = 0;
    char *src = read_file(fi->path, &slen);
    if (!src) {
        return NULL;
    }
    /* The repository root resolves the C-family #include lookup (upstream
     * 0fe36012); the same as the definitions pass, so a re-extract matches. */
    const CBMExtractOptions extract_options = {.repo_root = ctx->repo_path};
    CBMFileResult *r = cbm_extract_file_with_options(
        src, slen, fi->language, ctx->project_name, fi->rel_path, CBM_EXTRACT_BUDGET,
        cbm_cc_index_defines(ctx->cc_index, fi->rel_path),
        cbm_cc_index_includes(ctx->cc_index, fi->rel_path), &extract_options);
    free(src);
    if (r) {
        *owned = true;
    }
    return r;
}

int cbm_pipeline_pass_calls(cbm_pipeline_ctx_t *ctx, const cbm_file_info_t *files, int file_count) {
    cbm_log_info("pass.start", "pass", "calls", "files", itoa_log(file_count));

    int total_calls = 0;
    int resolved = 0;
    int unresolved = 0;
    int errors = 0;

    for (int i = 0; i < file_count; i++) {
        if (cbm_pipeline_check_cancel(ctx)) {
            return CBM_NOT_FOUND;
        }

        const char *rel = files[i].rel_path;
        bool result_owned = false;
        CBMFileResult *result = calls_get_or_extract(ctx, i, &files[i], &result_owned);
        if (!result) {
            errors++;
            continue;
        }

        cbm_materialize_deferred_cpp_operators(result);
        if (result->calls.count == 0) {
            if (result_owned) {
                cbm_free_result(result);
            }
            continue;
        }

        /* Build import map for this file */
        const char **imp_keys = NULL;
        const char **imp_vals = NULL;
        int imp_count = 0;
        build_import_map(ctx, rel, files[i].language, result, &imp_keys, &imp_vals, &imp_count);

        /* Compute module QN for same-module resolution (directory-based for
         * Java/Go so it matches their def-node QNs in the registry). */
        char *module_qn = cbm_pipeline_fqn_module_dir(ctx->project_name, rel,
                                                      pc_module_is_dir(files[i].language));

        /* C/C++: the receiver gate's include evidence (registry.cpp). */
        if (files[i].language == CBM_LANG_C || files[i].language == CBM_LANG_CPP) {
            char *file_qn = cbm_pipeline_fqn_compute(ctx->project_name, rel, "__file__");
            cbm_registry_include_scope_begin(ctx->gbuf, cbm_gbuf_find_by_qn(ctx->gbuf, file_qn));
            free(file_qn);
        }

        cbm_registry_index_file_begin(ctx->gbuf, rel);

        /* Resolve each call */
        cbm_gbuf_set_edge_writer(ctx->gbuf, NULL, rel);
        CBMHashTable *lsp_idx = seq_lsp_idx_build(result);
        cbm_pipeline_go_sites_t go_sites = {};
        for (int c = 0; c < result->calls.count; c++) {
            CBMCall *call = &result->calls.items[c];
            if (!call->callee_name) {
                continue;
            }
            total_calls++;
            if (resolve_single_call(ctx, call, result, &result->resolved_calls, lsp_idx, rel,
                                    module_qn, imp_keys, imp_vals, imp_count, files[i].language,
                                    &result->imports, &go_sites)) {
                resolved++;
            } else {
                unresolved++;
            }
        }
        seq_lsp_idx_free(lsp_idx);
        cbm_gbuf_set_edge_writer(ctx->gbuf, NULL, NULL);
        cbm_pipeline_go_sites_free(&go_sites);
        cbm_registry_include_scope_end();
        cbm_registry_index_file_end();

        free(module_qn);
        free_import_map(imp_keys, imp_vals, imp_count);
        if (result_owned) {
            cbm_free_result(result);
        }
    }

    cbm_log_info("pass.done", "pass", "calls", "total", itoa_log(total_calls), "resolved",
                 itoa_log(resolved), "unresolved", itoa_log(unresolved), "errors",
                 itoa_log(errors));

    /* Additional pattern-based edge passes run after normal call resolution */
    cbm_pipeline_pass_fastapi_depends(ctx, files, file_count);

    return 0;
}

/* ── FastAPI Depends() tracking ──────────────────────────────────── */
/* Scans Python function signatures for Depends(func_ref) patterns and
 * creates CALLS edges from the endpoint to the dependency function.
 * Without this, FastAPI auth/DI functions appear as dead code (in_degree=0). */

/* Extract Python function signature text from source starting at given line. Caller frees. */
static char *extract_py_signature(const char *source, int start_line, int end_line) {
    int sig_end = start_line + PC_SIG_SCAN;
    if (end_line > 0 && sig_end > end_line) {
        sig_end = end_line;
    }
    const char *p = source;
    int line = SKIP_ONE;
    while (*p && line < start_line) {
        if (*p == '\n') {
            line++;
        }
        p++;
    }
    const char *sig_start = p;
    while (*p && line < sig_end) {
        if (*p == '\n') {
            line++;
        }
        p++;
        if (p > sig_start + SKIP_ONE && p[-SKIP_ONE] == ':' && p[-PAIR_LEN] == ')') {
            break;
        }
    }
    size_t sig_len = (size_t)(p - sig_start);
    char *sig = (char *)malloc(sig_len + SKIP_ONE);
    if (!sig) {
        return NULL;
    }
    memcpy(sig, sig_start, sig_len);
    sig[sig_len] = '\0';
    return sig;
}

/* Scan one function's signature for Depends(func_ref) and create CALLS edges. */
static int scan_depends_in_sig(cbm_pipeline_ctx_t *ctx, const cbm_regex_t *re, const char *sig,
                               const CBMDefinition *def, const char *module_qn, const char **ik,
                               const char **iv, int ic) {
    int count = 0;
    cbm_regmatch_t match[PC_REGEX_GRP];
    const char *scan = sig;
    while (cbm_regexec(re, scan, PC_REGEX_GRP, match, 0) == 0) {
        int ref_len = match[SKIP_ONE].rm_eo - match[SKIP_ONE].rm_so;
        char func_ref[CBM_SZ_256];
        if (ref_len >= (int)sizeof(func_ref)) {
            ref_len = (int)sizeof(func_ref) - SKIP_ONE;
        }
        memcpy(func_ref, scan + match[SKIP_ONE].rm_so, (size_t)ref_len);
        func_ref[ref_len] = '\0';
        cbm_resolution_t res = cbm_registry_resolve(ctx->registry, func_ref, module_qn, ik, iv, ic);
        if (res.qualified_name && res.qualified_name[0] != '\0') {
            const cbm_gbuf_node_t *sn = cbm_gbuf_find_by_qn(ctx->gbuf, def->qualified_name);
            const cbm_gbuf_node_t *tn = cbm_gbuf_find_by_qn(ctx->gbuf, res.qualified_name);
            if (sn && tn && sn->id != tn->id) {
                cbm_gbuf_insert_edge(ctx->gbuf, sn->id, tn->id, "CALLS",
                                     "{\"confidence\":0.95,\"strategy\":\"fastapi_depends\"}");
                count++;
            }
        }
        scan += match[0].rm_eo;
    }
    return count;
}

static bool is_callable_def(const CBMDefinition *def) {
    return def->qualified_name && def->start_line > 0 && def->label &&
           (strcmp(def->label, "Function") == 0 || strcmp(def->label, "Method") == 0);
}

static bool file_has_depends_call(const CBMFileResult *result) {
    for (int c = 0; c < result->calls.count; c++) {
        if (result->calls.items[c].callee_name &&
            strcmp(result->calls.items[c].callee_name, "Depends") == 0) {
            return true;
        }
    }
    return false;
}

void cbm_pipeline_pass_fastapi_depends(cbm_pipeline_ctx_t *ctx, const cbm_file_info_t *files,
                                       int file_count) {
    cbm_regex_t depends_re;
    if (cbm_regcomp(&depends_re, "Depends\\(([A-Za-z_][A-Za-z0-9_.]*)", CBM_REG_EXTENDED) != 0) {
        return;
    }

    int edge_count = 0;
    for (int i = 0; i < file_count; i++) {
        if (files[i].language != CBM_LANG_PYTHON) {
            continue;
        }
        if (cbm_pipeline_check_cancel(ctx)) {
            break;
        }

        CBMFileResult *result = ctx->result_cache ? ctx->result_cache[i] : NULL;
        if (!result && ctx->result_cache) {
            continue; /* extraction failed for this file */
        }
        /* With the run-local result store (parallel path, CBM_RESULT_STORE=1)
         * the cache holds a registry summary without calls or def lines; the
         * full result must be leased from the store. */
        cbm::ResultStore::Lease stored_result;
        if (result && ctx->result_store) {
            std::string error;
            stored_result =
                static_cast<cbm::ResultStore *>(ctx->result_store)->acquire((uint64_t)i, error);
            if (!stored_result) {
                cbm_log_warn("pass.fastapi_depends.load_failed", "path", files[i].rel_path,
                             "reason", error.c_str());
                continue;
            }
            result = stored_result.get();
        }
        if (result && !file_has_depends_call(result)) {
            continue;
        }

        /* Read source and scan for Depends(func_ref) in function signatures */
        int source_len = 0;
        char *source = read_file(files[i].path, &source_len);
        if (!source) {
            continue;
        }
        /* No result cache: the sequential incremental pipeline runs the calls
         * pass, which extracts and frees each file itself. Extract here too,
         * but only a file whose text spells Depends(, so an incremental edit
         * keeps the edges a full index produces. */
        CBMFileResult *owned = NULL;
        if (!result) {
            if (strstr(source, "Depends(")) {
                owned = cbm_extract_file(source, source_len, files[i].language, ctx->project_name,
                                         files[i].rel_path, CBM_EXTRACT_BUDGET,
                                         cbm_cc_index_defines(ctx->cc_index, files[i].rel_path),
                                         cbm_cc_index_includes(ctx->cc_index, files[i].rel_path));
            }
            result = owned;
            if (!result || !file_has_depends_call(result)) {
                if (owned) {
                    cbm_free_result(owned);
                }
                free(source);
                continue;
            }
        }

        char *module_qn = cbm_pipeline_fqn_module_dir(ctx->project_name, files[i].rel_path,
                                                      pc_module_is_dir(files[i].language));

        /* Build import map for alias resolution */
        const char **imp_keys = NULL;
        const char **imp_vals = NULL;
        int imp_count = 0;
        build_import_map(ctx, files[i].rel_path, files[i].language, result, &imp_keys, &imp_vals,
                         &imp_count);

        for (int d = 0; d < result->defs.count; d++) {
            CBMDefinition *def = &result->defs.items[d];
            if (!is_callable_def(def)) {
                continue;
            }

            char *sig = extract_py_signature(source, (int)def->start_line, (int)def->end_line);
            if (!sig) {
                continue;
            }

            edge_count += scan_depends_in_sig(ctx, &depends_re, sig, def, module_qn, imp_keys,
                                              imp_vals, imp_count);
            free(sig);
        }

        free(module_qn);
        free_import_map(imp_keys, imp_vals, imp_count);
        if (owned) {
            cbm_free_result(owned);
        }
        free(source);
    }

    cbm_regfree(&depends_re);
    if (edge_count > 0) {
        cbm_log_info("pass.fastapi_depends", "edges", itoa_log(edge_count));
    }
}

/* DLL resolve tracking removed — triggered Windows Defender false positive.
 * See issue #89. */
