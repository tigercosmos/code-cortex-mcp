/*
 * pass_usages.c — Resolve usages, throws, and read/write edges.
 *
 * For each file, re-extracts and resolves:
 *   - USAGE edges: identifier references (not calls) to registered symbols
 *   - THROWS/RAISES edges: exception types
 *   - READS/WRITES edges: variable read/write access patterns
 *
 * All three use the same registry lookup strategy. Combined into one pass
 * to avoid triple re-extraction.
 *
 * Depends on: pass_definitions having populated the registry and graph buffer
 */
#include "foundation/constants.h"
#include "foundation/str_util.h" // cbm_json_escape
#include "pipeline/pipeline.h"
#include "pipeline/pipeline_internal.h"
#include "pipeline/pass_lsp_cross.h"
#include "pipeline/lsp_resolve.h" // field-owner rows: C member access
#include "graph_buffer/graph_buffer.h"
#include "foundation/log.h"
#include "foundation/compat.h"
#include "foundation/compat_fs.h"
#include "foundation/limits.h"
#include "cbm.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* True for languages whose module QN derives from the CONTAINING DIRECTORY
 * (Java/Go package). MUST match cbm_lang_module_is_dir() (internal/cbm/helpers.c)
 * so same-module resolution keys against the directory-based def-node QNs. */
static bool pu_module_is_dir(CBMLanguage lang) {
    return lang == CBM_LANG_JAVA || lang == CBM_LANG_GO;
}

/* Read file into heap buffer. Caller must free(). */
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

static const char *itoa_log(int val) {
    enum { RING_BUF_COUNT = 4, RING_BUF_MASK = 3 };
    static CBM_TLS char bufs[RING_BUF_COUNT][CBM_SZ_32];
    static CBM_TLS int idx = 0;
    int i = idx;
    idx = (idx + SKIP_ONE) & RING_BUF_MASK;
    snprintf(bufs[i], sizeof(bufs[i]), "%d", val);
    return bufs[i];
}

/* Check if an exception name is a "checked" exception (Java-style).
 * Checked: Exception, IOException, etc. (extends Exception, not RuntimeException).
 * Simple heuristic: if name contains "Error" or "Panic", it's a runtime exception. */
static bool is_checked_exception(const char *name) {
    if (!name) {
        return false;
    }
    if (strstr(name, "Error") || strstr(name, "Panic") || strstr(name, "error") ||
        strstr(name, "panic")) {
        return false;
    }
    return true; /* Default: treat as checked */
}

/* Build import map from cached extraction result (fast path). */
static int build_import_map_from_cache(cbm_pipeline_ctx_t *ctx, const CBMFileResult *result,
                                       const char ***out_keys, const char ***out_vals,
                                       int *out_count) {
    const char **keys = (const char **)calloc((size_t)result->imports.count, sizeof(const char *));
    const char **vals = (const char **)calloc((size_t)result->imports.count, sizeof(const char *));
    int count = 0;

    for (int i = 0; i < result->imports.count; i++) {
        const CBMImport *imp = &result->imports.items[i];
        if (!imp->local_name || !imp->local_name[0] || !imp->module_path || imp->function_scope) {
            continue;
        }
        char *target_qn = cbm_pipeline_fqn_module(ctx->project_name, imp->module_path);
        const cbm_gbuf_node_t *target = cbm_gbuf_find_by_qn(ctx->gbuf, target_qn);
        free(target_qn);
        if (!target) {
            continue;
        }
        keys[count] =
            strdup(imp->local_name_synthesized ? CBM_IMPORT_KEY_STAND_IN : imp->local_name);
        vals[count] = target->qualified_name;
        count++;
    }

    *out_keys = keys;
    *out_vals = vals;
    *out_count = count;
    return 0;
}

