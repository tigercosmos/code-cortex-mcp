/*
 * pass_definitions.c — Extract definitions from source files.
 *
 * For each discovered file:
 *   1. Read source content from disk
 *   2. Call cbm_extract_file() to get defs, calls, imports
 *   3. Create Function/Class/Method/Variable/Module nodes in graph buffer
 *   4. Register callables in the function registry
 *   5. Store import maps and call sites for later passes
 *
 * Depends on: extraction layer (cbm.h), graph_buffer, pipeline internals
 */
#include "foundation/constants.h"

enum { PD_RING = 4, PD_RING_MASK = 3, PD_JSON_MARGIN = 10, PD_ESC_MARGIN = 3, PD_ESC_SPACE = 2 };
/* Fixed bytes around a serialized JSON field: ,"key":"value" / ,"key":[...]
 * -> comma + 2 key quotes + colon + 2 value quotes (resp. brackets). */
enum { PD_JSON_FIELD_OVERHEAD = 6 };
#include "pipeline/pipeline.h"
#include <stdint.h>
#include "pipeline/pipeline_internal.h"
#include "graph_buffer/graph_buffer.h"
#include "foundation/log.h"
#include "foundation/compat.h"
#include "foundation/compat_fs.h"
#include "foundation/limits.h"
#include "foundation/sha256.h"
#include "cbm.h"
#include "helpers.h" /* cbm_is_test_file */
#include "simhash/minhash.h"
#include "semantic/ast_profile.h"
#include "foundation/str_util.h" // cbm_json_escape, cbm_json_props_checked

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Read entire file into heap-allocated buffer. Returns NULL on error.
 * Caller must free(). Sets *out_len to byte count. *out_size receives the
 * on-disk size and *out_status the failure reason, so the caller can attribute
 * a skip to the right phase/reason (read vs oversized) instead of a silent
 * drop. Both out params may be NULL. */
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

    /* +16 padding: tree-sitter's lexer peeks a few bytes past the final UTF-8
     * character when computing lookahead, reading beyond the logical end.
     * Over-allocate and zero the tail so that read stays in-bounds (ASan
     * flags it as a heap-buffer-overflow otherwise; harmless but real UB). */
    enum { CBM_TS_LOOKAHEAD_PAD = 16 };
    char *buf = (char *)malloc((size_t)size + CBM_TS_LOOKAHEAD_PAD);
    if (!buf) {
        (void)fclose(f);
        if (out_status) {
            *out_status = CBM_READ_OOM;
        }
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

/* Format int to string for logging. Thread-safe via TLS. */
static const char *itoa_log(int val) {
    static CBM_TLS char bufs[PD_RING][CBM_SZ_32];
    static CBM_TLS int idx = 0;
    int i = idx;
    idx = (idx + SKIP_ONE) & PD_RING_MASK;
    snprintf(bufs[i], sizeof(bufs[i]), "%d", val);
    return bufs[i];
}

/* Append a JSON-escaped string value to buf at position *pos.
 * Writes: ,"key":"escaped_value"
 * Handles: \, ", \n, \r, \t */
static int def_json_escape_char(char *buf, size_t avail, char ch) {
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
    if (avail >= PD_ESC_SPACE) {
        buf[0] = '\\';
        buf[SKIP_ONE] = esc;
    }
    return PD_ESC_SPACE;
}

/* Escaped length of a string under def_json_escape_char's rules: escaped
 * characters expand to 2 bytes, everything else stays 1. */
static size_t def_json_escaped_len(const char *s) {
    size_t n = 0;
    for (; *s; s++) {
        switch (*s) {
        case '"':
        case '\\':
        case '\n':
        case '\r':
        case '\t':
            n += PD_ESC_SPACE;
            break;
        default:
            n += SKIP_ONE;
        }
    }
    return n;
}

/* Appends are ATOMIC: a field is emitted only if the WHOLE serialized form
 * fits (with PD_ESC_SPACE bytes reserved for the closing '}' + NUL). Cutting a
 * field mid-value produced unterminated strings/arrays — malformed properties
 * JSON that aborts every json_extract()-based consumer downstream (seen on the
 * Linux kernel: 50-param functions truncated at the 2 KB cap). Dropping an
 * oversized optional field whole keeps the JSON valid. */
static void append_json_string(char *buf, size_t bufsize, size_t *pos, const char *key,
                               const char *val) {
    if (!val || val[0] == '\0') {
        return;
    }
    /* ,"key":"<escaped>" — comma + 2 key quotes + colon + 2 value quotes */
    size_t required = strlen(key) + def_json_escaped_len(val) + PD_JSON_FIELD_OVERHEAD;
    if (*pos + required + PD_ESC_SPACE > bufsize) {
        return; /* whole field would not fit — skip it atomically */
    }
    size_t p = *pos;
    int w = snprintf(buf + p, bufsize - p, ",\"%s\":\"", key);
    if (w <= 0 || (size_t)w >= bufsize - p) {
        return;
    }
    p += (size_t)w;
    for (const char *s = val; *s && p < bufsize - PD_ESC_MARGIN; s++) {
        p += (size_t)def_json_escape_char(buf + p, bufsize - p - PD_ESC_SPACE, *s);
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
 * of objects (cbm.h). Twin of pass_parallel.cpp -- keep both in sync. */
static void append_json_raw(char *buf, size_t bufsize, size_t *pos, const char *key,
                            const char *json) {
    if (!json || json[0] == '\0') {
        return;
    }
    size_t required = strlen(key) + strlen(json) + PD_JSON_FIELD_OVERHEAD;
    if (*pos + required + PD_ESC_SPACE > bufsize) {
        return; /* whole field would not fit — skip it atomically */
    }
    int w = snprintf(buf + *pos, bufsize - *pos, ",\"%s\":%s", key, json);
    if (w > 0 && (size_t)w < bufsize - *pos) {
        *pos += (size_t)w;
    }
}

static void append_json_str_array(char *buf, size_t bufsize, size_t *pos, const char *key,
                                  const char **arr) {
    if (!arr || !arr[0] || *pos >= bufsize - PD_JSON_MARGIN) {
        return;
    }
    /* ,"key":[ + per item "<escaped>" + separating commas + ] */
    size_t required = strlen(key) + PD_JSON_FIELD_OVERHEAD;
    for (int i = 0; arr[i]; i++) {
        required += def_json_escaped_len(arr[i]) + PD_ESC_SPACE + (i > 0 ? SKIP_ONE : 0);
    }
    if (*pos + required + PD_ESC_SPACE > bufsize) {
        return; /* whole array would not fit — skip it atomically */
    }
    size_t p = *pos;
    int n = snprintf(buf + p, bufsize - p, ",\"%s\":[", key);
    if (n <= 0 || p + (size_t)n >= bufsize - PD_ESC_SPACE) {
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
        for (const char *s = arr[i]; *s && p < bufsize - PD_ESC_SPACE; s++) {
            p += (size_t)def_json_escape_char(buf + p, bufsize - p - PD_ESC_SPACE, *s);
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

/* Build properties JSON for a definition node. */
static void build_def_props(char *buf, size_t bufsize, const CBMDefinition *def) {
    /* The complexity/loop/recursion metrics are only meaningful for executable
     * units (Function/Method). Emitting them on the millions of Macro/Field/
     * Variable/Class/Enum nodes — where they are always zero — bloats every
     * node's properties (~150 B), inflating RAM, the gbuf merge copy and the
     * dump. Gate the block to functions; other labels keep the lean base. */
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
    /* The buffer is sized for every field below (pd_props_buf), so none can be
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

    /* MinHash fingerprint — append if present and buffer has room. */
    if (def->fingerprint && def->fingerprint_k > 0 &&
        pos + CBM_MINHASH_HEX_LEN + CBM_MINHASH_JSON_OVERHEAD < bufsize) {
        char fp_hex[CBM_MINHASH_HEX_BUF];
        cbm_minhash_to_hex((const cbm_minhash_t *)def->fingerprint, fp_hex, sizeof(fp_hex));
        append_json_string(buf, bufsize, &pos, "fp", fp_hex);
    }

    /* AST structural profile */
    if (def->structural_profile && pos + CBM_AST_PROFILE_BUF < bufsize) {
        append_json_string(buf, bufsize, &pos, "sp", def->structural_profile);
    }

    /* Body tokens */
    if (def->body_tokens && pos + CBM_SZ_512 < bufsize) {
        append_json_string(buf, bufsize, &pos, "bt", def->body_tokens);
    }

    if (pos < bufsize - SKIP_ONE) {
        buf[pos] = '}';
        buf[pos + SKIP_ONE] = '\0';
    }
}

/* `qn` is `base` with whole segments inserted at one place. */
static bool qn_adds_segments(const char *qn, const char *base) {
    size_t qn_len = strlen(qn);
    size_t base_len = strlen(base);
    if (qn_len <= base_len) {
        return false;
    }
    size_t head = 0; /* the common segments, with the '.' behind them */
    for (size_t i = 0; i < base_len && qn[i] == base[i]; i++) {
        if (base[i] == '.') {
            head = i + 1;
        }
    }
    size_t tail = base_len - head;
    return head > 0 && qn[qn_len - tail - 1] == '.' && strcmp(qn + qn_len - tail, base + head) == 0;
}

/* See pipeline_internal.h. By-name fallback for out-of-line / cross-file method
 * parents (Go methods, C++ .h/.cpp split) whose rel_path-derived parent QN does
 * not match a node. Links only on a unique type-like match. */
const cbm_gbuf_node_t *cbm_pipeline_resolve_method_parent(const cbm_gbuf_t *gb,
                                                          const char *parent_qn, CBMLanguage lang) {
    if (!parent_qn || !parent_qn[0]) {
        return nullptr;
    }
    const char *dot = strrchr(parent_qn, '.');
    const char *short_name = dot ? dot + 1 : parent_qn;
    if (!short_name[0]) {
        return nullptr;
    }
    const cbm_gbuf_node_t **cand = nullptr;
    int ncand = 0;
    if (cbm_gbuf_find_by_name(gb, short_name, &cand, &ncand) != 0) {
        return nullptr;
    }
    const bool cpp = lang == CBM_LANG_CPP || lang == CBM_LANG_CUDA;
    const cbm_gbuf_node_t *match = nullptr;
    int matches = 0;
    const cbm_gbuf_node_t *widened = nullptr;
    int widened_matches = 0;
    for (int k = 0; k < ncand; k++) {
        const char *lbl = cand[k]->label;
        if (lbl && (strcmp(lbl, "Class") == 0 || strcmp(lbl, "Struct") == 0 ||
                    strcmp(lbl, "Interface") == 0 || strcmp(lbl, "Enum") == 0 ||
                    strcmp(lbl, "Trait") == 0 || strcmp(lbl, "Object") == 0 ||
                    strcmp(lbl, "Protocol") == 0 || strcmp(lbl, "Type") == 0)) {
            match = cand[k];
            matches++;
            if (cpp && qn_adds_segments(cand[k]->qualified_name, parent_qn)) {
                widened = cand[k];
                widened_matches++;
            }
        }
    }
    if (widened_matches == 1) {
        return widened;
    }
    return matches == 1 ? match : nullptr;
}

/* Upper bound of build_def_props' fixed prefix: the Function/Method metrics
 * literal (about 330 B) with nine ints and five true/false strings at their
 * widest stays under 600 B. */
enum { PD_PROPS_PREFIX_MAX = CBM_SZ_1K };

/* Serialized size of one optional field as append_json_string emits it
 * (0 when the field is absent). */
static size_t pd_str_field_len(const char *key, const char *val) {
    return val && val[0] ? strlen(key) + def_json_escaped_len(val) + PD_JSON_FIELD_OVERHEAD : 0;
}

/* Serialized size of a string array as append_json_str_array emits it. */
static size_t pd_arr_field_len(const char *key, const char **arr) {
    if (!arr || !arr[0]) {
        return 0;
    }
    size_t n = strlen(key) + PD_JSON_FIELD_OVERHEAD;
    for (int i = 0; arr[i]; i++) {
        n += def_json_escaped_len(arr[i]) + PD_ESC_SPACE + (i > 0 ? SKIP_ONE : 0);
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
 * fits it, or when the larger buffer cannot be allocated. Twin of pass_parallel.cpp --
 * keep both in sync. */
static char *pd_props_buf(const CBMDefinition *def, char *stack, size_t *size) {
    size_t need = PD_PROPS_PREFIX_MAX + pd_str_field_len("declaration_key", def->declaration_key) +
                  pd_str_field_len("docstring", def->docstring);
    if (def->variants && def->variants[0]) {
        need += strlen("variants") + strlen(def->variants) + PD_JSON_FIELD_OVERHEAD;
    }
    need += pd_str_field_len(CBM_PROP_GENERATED, def->generated) +
            pd_str_field_len(CBM_PROP_UNCERTAIN, def->uncertain) +
            pd_str_field_len("client_route_path", def->client_route_path) +
            pd_str_field_len(CBM_PROP_GRPC_SERVICE, def->grpc_service);
    need += pd_str_field_len("signature", def->signature) +
            pd_str_field_len("return_type", def->return_type) +
            pd_str_field_len("parent_class", def->parent_class) +
            pd_arr_field_len("decorators", def->decorators) +
            pd_arr_field_len("base_classes", def->base_classes) +
            pd_arr_field_len("param_names", def->param_names) +
            pd_arr_field_len("param_types", def->param_types) +
            pd_str_field_len("route_path", def->route_path) +
            pd_str_field_len("route_method", def->route_method);
    if (def->fingerprint && def->fingerprint_k > 0) {
        need += CBM_MINHASH_HEX_LEN + CBM_MINHASH_JSON_OVERHEAD + SKIP_ONE;
    }
    if (def->structural_profile) {
        need += CBM_AST_PROFILE_BUF + pd_str_field_len("sp", def->structural_profile) + SKIP_ONE;
    }
    if (def->body_tokens) {
        need += CBM_SZ_512 + pd_str_field_len("bt", def->body_tokens) + SKIP_ONE;
    }
    need += PD_ESC_SPACE; /* the closing '}' + NUL */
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

/* Add a file's own doc (Go package comment, Rust inner docs) to its File
 * node as "docstring". Twin of pass_parallel.cpp -- keep both in sync. */
static void pd_add_file_doc(const cbm_gbuf_node_t *file_node, const char *doc) {
    if (!file_node || !doc || !doc[0]) {
        return;
    }
    const char *old = file_node->properties_json ? file_node->properties_json : "{}";
    size_t olen = strlen(old);
    if (olen < PAIR_LEN || old[olen - SKIP_ONE] != '}') {
        return; /* not a JSON object -- leave it untouched */
    }
    size_t cap = olen + strlen("docstring") + def_json_escaped_len(doc) + PD_JSON_FIELD_OVERHEAD +
                 PD_ESC_SPACE + SKIP_ONE;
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

/* DEFINES_METHOD from a method's type. The parent is looked up by QN (with the
 * fork's suffix fallback), so the parent's node must already exist. Twin:
 * pass_parallel.cpp register_and_link_def. */
static void link_def_parent(cbm_pipeline_ctx_t *ctx, const CBMDefinition *def, CBMLanguage lang,
                            int64_t node_id) {
    if (node_id <= 0 || !def->parent_class || !def->label || strcmp(def->label, "Method") != 0) {
        return;
    }
    const cbm_gbuf_node_t *parent = cbm_gbuf_find_by_qn(ctx->gbuf, def->parent_class);
    if (!parent) {
        parent = cbm_pipeline_resolve_method_parent(ctx->gbuf, def->parent_class, lang);
    }
    if (parent) {
        cbm_gbuf_insert_edge(ctx->gbuf, parent->id, node_id, "DEFINES_METHOD", "{}");
    }
}

/* Process one definition: create node, register, DEFINES edge. `file_doc`,
 * the file's own doc (passed with its first def only), goes on the File node.
 * `link_parent` links its DEFINES_METHOD right away; with the result cache the
 * pass links every method once every file is registered. */
/* Registry membership is defined ONCE by cbm_label_is_registry_symbol
 * (helpers.cpp): callables + type-like containers (INHERITS/IMPLEMENTS/
 * method/field resolution), Variable/Field (READS/WRITES resolution), and
 * Table/View (SQL FROM/JOIN lineage). pipeline_incremental.cpp seeds the nodes
 * of unchanged files through the SAME predicate.
 * The registry's test verdict is the extractor's, OR the extractor's own
 * file rule (cbm_is_test_file) on the node's file and language, OR the
 * test-double path rule (cbm_registry_test_double_path), there too
 * (upstream 6519e1a7, 7a0b0d25). The file rule is needed because the
 * extractor gives a definition the file's verdict only for functions,
 * methods and the module: a variable, field or class in a test file keeps
 * is_test=false, and ranked as real code it beat production candidates on
 * proximity. Ranking only: the stored is_test property is untouched. */
bool cbm_pipeline_register_def(cbm_registry_t *registry, const CBMDefinition *def, const char *rel,
                               CBMLanguage lang, size_t module_prefix_len) {
    if (!def->name || !def->qualified_name || !cbm_label_is_registry_symbol(def->label)) {
        return false;
    }
    /* A generated member (a Java record's implicit accessor) is registered
     * by qualified name only (upstream 729ce339). */
    if (cbm_def_generated(def)) {
        cbm_registry_add_qn_only(registry, def->qualified_name, def->label);
        return true;
    }
    const char *def_rel = def->file_path ? def->file_path : rel;
    bool is_test =
        def->is_test || cbm_is_test_file(def_rel, lang) || cbm_registry_test_double_path(def_rel);
    cbm_registry_add_lang_in_module(registry, def->name, def->qualified_name, def->label, lang,
                                    module_prefix_len, is_test);
    return true;
}

static void process_def(cbm_pipeline_ctx_t *ctx, const CBMDefinition *def, const char *rel,
                        size_t module_prefix_len, CBMLanguage lang, const char *file_doc,
                        bool link_parent) {
    if (!def->qualified_name || !def->name) {
        return;
    }
    /* 4K, not 2K: a function with fp/sp/bt is sized past 2K by *_props_buf
     * (the room reserves alone are ~1.3K), and the common case should stay
     * allocation-free. */
    char stack[CBM_SZ_4K];
    size_t props_size = sizeof(stack);
    char *props = pd_props_buf(def, stack, &props_size);
    build_def_props(props, props_size, def);
    const char *def_rel = def->file_path ? def->file_path : rel;
    char marked[CBM_SZ_4K];
    const char *qn = def->label && strcmp(def->label, "Module") == 0
                         ? cbm_stem_marks_module_qn(ctx->stem_marks, def->qualified_name, def_rel,
                                                    lang, marked, sizeof(marked))
                         : def->qualified_name;
    int64_t node_id =
        cbm_gbuf_upsert_node(ctx->gbuf, def->label ? def->label : "Function", def->name, qn,
                             def_rel, (int)def->start_line, (int)def->end_line, props);
    if (props != stack) {
        free(props);
    }
    /* A Retrofit client request: HTTP_CALLS, never a served Route. Twin of
     * pass_parallel.cpp insert_def_into_gbuf. */
    if (node_id > 0 && def->client_route_path) {
        cbm_pipeline_emit_client_route_call(ctx->gbuf, node_id, def->client_route_path,
                                            def->route_method);
    }
    /* Per definition, like pass_parallel.cpp: overloads sharing this QN each keep
     * their own route (the merged node properties hold only one of them). */
    if (node_id > 0) {
        cbm_pipeline_emit_def_route(ctx->gbuf, node_id, def, def_rel);
    }
    if (node_id > 0) {
        (void)cbm_pipeline_register_def(ctx->registry, def, rel, lang, module_prefix_len);
    }
    char *file_qn = cbm_pipeline_fqn_compute(ctx->project_name, rel, "__file__");
    const cbm_gbuf_node_t *file_node = cbm_gbuf_find_by_qn(ctx->gbuf, file_qn);
    pd_add_file_doc(file_node, file_doc);
    if (file_node && node_id > 0) {
        cbm_gbuf_insert_edge(ctx->gbuf, file_node->id, node_id, "DEFINES", "{}");
    }
    free(file_qn);
    if (link_parent) {
        link_def_parent(ctx, def, lang, node_id);
    }
}

/* Parent links of the definitions cached in Phase 1, made once EVERY file's
 * nodes exist (upstream d2ea417e). A method is often defined in a file the
 * directory walk returns before its type's file (a Go method in another file
 * of its package, an out-of-line C++ method in foo.cpp before foo.h); linking
 * it while files were still being registered found no parent, so the
 * sequential pipeline lost the edge -- and the IMPLEMENTS / OVERRIDE edges
 * derived from it -- that the parallel registry build keeps. */
static void link_cached_def_parents(cbm_pipeline_ctx_t *ctx, const cbm_file_info_t *files,
                                    CBMFileResult *const *cache, int file_count) {
    for (int i = 0; i < file_count; i++) {
        if (cbm_pipeline_check_cancel(ctx)) {
            return;
        }
        const CBMFileResult *result = cache[i];
        if (!result) {
            continue;
        }
        for (int d = 0; d < result->defs.count; d++) {
            const CBMDefinition *def = &result->defs.items[d];
            if (!def->parent_class || !def->qualified_name || !def->name || !def->label ||
                strcmp(def->label, "Method") != 0) {
                continue;
            }
            const cbm_gbuf_node_t *node = cbm_gbuf_find_by_qn(ctx->gbuf, def->qualified_name);
            if (node) {
                link_def_parent(ctx, def, files[i].language, node->id);
            }
        }
    }
}

/* Create Channel nodes + EMITS / LISTENS_ON edges for one file's channels.
 * Mirrors the parallel path in cbm_build_registry_from_cache — keep in sync. */
/* Find the source node for a channel edge: enclosing function or file node. */
static const cbm_gbuf_node_t *find_channel_source(cbm_pipeline_ctx_t *ctx, const CBMChannel *ch,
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

static void create_channel_edges_for_file(cbm_pipeline_ctx_t *ctx, const CBMFileResult *result,
                                          const char *rel) {
    for (int j = 0; j < result->channels.count; j++) {
        const CBMChannel *ch = &result->channels.items[j];
        if (!ch->channel_name || !ch->channel_name[0]) {
            continue;
        }
        char channel_qn[CBM_SZ_512];
        snprintf(channel_qn, sizeof(channel_qn), "__channel__%s__%s",
                 ch->transport ? ch->transport : "unknown", ch->channel_name);
        /* channel_name is the raw inter-quote slice of the emit/subscribe
         * argument, so it carries whatever the literal held — socket.emit('say
         * "hi"') or a backticked multi-line topic. Escape it exactly like the
         * parallel twin (create_channel_edges in pass_parallel.cpp) does; raw
         * interpolation stored malformed Channel-node properties. */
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

        const cbm_gbuf_node_t *src_node = find_channel_source(ctx, ch, rel);
        if (src_node && channel_id > 0) {
            const char *edge_type = ch->direction == CBM_CHANNEL_EMIT ? "EMITS" : "LISTENS_ON";
            char edge_props[CBM_SZ_128];
            int en = snprintf(edge_props, sizeof(edge_props), "{\"transport\":\"%s\"}", esc_tr);
            cbm_gbuf_insert_edge(ctx->gbuf, src_node->id, channel_id, edge_type,
                                 cbm_json_props_checked(edge_props, en, sizeof(edge_props)));
        }
    }
}

/* Create CONFIGURES edges for one file's env accesses.  extract_env_accesses.c
 * records every os.Getenv / process.env / Environment.GetEnvironmentVariable
 * style access into result->env_accesses.  We materialize one EnvVar node per
 * env key and link the enclosing function (or the file node) CONFIGURES-> it,
 * so environment-driven configuration is visible even when the accessor is a
 * stdlib symbol that never resolves to an in-graph callee. */
static int create_env_configures_for_file(cbm_pipeline_ctx_t *ctx, const CBMFileResult *result,
                                          const char *rel) {
    int count = 0;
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
             * node — attribute to this file's File node instead (#787, #842). */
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
            count++;
        }
    }
    free(file_qn);
    return count;
}

const char *cbm_pipeline_import_props(const CBMImport *imp, char *buf, size_t size) {
    char local[CBM_SZ_128];
    cbm_json_escape(local, sizeof(local), imp->local_name ? imp->local_name : "");
    int n = 0;
    if (imp->require_member) {
        char member[CBM_SZ_128];
        cbm_json_escape(member, sizeof(member), imp->require_member);
        n = snprintf(buf, size, "{\"local_name\":\"%s\"," CBM_IMPORT_PROP_MEMBER "%s\"}", local,
                     member);
    } else {
        n = snprintf(buf, size, "{\"local_name\":\"%s\"%s}", local,
                     imp->local_name_synthesized ? "," CBM_IMPORT_PROP_STAND_IN : "");
    }
    return cbm_json_props_checked(buf, n, size);
}

/* Create IMPORTS edges for one file's imports.  Mirrors the resolution
 * logic in pass_parallel.c register_and_link_def — keep the two in sync. */
static int create_import_edges_for_file(cbm_pipeline_ctx_t *ctx, const CBMFileResult *result,
                                        const char *rel, CBMHashTable *namespace_map) {
    int count = 0;
    char *file_qn = cbm_pipeline_fqn_compute(ctx->project_name, rel, "__file__");
    const cbm_gbuf_node_t *source_node = cbm_gbuf_find_by_qn(ctx->gbuf, file_qn);
    if (!source_node) {
        free(file_qn);
        return 0;
    }
    for (int j = 0; j < result->imports.count; j++) {
        const CBMImport *imp = &result->imports.items[j];
        if (!imp->module_path) {
            continue;
        }
        const cbm_gbuf_node_t *target =
            cbm_pipeline_resolve_import_node(ctx, rel, file_qn, imp, namespace_map);
        if (target && target->id != source_node->id) {
            /* local_name is raw node text for every language that falls through
             * to the generic import parser (Elixir/Scala/Swift/Perl/OCaml/...),
             * so it can carry quotes and raw newlines. It is ALSO the source of
             * the edges table's local_name_gen generated column: a malformed
             * blob here makes json_extract — and with it PRAGMA quick_check —
             * fail, which quarantines the whole database. Escape it like the
             * parallel twin (create_imports_edges in pass_parallel.cpp). */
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

/* Read and extract files[i], recording what keeps it out of the graph. NULL when it gave no
 * result. */
static CBMFileResult *extract_one(cbm_pipeline_ctx_t *ctx, const cbm_file_info_t *files, int i) {
    const char *path = files[i].path;
    const char *rel = files[i].rel_path;
    CBMLanguage lang = files[i].language;
    /* Crash-quarantine skip (Stage 3c): the supervisor's single-threaded
     * recovery re-run always lands on THIS sequential path (worker_count
     * forced to 1). This first sequential pass REPORTS a crasher as a
     * phase="crash" skip (surfacing it in skipped[]) and continues; later
     * sequential passes (calls/usages/semantic) re-extract on a cache miss
     * but hit the hard guard inside cbm_extract_file, so they no-op without
     * re-crashing and without duplicating the skip. No-op unless
     * CBM_INDEX_QUARANTINE_FILE is set. */
    if (cbm_index_is_quarantined(rel)) {
        const char *phase = cbm_index_quarantine_phase(rel);
        if (!phase) {
            phase = "crash";
        }
        const char *reason = (strcmp(phase, "hang") == 0)    ? "quarantined after hang"
                             : (strcmp(phase, "error") == 0) ? "quarantined after error"
                                                             : "quarantined after crash";
        cbm_pipeline_add_file_error(ctx->pipeline, rel, reason, phase);
        return NULL;
    }

    /* Read source file */
    int source_len = 0;
    long file_size = 0;
    cbm_read_status_t rst = CBM_READ_OK;
    char *source = read_file(path, &source_len, &file_size, &rst);
    if (!source) {
        if (rst == CBM_READ_OVERSIZED) {
            /* Never a silent drop: record the oversized skip + WARN so the
             * file surfaces in the response/logfile with its sizes. */
            long cap = cbm_max_file_bytes();
            char reason[96];
            snprintf(reason, sizeof(reason), "oversized (%lld MB > %lld MB)",
                     (long long)(file_size / (CBM_SZ_1K * CBM_SZ_1K)),
                     (long long)(cap / (CBM_SZ_1K * CBM_SZ_1K)));
            cbm_pipeline_add_file_error(ctx->pipeline, rel, reason, "oversized");
            cbm_log_warn("index.file_oversized", "path", rel, "size_mb",
                         itoa_log((int)(file_size / (CBM_SZ_1K * CBM_SZ_1K))), "cap_mb",
                         itoa_log((int)(cap / (CBM_SZ_1K * CBM_SZ_1K))));
        } else if (rst == CBM_READ_OPEN_FAIL || rst == CBM_READ_OOM) {
            cbm_pipeline_add_file_error(ctx->pipeline, rel, "read failed", "read");
        }
        /* CBM_READ_EMPTY: benign 0-byte file — nothing to index, not reported. */
        return NULL;
    }

    /* Extract */
    const CBMExtractOptions extract_options = {
        .defer_cpp_operators = true, .deduplicate_usages = true, .repo_root = ctx->repo_path};
    CBMFileResult *result =
        cbm_extract_file_with_options(source, source_len, lang, ctx->project_name, rel,
                                      CBM_EXTRACT_BUDGET, cbm_cc_index_defines(ctx->cc_index, rel),
                                      cbm_cc_index_includes(ctx->cc_index, rel), &extract_options);
    if (result && ctx->source_sha256) {
        cbm_sha256_hex(source, (size_t)source_len,
                       ctx->source_sha256 + (size_t)i * (CBM_SHA256_HEX_LEN + 1));
    }
    free(source);

    if (!result) {
        cbm_pipeline_add_file_error(ctx->pipeline, rel, "extract failed", "extract");
        return NULL;
    }
    /* Consume the previously-ignored has_error flag: a parse timeout /
     * parse failure / unsupported-grammar result carries no defs but must
     * still be reported (phase "extract", reason = the extractor's message).
     * The empty result flows through unchanged (the defs loop is a no-op). */
    if (result->has_error) {
        cbm_pipeline_add_file_error(ctx->pipeline, rel,
                                    result->error_msg ? result->error_msg : "extract failed",
                                    "extract");
    } else if (result->parse_incomplete) {
        /* Best-effort parse-coverage signal (#963): indexed, but with
         * ERROR/MISSING regions — see pass_parallel.c (keep in sync). */
        cbm_pipeline_add_file_error(ctx->pipeline, rel,
                                    result->error_ranges ? result->error_ranges : "unknown",
                                    result->parse_unusable ? "parse_unusable" : "parse_partial");
    }
    {
        /* Walk coverage — see cbm_walk_coverage_entry (pass_parallel.c). */
        char walk_reason[CBM_SZ_64];
        const char *walk_phase = cbm_walk_coverage_entry(result, walk_reason, sizeof(walk_reason));
        if (walk_phase) {
            cbm_pipeline_add_file_error(ctx->pipeline, rel, walk_reason, walk_phase);
        }
    }
    return result;
}

void cbm_pipeline_extract_files(cbm_pipeline_ctx_t *ctx, const cbm_file_info_t *files,
                                int file_count, CBMFileResult **cache) {
    cbm_init();
    cbm_destroy_thread_parser(); /* as cbm_pipeline_pass_definitions */
    for (int i = 0; i < file_count && !cbm_pipeline_check_cancel(ctx); i++) {
        cache[i] = extract_one(ctx, files, i);
    }
}

int cbm_pipeline_pass_definitions(cbm_pipeline_ctx_t *ctx, const cbm_file_info_t *files,
                                  int file_count) {
    cbm_log_info("pass.start", "pass", "definitions", "files", itoa_log(file_count));

    /* Ensure extraction library is initialized */
    cbm_init();

    /* Defensive: a prior pipeline run may have left a thread-local parser whose
     * lexer holds pointers into a slab that has since been reclaimed. Drop it
     * here so the first cbm_extract_file below recreates a fresh parser. */
    cbm_destroy_thread_parser();

    int total_defs = 0;
    int total_calls = 0;
    int total_imports = 0;
    int errors = 0;

    /* Sequential pass must extract all defs (which create Module/Function/...
     * nodes) BEFORE resolving imports — otherwise a workspace import in the
     * first file processed can't find the target Module node, because the
     * target file's defs haven't been extracted yet. Result cache is
     * required for this two-phase ordering. */
    CBMFileResult **local_cache = ctx->result_cache;
    bool owns_local_cache = false;
    if (!local_cache) {
        local_cache = (CBMFileResult **)calloc((size_t)file_count, sizeof(CBMFileResult *));
        owns_local_cache = (local_cache != nullptr);
    }

    /* Phase 1: extract every file and create def-derived nodes (Modules,
     * Functions, ...) so any file's IMPORTS can resolve against the
     * complete in-memory graph in Phase 2. */
    for (int i = 0; i < file_count; i++) {
        if (cbm_pipeline_check_cancel(ctx)) {
            /* Cancellation mid-extraction: release the cache this pass owns,
             * including results already extracted into it (the normal cleanup
             * at the end of the pass does the same) — clang-analyzer caught
             * this return leaking the whole cache. */
            if (owns_local_cache) {
                for (int j = 0; j < file_count; j++) {
                    if (local_cache[j]) {
                        cbm_free_result(local_cache[j]);
                    }
                }
                free(local_cache);
            }
            return CBM_NOT_FOUND;
        }

        const char *rel = files[i].rel_path;
        CBMLanguage lang = files[i].language;
        CBMFileResult *result = ctx->results_ready ? local_cache[i] : extract_one(ctx, files, i);
        if (!result || result->has_error) {
            errors++;
        }
        if (!result) {
            continue;
        }

        /* Create nodes for each definition. A Python file's module QN bounds
         * the registry's function-local detection to this file (#1548). */
        const char *file_doc = result->module_doc; /* goes with the first def */
        size_t py_prefix_len = lang == CBM_LANG_PYTHON
                                   ? cbm_pipeline_fqn_symbol_prefix_len(ctx->project_name, rel)
                                   : 0;
        for (int d = 0; d < result->defs.count; d++) {
            process_def(ctx, &result->defs.items[d], rel, py_prefix_len, lang, file_doc,
                        !local_cache);
            file_doc = NULL;
            total_defs++;
        }

        /* Store calls for pass_calls (we save them in the extraction results
         * for now — a future optimization would batch these) */
        total_calls += result->calls.count;

        if (local_cache) {
            local_cache[i] = result;
        } else {
            /* Cache unavailable: imports for this file can still only
             * resolve to defs already in the graph, but the file's
             * own defs are now persisted before the lookup. No namespace
             * map is available without the cache (single-file scope). */
            total_imports += create_import_edges_for_file(ctx, result, rel, nullptr);
            create_channel_edges_for_file(ctx, result, rel);
            create_env_configures_for_file(ctx, result, rel);
            cbm_free_result(result);
        }
    }

    /* Phase 2: now that all extraction results are cached and Module
     * nodes for every file are in the graph, walk the cache again to
     * create IMPORTS / channel edges. Imports resolve against the full
     * project graph. */
    /* Every file's nodes exist now: link methods to their types (without the
     * cache each file linked its own above). */
    if (local_cache) {
        link_cached_def_parents(ctx, files, local_cache, file_count);
    }

    if (local_cache) {
        /* Build a namespace/package → File-QN map so that namespace imports
         * (C# `using`, Java/Kotlin `import`, PHP `use`) resolve to the file
         * that declares the namespace. */
        CBMHashTable *namespace_map =
            cbm_pipeline_import_maps_build(ctx, files, local_cache, file_count);
        if (ctx->before_imports) {
            ctx->before_imports(ctx->before_imports_data);
        }
        int *order = cbm_pipeline_import_order(files, file_count, local_cache);
        for (int k = 0; k < file_count; k++) {
            const int i = order ? order[k] : k;
            if (cbm_pipeline_check_cancel(ctx)) {
                break;
            }
            CBMFileResult *result = local_cache[i];
            if (!result) {
                continue;
            }
            cbm_gbuf_set_edge_writer(ctx->gbuf, NULL, files[i].rel_path);
            total_imports +=
                create_import_edges_for_file(ctx, result, files[i].rel_path, namespace_map);
            /* #1186 vendor evidence for the resolve passes. MUST match
             * cbm_build_registry_from_cache (pass_parallel.cpp). */
            cbm_pipeline_php_classify_imports(ctx, result, files[i].rel_path, namespace_map);
            create_channel_edges_for_file(ctx, result, files[i].rel_path);
            create_env_configures_for_file(ctx, result, files[i].rel_path);
            cbm_gbuf_set_edge_writer(ctx->gbuf, NULL, NULL);
        }
        free(order);
        cbm_pipeline_declared_names_free(ctx);
        total_imports += cbm_pipeline_link_rust_reexports(ctx, files, file_count, local_cache);
        /* Publish instead of free: the call pass needs the same declared-package
         * set to tell an in-tree package path from a third-party one (#1355).
         * The pipeline owns it from here. Twin: cbm_build_registry_from_cache. */
        cbm_pipeline_clear_nsmap();
        cbm_pipeline_set_nsmap(namespace_map);
        if (owns_local_cache) {
            for (int i = 0; i < file_count; i++) {
                if (local_cache[i]) {
                    cbm_free_result(local_cache[i]);
                }
            }
            free(local_cache);
        }
    }

    cbm_log_info("pass.done", "pass", "definitions", "defs", itoa_log(total_defs), "calls",
                 itoa_log(total_calls), "imports", itoa_log(total_imports), "errors",
                 itoa_log(errors));
    return 0;
}