/* Build import map from graph buffer IMPORTS edges (slow path). */
static int build_import_map_from_edges(cbm_pipeline_ctx_t *ctx, const char *rel_path,
                                       const char ***out_keys, const char ***out_vals,
                                       int *out_count) {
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
        if (!target || !e->properties_json) {
            continue;
        }

        const char *start = strstr(e->properties_json, "\"local_name\":\"");
        if (start) {
            start += strlen("\"local_name\":\"");
            const char *end = strchr(start, '"');
            if (end && end > start) {
                keys[count] = strstr(e->properties_json, CBM_IMPORT_PROP_STAND_IN)
                                  ? strdup(CBM_IMPORT_KEY_STAND_IN)
                                  : cbm_strndup(start, end - start);
                vals[count] = target->qualified_name;
                count++;
            }
        }
    }

    *out_keys = keys;
    *out_vals = vals;
    *out_count = count;
    return 0;
}

/* Build per-file import map from cached extraction result or graph buffer edges. */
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

    if (result && result->imports.count > 0) {
        return build_import_map_from_cache(ctx, result, out_keys, out_vals, out_count);
    }
    return build_import_map_from_edges(ctx, rel_path, out_keys, out_vals, out_count);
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

/* Find the graph buffer node for an enclosing function QN, falling back to file node. */
static const cbm_gbuf_node_t *find_enclosing_node(cbm_pipeline_ctx_t *ctx, const char *func_qn,
                                                  const char *rel_path) {
    const cbm_gbuf_node_t *node = NULL;
    if (func_qn && func_qn[0]) {
        node = cbm_gbuf_find_by_qn(ctx->gbuf, func_qn);
        /* A class-level reference in a directory-module language carries the
         * DIRECTORY module QN, which hits the shared Folder/Project node —
         * attribute to this file's File node instead (#787). */
        if (cbm_pipeline_node_is_dir_container(node)) {
            node = NULL;
        }
    }
    if (!node) {
        char *file_qn = cbm_pipeline_fqn_compute(ctx->project_name, rel_path, "__file__");
        node = cbm_gbuf_find_by_qn(ctx->gbuf, file_qn);
        free(file_qn);
    }
    return node;
}

/* Resolve USAGE edges for one file's extracted usages. */
static int resolve_usage_edges(cbm_pipeline_ctx_t *ctx, const CBMFileResult *result,
                               const char *rel, const char *module_qn, const char **imp_keys,
                               const char **imp_vals, int imp_count, CBMLanguage lang) {
    int resolved = 0;
    cbm_lang_memo_t lang_memo = {};
    cbm_pipeline_lsp_field_index_t field_index = {};
    bool field_index_ready = cbm_pipeline_lsp_field_index_build(&result->field_refs, &field_index);
    for (int u = 0; u < result->usages.count; u++) {
        CBMUsage *usage = &result->usages.items[u];
        if (!usage->ref_name) {
            continue;
        }

        const cbm_gbuf_node_t *src = find_enclosing_node(ctx, usage->enclosing_func_qn, rel);
        if (!src) {
            continue;
        }

        /* A C member name binds through the type of its object, published by
         * the C LSP as field-owner rows (result->field_refs); an object the LSP
         * could not type binds only a member name the project holds exactly
         * once. The bare member name must never reach the short-name registry
         * below. Twin of pass_parallel.cpp resolve_file_usages. */
        if (cbm_c_member_binds_by_owner(lang == CBM_LANG_C, usage->is_member_access)) {
            cbm_pipeline_lsp_field_cursor_t owners = cbm_pipeline_lsp_field_cursor(
                &result->field_refs, field_index_ready ? &field_index : NULL,
                usage->enclosing_func_qn, usage->ref_name);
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
                    cbm_pipeline_lsp_field_node(ctx->gbuf, ctx->project_name, owner);
                if (!field || field->id == src->id) {
                    continue;
                }
                cbm_gbuf_insert_edge(ctx->gbuf, src->id, field->id, "USAGE", mprops);
                resolved++;
            }
            if (!typed) {
                const char *only = cbm_registry_unique_field_qn(ctx->registry, usage->ref_name);
                const cbm_gbuf_node_t *field = only ? cbm_gbuf_find_by_qn(ctx->gbuf, only) : NULL;
                if (field && field->id != src->id &&
                    !cbm_suppress_cross_language_ref(lang, field->file_path)) {
                    cbm_gbuf_insert_edge(ctx->gbuf, src->id, field->id, "USAGE", mprops);
                    resolved++;
                }
            }
            continue;
        }

        /* #1186: a PHP name imported from a vendor namespace is not the
         * same-named project symbol. Mirrors pass_parallel.cpp. */
        if (lang == CBM_LANG_PHP && cbm_pipeline_php_vendor_ref(result, usage->ref_name)) {
            continue;
        }

        /* SQL usages are FROM/JOIN LINEAGE refs and may bind Table/View targets
         * (cbm_registry_resolve_lineage); every other language resolves through
         * the default variant, whose central relation veto keeps same-named
         * code identifiers out of the lineage layer. */
        char tscope[CBM_SZ_1K];
        cbm_resolution_t res =
            (lang == CBM_LANG_SQL)
                ? cbm_registry_resolve_lineage(ctx->registry, usage->ref_name, module_qn, imp_keys,
                                               imp_vals, imp_count)
                : cbm_registry_resolve_ref_site(
                      ctx->registry, usage->ref_name, usage->is_member_access, &result->imports,
                      ctx->project_name, module_qn, imp_keys, imp_vals, imp_count, lang,
                      usage->enclosing_func_qn, false,
                      cbm_pipeline_caller_test_scope(src, ctx->project_name, rel, lang, tscope,
                                                     sizeof(tscope)));
        if (!res.qualified_name || res.qualified_name[0] == '\0') {
            continue;
        }

        const cbm_gbuf_node_t *tgt = cbm_gbuf_find_by_qn(ctx->gbuf, res.qualified_name);
        if (!tgt || src->id == tgt->id) {
            continue;
        }
        /* #1928 / #1942 / #1962 / #2666: the registry answer is a bare-name guess --
         * never bind a reference across a language boundary, nor a bare Go
         * or C reference to a struct field (the member half of a selector may). */
        if (cbm_suppress_ref_edge(lang, usage->is_member_access, tgt, &lang_memo) ||
            cbm_go_suppress_unexported_ref(lang, rel, tgt)) {
            continue;
        }
        /* A bare Go `init` names a local, never a package init or an init
         * method (cbm_go_suppress_bare_init_bind). Mirrors pass_parallel.cpp. */
        if (cbm_go_suppress_bare_init_bind(lang == CBM_LANG_GO, usage->is_member_access,
                                           usage->ref_name, res.strategy, tgt->label)) {
            continue;
        }

        /* ref_name is sliced source text and can contain quotes/newlines —
         * escape it or the edge properties JSON is malformed. */
        char esc_ref[CBM_SZ_256];
        cbm_json_escape(esc_ref, sizeof(esc_ref), usage->ref_name);
        char uprops[CBM_SZ_512];
        snprintf(uprops, sizeof(uprops), "{\"callee\":\"%s\"}", esc_ref);
        cbm_gbuf_insert_edge(ctx->gbuf, src->id, tgt->id, "USAGE", uprops);
        resolved++;
    }
    cbm_pipeline_lsp_field_index_free(&field_index);
    return resolved;
}

/* Resolve THROWS/RAISES edges for one file's extracted throws. */
static int resolve_throw_edges(cbm_pipeline_ctx_t *ctx, const CBMFileResult *result,
                               const char *rel, const char *module_qn, const char **imp_keys,
                               const char **imp_vals, int imp_count, CBMLanguage lang) {
    int resolved = 0;
    for (int t = 0; t < result->throws.count; t++) {
        CBMThrow *thr = &result->throws.items[t];
        if (!thr->exception_name || !thr->enclosing_func_qn) {
            continue;
        }

        const cbm_gbuf_node_t *src = find_enclosing_node(ctx, thr->enclosing_func_qn, rel);
        if (!src) {
            continue;
        }

        const char *edge_type = is_checked_exception(thr->exception_name) ? "THROWS" : "RAISES";
        cbm_resolution_t res = cbm_registry_resolve_lang(
            ctx->registry, thr->exception_name, module_qn, imp_keys, imp_vals, imp_count, lang);

        const cbm_gbuf_node_t *tgt = NULL;
        if (res.qualified_name && res.qualified_name[0]) {
            tgt = cbm_gbuf_find_by_qn(ctx->gbuf, res.qualified_name);
        }
        if (!tgt || src->id == tgt->id) {
            continue;
        }

        cbm_gbuf_insert_edge(ctx->gbuf, src->id, tgt->id, edge_type, "{}");
        resolved++;
    }
    return resolved;
}

/* Resolve READS/WRITES edges for one file's extracted read/write accesses. */
static int resolve_rw_edges(cbm_pipeline_ctx_t *ctx, const CBMFileResult *result, const char *rel,
                            const char *module_qn, const char **imp_keys, const char **imp_vals,
                            int imp_count, CBMLanguage lang) {
    int resolved = 0;
    cbm_lang_memo_t lang_memo = {};
    cbm_pipeline_lsp_field_index_t field_index = {};
    bool field_index_ready = cbm_pipeline_lsp_field_index_build(&result->field_refs, &field_index);
    for (int r = 0; r < result->rw.count; r++) {
        CBMReadWrite *rw = &result->rw.items[r];
        if (!rw->var_name) {
            continue;
        }

        const cbm_gbuf_node_t *src = find_enclosing_node(ctx, rw->enclosing_func_qn, rel);
        if (!src) {
            continue;
        }

        /* C member read/write: same owner join as resolve_usage_edges. Twin of
         * pass_parallel.cpp resolve_file_rw. */
        if (cbm_c_member_binds_by_owner(lang == CBM_LANG_C, rw->is_member_access)) {
            cbm_pipeline_lsp_field_cursor_t owners = cbm_pipeline_lsp_field_cursor(
                &result->field_refs, field_index_ready ? &field_index : NULL, rw->enclosing_func_qn,
                rw->var_name);
            const char *member_edge = rw->is_write ? "WRITES" : "READS";
            const CBMResolvedCall *owner;
            bool typed = false;
            while ((owner = cbm_pipeline_lsp_field_next(&owners)) != NULL) {
                typed = true;
                const cbm_gbuf_node_t *field =
                    cbm_pipeline_lsp_field_node(ctx->gbuf, ctx->project_name, owner);
                if (!field || field->id == src->id) {
                    continue;
                }
                cbm_gbuf_insert_edge(ctx->gbuf, src->id, field->id, member_edge, "{}");
                resolved++;
            }
            if (!typed) {
                const char *only = cbm_registry_unique_field_qn(ctx->registry, rw->var_name);
                const cbm_gbuf_node_t *field = only ? cbm_gbuf_find_by_qn(ctx->gbuf, only) : NULL;
                if (field && field->id != src->id &&
                    !cbm_suppress_cross_language_ref(lang, field->file_path)) {
                    cbm_gbuf_insert_edge(ctx->gbuf, src->id, field->id, member_edge, "{}");
                    resolved++;
                }
            }
            continue;
        }

        char tscope[CBM_SZ_1K];
        cbm_resolution_t res = cbm_registry_resolve_ref_site(
            ctx->registry, rw->var_name, rw->is_member_access, &result->imports, ctx->project_name,
            module_qn, imp_keys, imp_vals, imp_count, lang, rw->enclosing_func_qn, rw->is_write,
            cbm_pipeline_caller_test_scope(src, ctx->project_name, rel, lang, tscope,
                                           sizeof(tscope)));
        if (!res.qualified_name || res.qualified_name[0] == '\0') {
            continue;
        }

        const cbm_gbuf_node_t *tgt = cbm_gbuf_find_by_qn(ctx->gbuf, res.qualified_name);
        if (!tgt || src->id == tgt->id) {
            continue;
        }
        /* #1928 / #1942 / #1962 / #2666: every resolution here is a bare-name registry
         * guess -- never bind a read/write across a language boundary; a bare
         * Go or C reference never binds a struct field, though a selector-LHS write
         * (`t.err = x`) may. */
        if (cbm_suppress_ref_edge(lang, rw->is_member_access, tgt, &lang_memo) ||
            cbm_go_suppress_unexported_ref(lang, rel, tgt)) {
            continue;
        }
        /* `init := func(...)`: a bare Go `init` names a local, never a package
         * init or an init method (cbm_go_suppress_bare_init_bind). Mirrors
         * pass_parallel.cpp. */
        if (cbm_go_suppress_bare_init_bind(lang == CBM_LANG_GO, rw->is_member_access, rw->var_name,
                                           res.strategy, tgt->label)) {
            continue;
        }

        const char *edge_type = rw->is_write ? "WRITES" : "READS";
        cbm_gbuf_insert_edge(ctx->gbuf, src->id, tgt->id, edge_type, "{}");
        resolved++;
    }
    cbm_pipeline_lsp_field_index_free(&field_index);
    return resolved;
}

int cbm_pipeline_pass_usages(cbm_pipeline_ctx_t *ctx, const cbm_file_info_t *files,
                             int file_count) {
    cbm_log_info("pass.start", "pass", "usages", "files", itoa_log(file_count));

    int usage_resolved = 0;
    int throw_resolved = 0;
    int rw_resolved = 0;
    int errors = 0;

    for (int i = 0; i < file_count; i++) {
        if (cbm_pipeline_check_cancel(ctx)) {
            return CBM_NOT_FOUND;
        }

        const char *path = files[i].path;
        const char *rel = files[i].rel_path;

        CBMFileResult *result = NULL;
        bool result_owned = false;
        if (ctx->result_cache) {
            result = ctx->result_cache[i];
        }
        if (!result) {
            int source_len = 0;
            char *source = read_file(path, &source_len);
            if (!source) {
                errors++;
                continue;
            }
            /* Same #include root as the definitions pass (upstream 0fe36012). */
            const CBMExtractOptions extract_options = {.repo_root = ctx->repo_path};
            result = cbm_extract_file_with_options(
                source, source_len, files[i].language, ctx->project_name, rel, CBM_EXTRACT_BUDGET,
                cbm_cc_index_defines(ctx->cc_index, rel), cbm_cc_index_includes(ctx->cc_index, rel),
                &extract_options);
            free(source);
            if (!result) {
                errors++;
                continue;
            }
            result_owned = true;
        }

        if (result->usages.count == 0 && result->throws.count == 0 && result->rw.count == 0) {
            if (result_owned) {
                cbm_free_result(result);
            }
            continue;
        }

        const char **imp_keys = NULL;
        const char **imp_vals = NULL;
        int imp_count = 0;
        build_import_map(ctx, rel, files[i].language, result, &imp_keys, &imp_vals, &imp_count);

        cbm_registry_index_file_begin(ctx->gbuf, rel);
        /* C/C++: include evidence, as in pass_calls.cpp; pass_parallel.cpp's
         * scope covers every kind of reference. */
        if (files[i].language == CBM_LANG_C || files[i].language == CBM_LANG_CPP) {
            char *file_qn = cbm_pipeline_fqn_compute(ctx->project_name, rel, "__file__");
            cbm_registry_include_scope_begin(ctx->gbuf, cbm_gbuf_find_by_qn(ctx->gbuf, file_qn));
            free(file_qn);
        }

        char *module_qn = cbm_pipeline_fqn_module_dir(ctx->project_name, rel,
                                                      pu_module_is_dir(files[i].language));

        cbm_gbuf_set_edge_writer(ctx->gbuf, NULL, rel);
        usage_resolved += resolve_usage_edges(ctx, result, rel, module_qn, imp_keys, imp_vals,
                                              imp_count, files[i].language);
        throw_resolved += resolve_throw_edges(ctx, result, rel, module_qn, imp_keys, imp_vals,
                                              imp_count, files[i].language);
        rw_resolved += resolve_rw_edges(ctx, result, rel, module_qn, imp_keys, imp_vals, imp_count,
                                        files[i].language);
        cbm_gbuf_set_edge_writer(ctx->gbuf, NULL, NULL);

        cbm_registry_index_file_end();
        free(module_qn);
        cbm_registry_include_scope_end();
        free_import_map(imp_keys, imp_vals, imp_count);
        if (result_owned) {
            cbm_free_result(result);
        }
    }

    cbm_log_info("pass.done", "pass", "usages", "usage", itoa_log(usage_resolved), "throws",
                 itoa_log(throw_resolved), "rw", itoa_log(rw_resolved), "errors", itoa_log(errors));
    return 0;
}
